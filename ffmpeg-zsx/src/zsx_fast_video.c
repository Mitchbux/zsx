/* ZSXD version 3, see zsx_fast_video.h.
 * One function walks a picture for both sides : where the coder writes a
 * decision the decoder reads it, so they cannot drift apart. */
#include "zsx_fast_video.h"
#include <stdlib.h>
#include <string.h>

#define PAD 32
#define TOP (1u << 24)
#define SLOT 16		/* counters behind one coefficient context */
#define WIDE 160	/* counters behind one number context */
#define COEF_A (2*2*64*16)
#define COEF_B (2*2*16*8)
#define COEF_C (2*2*8*64)
#define NUM_CTX 256
#ifndef ZSV_DZ_INTRA
#define ZSV_DZ_INTRA 22
#endif
#ifndef ZSV_EDGE
#define ZSV_EDGE 2
#endif
#ifndef ZSV_FLAT
#define ZSV_FLAT 16
#endif
#ifndef ZSV_SLOPE
#define ZSV_SLOPE 2
#endif
#ifndef ZSV_DZ_INTER
#define ZSV_DZ_INTER 12
#endif

typedef struct { int16_t x, y; } Vector;

struct ZsxFastVideo {
	int w, h, color, quality, encoder;
	int pw, ph, mw, mh;		/* rounded up to whole 16x16 blocks */
	uint8_t *mem[3][3];		/* source, reference and result, borders included */
	uint8_t *src[3], *ref[3], *rec[3];
	int stride[3];
	int step[2][2][64];		/* [inter][chroma], in sixteenths, scan order */
	int lambda, edge, ready;
	Vector *mv, *old;		/* this picture and the one before */
	uint8_t *intra;			/* 1 where a block does not use the reference */
	uint8_t *count[3], *before[3];	/* coded coefficients of each 8x8 block */
	uint8_t *level[3];		/* their sizes on the row above and beside */
	/* the model */
	int stretch[4096];
	uint16_t squash[4096];
	int speed[1024];
	uint32_t *ca, *cb, *cc, *na, *nb, *nc;
	int wc[4][SLOT][4], wn[3][WIDE][4];
	/* the range coder */
	uint64_t low;
	uint32_t range, code;
	uint8_t cache;
	int64_t pending;
	uint8_t *out;
	const uint8_t *in;
	size_t at, end;
	int bad;
};

static const uint8_t scan[64] = {
	0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,
	35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63
};
static const uint8_t base_luma[64] = {
	16,11,10,16,24,40,51,61, 12,12,14,19,26,58,60,55,
	14,13,16,24,40,57,69,56, 14,17,22,29,51,87,80,62,
	18,22,37,56,68,109,103,77, 24,35,55,64,81,104,113,92,
	49,64,78,87,103,121,120,101, 72,92,95,98,112,100,103,99
};
/* 65536/(1+exp(-x/256)) every 128 steps */
static const int curve[33] = {
	22, 36, 60, 98, 162, 267, 439, 720, 1179, 1921, 3108,
	4971, 7812, 11955, 17625, 24743, 32768, 40793, 47911, 53581, 57724, 60565,
	62428, 63615, 64357, 64816, 65097, 65269, 65374, 65438, 65476, 65500, 65514
};

static int clip(int x) { return x < 0 ? 0 : x > 255 ? 255 : x; }
static int clamp(int x, int lo, int hi) { return x < lo ? lo : x > hi ? hi : x; }
static int size_of(unsigned v) { int e = 0; while (v > 1) v >>= 1, e++; return e; }

/* ---- range coder and mixing model ---- */

static void put_byte(ZsxFastVideo *z, uint8_t v) {
	if (z->at < z->end) z->out[z->at++] = v; else z->bad = 1;
}
static void carry(ZsxFastVideo *z) {
	if ((uint32_t)(z->low >> 32) || (uint32_t)z->low < 0xFF000000u) {
		uint8_t t = z->cache;
		do {
			put_byte(z, (uint8_t)(t + (uint8_t)(z->low >> 32)));
			t = 0xFF;
		} while (--z->pending);
		z->cache = (uint8_t)((uint32_t)z->low >> 24);
	}
	z->pending++;
	z->low = (uint32_t)((uint32_t)z->low << 8);
}
static uint32_t next_byte(ZsxFastVideo *z) {
	if (z->at < z->end) return z->in[z->at++];
	z->bad = 1;
	return 0;
}

/* one decision under three contexts, weighed by a small network */
static int decide(ZsxFastVideo *z, int bit, uint32_t *a, uint32_t *b, uint32_t *c, int *w) {
	uint32_t va = *a, vb = *b, vc = *c, bound;
	const int *st = z->stretch;
	int x = st[va >> 20], y = st[vb >> 20], t = st[vc >> 20], n, p, err, goal;
	int d = (int)(((int64_t)x*w[0] + (int64_t)y*w[1] + (int64_t)t*w[2]) >> 16);
	d = clamp(d, -2047, 2047);
	p = z->squash[d + 2048];
	p = clamp(p, 32, 65504);
	bound = (z->range >> 16) * (uint32_t)p;
	if (z->encoder) {
		if (bit) z->range = bound;
		else z->low += bound, z->range -= bound;
		while (z->range < TOP) z->range <<= 8, carry(z);
	} else {
		if (z->code < bound) z->range = bound, bit = 1;
		else z->code -= bound, z->range -= bound, bit = 0;
		while (z->range < TOP) z->range <<= 8, z->code = (z->code << 8) | next_byte(z);
	}
	err = ((bit << 16) - p) >> 1; goal = bit << 22;
	w[0] += (x*err + 0x8000) >> 16; w[1] += (y*err + 0x8000) >> 16; w[2] += (t*err + 0x8000) >> 16;
	n = va & 1023; *a = va + (n < 60) + ((uint32_t)(((goal - (int)(va >> 10)) >> 3) * z->speed[n]) & 0xFFFFFC00u);
	n = vb & 1023; *b = vb + (n < 250) + ((uint32_t)(((goal - (int)(vb >> 10)) >> 3) * z->speed[n]) & 0xFFFFFC00u);
	n = vc & 1023; *c = vc + (n < 250) + ((uint32_t)(((goal - (int)(vc >> 10)) >> 3) * z->speed[n]) & 0xFFFFFC00u);
	return bit;
}
/* bits nothing is known about */
static unsigned direct(ZsxFastVideo *z, unsigned v, int n) {
	unsigned r = 0;
	while (n--) {
		unsigned bit;
		z->range >>= 1;
		if (z->encoder) {
			bit = (v >> n) & 1;
			if (bit) z->low += z->range;
			while (z->range < TOP) z->range <<= 8, carry(z);
		} else {
			bit = z->code >= z->range;
			if (bit) z->code -= z->range;
			while (z->range < TOP) z->range <<= 8, z->code = (z->code << 8) | next_byte(z);
		}
		r = r*2 + bit;
	}
	return r;
}
/* a number from 1 up : its size in unary, then the bits under the leading one */
static int number(ZsxFastVideo *z, int v, int top, int tree, int a, int b, int c, int (*w)[4]) {
	uint32_t *pa = z->na + a*WIDE, *pb = z->nb + b*WIDE, *pc = z->nc + c*WIDE;
	int size = z->encoder ? size_of(v) : 0, e = 0, n = 1, node = 1, k;
	while (e < top && decide(z, e < size, pa+e, pb+e, pc+e, w[e])) e++;
	for (k = e-1; k >= 0; k--) {
		int at = e <= tree ? 9 + (1 << e) + node : 9 + (2 << tree) + (e << 3) + (e-1-k < 3 ? node : 0);
		int bit = decide(z, (v >> k) & 1, pa+at, pb+at, pc+at, w[at]);
		n = n*2 + bit;
		if (e <= tree || e-1-k < 2) node = node*2 + bit;
	}
	return n;
}

static void model_reset(ZsxFastVideo *z) {
	int i, j;
	if (z->ca) {
	for (i = 0; i < COEF_A*SLOT; i++) z->ca[i] = 1u << 31;
	for (i = 0; i < COEF_B*SLOT; i++) z->cb[i] = 1u << 31;
	for (i = 0; i < COEF_C*SLOT; i++) z->cc[i] = 1u << 31;
	memset(z->old, 0, sizeof(Vector)*z->mw*z->mh);
	memset(z->mv, 0, sizeof(Vector)*z->mw*z->mh);
	}
	for (i = 0; i < NUM_CTX*WIDE; i++) z->na[i] = z->nb[i] = z->nc[i] = 1u << 31;
	for (i = 0; i < 4*SLOT; i++) for (j = 0; j < 4; j++) z->wc[i/SLOT][i%SLOT][j] = 0x6000;
	for (i = 0; i < 3*WIDE; i++) for (j = 0; j < 4; j++) z->wn[i/WIDE][i%WIDE][j] = 0x6000;
	for (i = 0; i < 3; i++) if (z->before[i]) memset(z->before[i], 0, (size_t)((i ? z->pw/2 : z->pw)/8)*((i ? z->ph/2 : z->ph)/8));
}

/* ---- transform ---- */

static const int basis[8][8] = {
	{64,64,64,64,64,64,64,64}, {89,75,50,18,-18,-50,-75,-89},
	{83,36,-36,-83,-83,-36,36,83}, {75,-18,-89,-50,50,89,18,-75},
	{64,-64,-64,64,64,-64,-64,64}, {50,-89,18,75,-75,-18,89,-50},
	{36,-83,83,-36,-36,83,-83,36}, {18,-50,75,-89,89,-75,50,-18}
};
/* sixteen times the orthonormal coefficients */
static void forward(const int *in, int *out) {
	int t[64], x, y, u, v;
	for (y = 0; y < 8; y++) for (u = 0; u < 8; u++) {
		int s = 0;
		for (x = 0; x < 8; x++) s += basis[u][x] * in[y*8+x];
		t[y*8+u] = s;
	}
	for (v = 0; v < 8; v++) for (u = 0; u < 8; u++) {
		int64_t s = 0;
		for (y = 0; y < 8; y++) s += (int64_t)basis[v][y] * t[y*8+u];
		out[v*8+u] = (int)((s + 1024) >> 11);
	}
}
/* each pass works on eight lanes at once, which compilers turn into SIMD */
#define PASS(IN, OUT, ROUND, SHIFT) \
	for (i = 0; i < 8; i++) { \
		int e0 = 64*(IN[i] + IN[32+i]), e1 = 64*(IN[i] - IN[32+i]); \
		int e2 = 83*IN[16+i] + 36*IN[48+i], e3 = 36*IN[16+i] - 83*IN[48+i]; \
		int a = IN[8+i], b = IN[24+i], c = IN[40+i], d = IN[56+i]; \
		int o0 = 89*a + 75*b + 50*c + 18*d, o1 = 75*a - 18*b - 89*c - 50*d; \
		int o2 = 50*a - 89*b + 18*c + 75*d, o3 = 18*a - 50*b + 75*c - 89*d; \
		int s0 = e0+e2, s1 = e1+e3, s2 = e1-e3, s3 = e0-e2; \
		OUT[i] = (s0+o0+ROUND) >> SHIFT; OUT[56+i] = (s0-o0+ROUND) >> SHIFT; \
		OUT[8+i] = (s1+o1+ROUND) >> SHIFT; OUT[48+i] = (s1-o1+ROUND) >> SHIFT; \
		OUT[16+i] = (s2+o2+ROUND) >> SHIFT; OUT[40+i] = (s2-o2+ROUND) >> SHIFT; \
		OUT[24+i] = (s3+o3+ROUND) >> SHIFT; OUT[32+i] = (s3-o3+ROUND) >> SHIFT; \
	}
static void turn(const int *in, int *out) {
	int x, y;
	for (y = 0; y < 8; y++) for (x = 0; x < 8; x++) out[x*8+y] = in[y*8+x];
}
static void add_inverse(const int *coef, uint8_t *d, int stride) {
	int t[64], u[64], i, y;
	PASS(coef, t, 64, 7)
	turn(t, u);
	PASS(u, t, 2048, 12)
	turn(t, u);
	for (y = 0; y < 8; y++) for (i = 0; i < 8; i++)
		d[y*stride+i] = (uint8_t)clip(d[y*stride+i] + u[y*8+i]);
}

/* ---- prediction ---- */

static void borders(ZsxFastVideo *z, uint8_t **planes) {
	int p, y;
	for (p = 0; p < (z->color ? 3 : 1); p++) {
		int w = p ? z->pw/2 : z->pw, h = p ? z->ph/2 : z->ph, s = z->stride[p], pad = p ? PAD/2 : PAD;
		uint8_t *d = planes[p];
		for (y = 0; y < h; y++) {
			memset(d + y*s - pad, d[y*s], pad);
			memset(d + y*s + w, d[y*s+w-1], pad);
		}
		for (y = 1; y <= pad; y++) {
			memcpy(d - y*s - pad, d - pad, w + 2*pad);
			memcpy(d + (h-1+y)*s - pad, d + (h-1)*s - pad, w + 2*pad);
		}
	}
}
/* luma moves by half pixels */
static void move_luma(const uint8_t *r, int s, int mx, int my, uint8_t *o, int os) {
	int x, y, fx = mx & 1, fy = my & 1;
	r += (my >> 1)*s + (mx >> 1);
	for (y = 0; y < 16; y++, r += s, o += os) {
		if (!fx && !fy) memcpy(o, r, 16);
		else if (!fy) for (x = 0; x < 16; x++) o[x] = (uint8_t)((r[x] + r[x+1] + 1) >> 1);
		else if (!fx) for (x = 0; x < 16; x++) o[x] = (uint8_t)((r[x] + r[x+s] + 1) >> 1);
		else for (x = 0; x < 16; x++) o[x] = (uint8_t)((r[x] + r[x+1] + r[x+s] + r[x+s+1] + 2) >> 2);
	}
}
static void move_chroma(const uint8_t *r, int s, int mx, int my, uint8_t *o, int os) {
	int x, y, fx = mx & 3, fy = my & 3;
	r += (my >> 2)*s + (mx >> 2);
	for (y = 0; y < 8; y++, r += s, o += os) for (x = 0; x < 8; x++)
		o[x] = (uint8_t)(((4-fy)*((4-fx)*r[x] + fx*r[x+1]) + fy*((4-fx)*r[x+s] + fx*r[x+s+1]) + 8) >> 4);
}
/* a vector may point into the border, never past it */
static int reachable(const ZsxFastVideo *z, int mbx, int mby, int mx, int my) {
	int x = mbx*32 + mx, y = mby*32 + my;
	return x >= -48 && y >= -48 && x <= 2*z->pw + 28 && y <= 2*z->ph + 28;
}
/* fills an 8x8 block from its left and upper neighbours */
static void guess_block(uint8_t *d, int s, int mode, int left, int up) {
	int x, y, sum = 0;
	if (mode == 0 || (mode == 1 && !up) || (mode == 2 && !left) || (mode == 3 && !(left && up))) {
		if (up) for (x = 0; x < 8; x++) sum += d[x-s];
		if (left) for (y = 0; y < 8; y++) sum += d[y*s-1];
		sum = up && left ? (sum + 8) >> 4 : up || left ? (sum + 4) >> 3 : 128;
		for (y = 0; y < 8; y++) memset(d + y*s, sum, 8);
	} else if (mode == 1) for (y = 0; y < 8; y++) memcpy(d + y*s, d - s, 8);
	else if (mode == 2) for (y = 0; y < 8; y++) memset(d + y*s, d[y*s-1], 8);
	else {
		uint8_t t[8], l[8];
		memcpy(t, d - s, 8);
		for (y = 0; y < 8; y++) l[y] = d[y*s-1];
		for (y = 0; y < 8; y++) for (x = 0; x < 8; x++)
			d[y*s+x] = (uint8_t)(((7-x)*l[y] + (x+1)*t[7] + (7-y)*t[x] + (y+1)*l[7] + 8) >> 4);
	}
}
/* smooths the grid the transform leaves : small steps are errors, big ones are
 * edges of the picture and stay. One line of eight pixels at a time */
static void soften(uint8_t *q, int across, int along, int n, int t) {
	int i;
	for (i = 0; i < n; i++, q += along) {
		int a = q[-2*across], b = q[-across], c = q[0], d = q[across];
		int v = (a - 4*b + 4*c - d) / 8, m = v < 0 ? -v : v;
		int k = m < t ? m : m < 2*t ? 2*t - m : 0;
		if (v < 0) k = -k;
		q[-across] = (uint8_t)clip(b + k);
		q[0] = (uint8_t)clip(c - k);
	}
}
/* an edge between two untouched blocks that moved together needs nothing */
static void smooth_picture(ZsxFastVideo *z) {
	int bw = z->pw/8, bh = z->ph/8, s = z->stride[0], x, y;
	uint8_t *p = z->rec[0], *n = z->count[0];
	for (y = 0; y < bh; y++) for (x = 1; x < bw; x++) {
		int m = (y >> 1)*z->mw + (x >> 1), o = (y >> 1)*z->mw + ((x-1) >> 1);
		if (n[y*bw+x] || n[y*bw+x-1] || z->intra[m] || z->intra[o] || z->mv[m].x != z->mv[o].x || z->mv[m].y != z->mv[o].y)
			soften(p + y*8*s + x*8, 1, s, 8, z->edge);
	}
	for (y = 1; y < bh; y++) for (x = 0; x < bw; x++) {
		int m = (y >> 1)*z->mw + (x >> 1), o = ((y-1) >> 1)*z->mw + (x >> 1);
		if (n[y*bw+x] || n[(y-1)*bw+x] || z->intra[m] || z->intra[o] || z->mv[m].x != z->mv[o].x || z->mv[m].y != z->mv[o].y)
			soften(p + y*8*s + x*8, s, 1, 8, z->edge);
	}
}

/* ---- coefficients ---- */

/* level is in scan order. Its sizes, up to 7, are kept for the next blocks */
static int code_block(ZsxFastVideo *z, int16_t *level, int count, int plane, int inter, int bx, int by, int *coef) {
	int bw = (plane ? z->pw/2 : z->pw)/8, at = by*bw + bx, chroma = plane > 0;
	uint8_t *counts = z->count[plane], *mine = z->level[plane] + (size_t)at*64;
	const uint8_t *beside = bx ? mine - 64 : NULL, *above = by ? mine - (size_t)bw*64 : NULL;
	int l = bx ? counts[at-1] : 0, u = by ? counts[at-bw] : 0, o = z->before[plane][at];
	int near = l + u, k, s1 = 0, s2 = 0, kind = inter*2 + chroma, last;
	int band = near == 0 ? 0 : near < 3 ? 1 : near < 6 ? 2 : near < 12 ? 3 : near < 24 ? 4 : near < 48 ? 5 : near < 80 ? 6 : 7;
	int then = o == 0 ? 0 : o < 3 ? 1 : o < 8 ? 2 : o < 20 ? 3 : 4;
	const int *step = z->step[inter][chroma];
	uint32_t *pa, *pb, *pc;
	count = number(z, count+1, 6, 6, kind*8 + band, kind*8 + then,
		inter*64 + (l > 7 ? 7 : l)*8 + (u > 7 ? 7 : u), z->wn[inter]) - 1;
	if (count > 64) { z->bad = 1; return 0; }
	counts[at] = (uint8_t)count;
	memset(mine, 0, 64);
	if (!count) return 0;
	last = count <= 2 ? count-1 : count <= 4 ? 2 : count <= 8 ? 3 : count <= 16 ? 4 : count <= 32 ? 5 : 6;
	pa = z->ca + kind*64*16*SLOT; pb = z->cb + kind*16*8*SLOT; pc = z->cc + (kind*8 + last)*64*SLOT;
	for (k = count-1; k >= 0; k--) {
		int v = level[k], m = v < 0 ? -v : v, e = k == count-1, n;
		int side = (beside ? beside[k] : 0) + (above ? above[k] : 0);
		int recent = s1*2 + s2, zone = k < 12 ? k : k < 16 ? 12 : k < 24 ? 13 : k < 40 ? 14 : 15;
		uint32_t *a = pa + (k*16 + (recent > 15 ? 15 : recent))*SLOT;
		uint32_t *b = pb + (zone*8 + (side > 7 ? 7 : side))*SLOT, *c = pc + k*SLOT;
		n = e; /* the last one cannot be zero */
		while (n < SLOT-1 && decide(z, m > n, a+n, b+n, c+n, z->wc[kind][n])) n++;
		if (n == SLOT-1) { /* rare and large : size then bits, all flat */
			int rest = m - n + 1, size = z->encoder ? size_of(rest) : 0;
			size = direct(z, size, 4);
			rest = size ? (int)direct(z, rest & ((1 << size)-1), size) | (1 << size) : 1;
			n += rest - 1;
		}
		m = n;
		if (m) {
			int q = step[k]*m;
			if (z->encoder) direct(z, v < 0, 1);
			else v = direct(z, 0, 1) ? -1 : 1;
			q = q > 32767 ? 32767 : q;
			coef[scan[k]] = v < 0 ? -q : q;
		}
		mine[k] = (uint8_t)(m > 7 ? 7 : m);
		s2 = s1; s1 = m > 7 ? 7 : m;
	}
	return count;
}

/* turns a difference into levels, returns how many have to be sent */
static int quantise(ZsxFastVideo *z, const uint8_t *s, int ss, const uint8_t *d, int ds, int inter, int chroma, int16_t *level) {
	int in[64], out[64], x, y, k, count = 0, big = 0, worth = 0, run = 0;
	const int *step = z->step[inter][chroma];
	for (y = 0; y < 8; y++) for (x = 0; x < 8; x++) in[y*8+x] = s[y*ss+x] - d[y*ds+x];
	forward(in, out);
	for (k = 0; k < 64; k++) {
		int c = out[scan[k]], a = c < 0 ? -c : c, q = step[k];
		int m = (a*64 + (!k && !inter ? 32 : inter ? ZSV_DZ_INTER : ZSV_DZ_INTRA)*q) / (64*q);
		level[k] = (int16_t)(c < 0 ? -m : m);
		if (m) {
			count = k+1;
			if (m > 1) big = 1;
			worth += run < 4 ? 3 : run < 8 ? 2 : run < 16 ? 1 : 0;
			run = 0;
		} else run++;
	}
	/* a lone small coefficient costs more than what it shows */
	if (inter && !big && worth < 4) memset(level, 0, 64*sizeof(*level)), count = 0;
	return count;
}

/* ---- motion search ---- */

static int differ(const uint8_t *a, int as, const uint8_t *b, int bs, int n, int stop) {
	int x, y, sum = 0;
	for (y = 0; y < n; y++, a += as, b += bs) {
		int row = 0;
		for (x = 0; x < n; x++) { int d = a[x] - b[x]; row += d < 0 ? -d : d; }
		sum += row;
		if (sum >= stop) return sum;
	}
	return sum;
}
typedef struct { const uint8_t *s, *r; int ss, rs, bx, by, px, py, best, x, y; } Search;
static void try_vector(ZsxFastVideo *z, Search *q, int x, int y) {
	uint8_t t[256];
	int cost, dx = x - q->px, dy = y - q->py;
	if (!reachable(z, q->bx, q->by, x, y) || abs(x) > 250 || abs(y) > 250) return;
	cost = z->lambda*(2*size_of(2*abs(dx)+1) + 2*size_of(2*abs(dy)+1) + 2);
	if (cost >= q->best) return;
	if ((x | y) & 1) {
		move_luma(q->r, q->rs, x, y, t, 16);
		cost += differ(q->s, q->ss, t, 16, 16, q->best - cost);
	} else cost += differ(q->s, q->ss, q->r + (y >> 1)*q->rs + (x >> 1), q->rs, 16, q->best - cost);
	if (cost < q->best) q->best = cost, q->x = x, q->y = y;
}
static int search(ZsxFastVideo *z, int bx, int by, Vector guess, Vector *found) {
	static const int8_t around[8][2] = {{1,0},{-1,0},{0,1},{0,-1},{1,1},{-1,1},{1,-1},{-1,-1}};
	int at = by*z->mw + bx, step, k;
	Search q = { z->src[0] + (by*z->stride[0] + bx)*16, z->ref[0] + (by*z->stride[0] + bx)*16,
		z->stride[0], z->stride[0], bx, by, guess.x, guess.y, 1 << 30, 0, 0 };
	try_vector(z, &q, 0, 0);
	try_vector(z, &q, guess.x, guess.y);
	if (bx) try_vector(z, &q, z->mv[at-1].x, z->mv[at-1].y);
	if (by) try_vector(z, &q, z->mv[at-z->mw].x, z->mv[at-z->mw].y);
	if (by && bx+1 < z->mw) try_vector(z, &q, z->mv[at-z->mw+1].x, z->mv[at-z->mw+1].y);
	try_vector(z, &q, z->old[at].x, z->old[at].y);
	if (q.best > 256) {
		for (step = 32; step >= 2; step >>= 1) {
			int again = 1, turns = 0;
			while (again && turns++ < 16) {
				int x = q.x & ~1, y = q.y & ~1, was = q.best;
				for (k = 0; k < 8; k++) try_vector(z, &q, x + around[k][0]*step, y + around[k][1]*step);
				again = q.best < was;
			}
		}
		{
			int x = q.x, y = q.y;
			for (k = 0; k < 8; k++) try_vector(z, &q, x + around[k][0], y + around[k][1]);
		}
	}
	found->x = (int16_t)q.x; found->y = (int16_t)q.y;
	return q.best;
}

/* ---- pictures ---- */

static int middle(int a, int b, int c) { return a < b ? (b < c ? b : a < c ? c : a) : (a < c ? a : b < c ? c : b); }

static void code_picture(ZsxFastVideo *z, int key) {
	int bx, by, i, p, planes = z->color ? 3 : 1, bw = z->pw/8;
	int16_t level[64];
	int coef[64];
	memset(coef, 0, sizeof(coef));
	memset(level, 0, sizeof(level));
	for (by = 0; by < z->mh && !z->bad; by++) for (bx = 0; bx < z->mw; bx++) {
		int at = by*z->mw + bx, intra = key;
		int s = z->stride[0];
		uint8_t *d = z->rec[0] + (by*s + bx)*16;
		const uint8_t *src = z->encoder ? z->src[0] + (by*s + bx)*16 : NULL;
		Vector v = {0, 0};
		if (!key) {
			Vector zero = {0, 0}, l = bx ? z->mv[at-1] : zero, u = by ? z->mv[at-z->mw] : l;
			Vector r = by && bx+1 < z->mw ? z->mv[at-z->mw+1] : u, g;
			int around = (bx ? z->intra[at-1] : 0) + (by ? z->intra[at-z->mw] : 0);
			g.x = (int16_t)middle(l.x, u.x, r.x); g.y = (int16_t)middle(l.y, u.y, r.y);
			if (z->encoder) {
				int cost = search(z, bx, by, g, &v), flat = 0, mean = 0, x, y;
				for (y = 0; y < 16; y++) for (x = 0; x < 16; x++) mean += src[y*s+x];
				mean = (mean + 128) >> 8;
				for (y = 0; y < 16; y++) for (x = 0; x < 16; x++) { int e = src[y*s+x] - mean; flat += e < 0 ? -e : e; }
				intra = cost > flat*3/4 + 40*z->lambda;
			}
			intra = decide(z, intra, z->na + (240+around)*WIDE, z->nb + 240*WIDE, z->nc + 240*WIDE, z->wn[2][WIDE-1]);
			if (!intra) for (i = 0; i < 2; i++) {
				int a = i ? l.y : l.x, b = i ? u.y : u.x, c = i ? r.y : r.x, h = i ? g.y : g.x;
				int e = (i ? v.y : v.x) - h, spread = abs(a-b) + abs(b-c), n;
				int first = i ? v.x != g.x : 0, o = i ? z->old[at].y : z->old[at].x;
				n = number(z, (e < 0 ? -2*e-1 : 2*e) + 1, 9, 3, 128 + i*16 + (spread > 15 ? 15 : spread),
					128 + i*8 + first*4 + (a == b)*2 + (b == c), 128 + i*8 + (o == h) + 2*(abs(o-h) > 4), z->wn[2]) - 1;
				e = n & 1 ? -(n+1)/2 : n/2;
				e += h;
				if (i) v.y = (int16_t)clamp(e, -1000, 1000); else v.x = (int16_t)clamp(e, -1000, 1000);
			}
			if (intra) v = zero;
			else if (!reachable(z, bx, by, v.x, v.y)) { z->bad = 1; return; }
		}
		z->mv[at] = v;
		z->intra[at] = (uint8_t)intra;
		if (!intra) {
			move_luma(z->ref[0] + (by*s + bx)*16, s, v.x, v.y, d, s);
			for (p = 1; p < planes; p++)
				move_chroma(z->ref[p] + (by*z->stride[p] + bx)*8, z->stride[p], v.x, v.y, z->rec[p] + (by*z->stride[p] + bx)*8, z->stride[p]);
		}
		for (i = 0; i < 4 + (planes-1); i++) {
			int plane = i < 4 ? 0 : i-3, x8 = plane ? bx : bx*2 + (i&1), y8 = plane ? by : by*2 + (i>>1);
			int st = z->stride[plane], n = 0;
			uint8_t *o = z->rec[plane] + (y8*st + x8)*8;
			const uint8_t *q = z->encoder ? z->src[plane] + (y8*st + x8)*8 : NULL;
			if (intra) {
				int mode = 0;
				if (!plane) {
					int la = x8 ? z->intra[(y8 >> 1)*z->mw + ((x8-1) >> 1)] : 0, near = (x8 ? 1 : 0) + (y8 ? 2 : 0);
					if (z->encoder) {
						int best = 1 << 30, k;
						for (k = 0; k < 4; k++) {
							int c;
							guess_block(o, st, k, x8, y8);
							c = differ(q, st, o, st, 8, best) + (k ? 2*z->lambda : 0);
							if (c < best) best = c, mode = k;
						}
					}
					mode = number(z, mode+1, 2, 2, 200 + near, 200 + la, 200 + key, z->wn[2]) - 1;
					if (mode > 3) { z->bad = 1; return; }
				}
				guess_block(o, st, mode, x8, y8);
			}
			if (z->encoder) n = quantise(z, q, st, o, st, !intra, plane > 0, level);
			n = code_block(z, level, n, plane, !intra, x8, y8, coef);
			if (n == 1) { /* a lone mean : the full transform would give the same */
				int dc = (64*((64*coef[0] + 64) >> 7) + 2048) >> 12, x, y;
				for (y = 0; y < 8; y++) for (x = 0; x < 8; x++) o[y*st+x] = (uint8_t)clip(o[y*st+x] + dc);
				coef[0] = 0;
			} else if (n) {
				add_inverse(coef, o, st);
				memset(coef, 0, sizeof(coef));
			}
			if (z->bad) return;
		}
	}
	(void)bw;
}

static void finish_picture(ZsxFastVideo *z) {
	int p;
	Vector *v = z->old;
	smooth_picture(z);
	borders(z, z->rec);
	for (p = 0; p < 3; p++) {
		uint8_t *t = z->ref[p], *c = z->before[p];
		z->ref[p] = z->rec[p]; z->rec[p] = t;
		z->before[p] = z->count[p]; z->count[p] = c;
	}
	z->old = z->mv; z->mv = v;
	z->ready = 1;
}

/* is the picture so unlike the last one that starting over is cheaper */
static int scene_cut(const ZsxFastVideo *z) {
	int64_t moved = 0, flat = 0;
	int x, y, s = z->stride[0];
	for (y = 0; y + 8 <= z->ph; y += 8) for (x = 0; x + 8 <= z->pw; x += 8) {
		const uint8_t *a = z->src[0] + y*s + x, *b = z->ref[0] + y*s + x;
		int i, j, ma = 0, mb = 0;
		for (j = 0; j < 8; j++) for (i = 0; i < 8; i++) ma += a[j*s+i], mb += b[j*s+i];
		moved += abs(ma - mb);
		if (x) { int mc = 0; for (j = 0; j < 8; j++) for (i = 0; i < 8; i++) mc += a[j*s+i-8]; flat += abs(ma - mc); }
	}
	return moved > 2*flat && moved > (int64_t)z->pw*z->ph*10;
}

static void start_coder(ZsxFastVideo *z) {
	z->low = 0; z->range = 0xFFFFFFFFu; z->cache = 0; z->pending = 1; z->at = 0; z->bad = 0;
}
static void start_decoder(ZsxFastVideo *z, const uint8_t *data, size_t size) {
	int i;
	z->in = data; z->at = 0; z->end = size; z->bad = 0;
	z->range = 0xFFFFFFFFu; z->code = 0;
	for (i = 0; i < 4; i++) z->code = (z->code << 8) | next_byte(z);
}

int zsx_fast_encode(ZsxFastVideo *z, const uint8_t *const planes[3], const int strides[3], int *key, const uint8_t **out, size_t *size) {
	int p, y, i;
	if (!z || !z->encoder) return -1;
	for (p = 0; p < (z->color ? 3 : 1); p++) {
		int w = p ? z->w/2 : z->w, h = p ? z->h/2 : z->h, pw = p ? z->pw/2 : z->pw, ph = p ? z->ph/2 : z->ph;
		for (y = 0; y < ph; y++) {
			uint8_t *d = z->src[p] + y*z->stride[p];
			memcpy(d, planes[p] + (ptrdiff_t)(y < h ? y : h-1)*strides[p], w);
			memset(d + w, d[w-1], pw - w);
		}
	}
	if (!z->ready || scene_cut(z)) *key = 1;
	if (*key) model_reset(z);
	start_coder(z);
	code_picture(z, *key);
	for (i = 0; i < 5; i++) carry(z);
	if (z->bad) return -1;
	finish_picture(z);
	/* the first byte is always zero */
	*out = z->out + 1; *size = z->at - 1;
	return 0;
}

int zsx_fast_decode(ZsxFastVideo *z, const uint8_t *data, size_t size, int key) {
	if (!z || z->encoder || !data || size < 4 || (!key && !z->ready)) return -1;
	if (key) model_reset(z);
	start_decoder(z, data, size);
	code_picture(z, key);
	if (z->bad || z->at != size) { z->ready = 0; return -1; }
	finish_picture(z);
	return 0;
}

const uint8_t *zsx_fast_plane(const ZsxFastVideo *z, int plane, int *stride) {
	*stride = z->stride[plane];
	return z->ref[plane];
}

void zsx_fast_close(ZsxFastVideo *z) {
	int i, p;
	if (!z) return;
	for (p = 0; p < 3; p++) {
		for (i = 0; i < 3; i++) free(z->mem[i][p]);
		free(z->count[p]); free(z->before[p]); free(z->level[p]);
	}
	free(z->mv); free(z->old); free(z->intra); free(z->out);
	free(z->ca); free(z->cb); free(z->cc); free(z->na); free(z->nb); free(z->nc);
	free(z);
}

static void start_model(ZsxFastVideo *z);

ZsxFastVideo *zsx_fast_open(int width, int height, int color, int quality, int encoder) {
	ZsxFastVideo *z;
	int i, p, scale, ok = 1;
	if (width < 2 || height < 2 || width > 4096 || height > 4096 || (width | height) & 1 || quality < 1 || quality > 100) return NULL;
	if (!(z = calloc(1, sizeof(*z)))) return NULL;
	z->w = width; z->h = height; z->color = !!color; z->quality = quality; z->encoder = !!encoder;
	z->pw = (width+15) & ~15; z->ph = (height+15) & ~15; z->mw = z->pw/16; z->mh = z->ph/16;
	for (p = 0; p < (color ? 3 : 1); p++) {
		int w = p ? z->pw/2 : z->pw, h = p ? z->ph/2 : z->ph, pad = p ? PAD/2 : PAD;
		size_t blocks = (size_t)(w/8)*(h/8), bytes = (size_t)(w + 2*pad)*(h + 2*pad);
		z->stride[p] = w + 2*pad;
		for (i = encoder ? 0 : 1; i < 3; i++) if (!(z->mem[i][p] = calloc(1, bytes))) ok = 0;
		z->count[p] = calloc(1, blocks); z->before[p] = calloc(1, blocks); z->level[p] = calloc(64, blocks);
		if (!z->count[p] || !z->before[p] || !z->level[p]) ok = 0;
		if (ok) {
			size_t o = (size_t)pad*z->stride[p] + pad;
			if (encoder) z->src[p] = z->mem[0][p] + o;
			z->ref[p] = z->mem[1][p] + o; z->rec[p] = z->mem[2][p] + o;
		}
	}
	z->mv = calloc((size_t)z->mw*z->mh, sizeof(Vector)); z->old = calloc((size_t)z->mw*z->mh, sizeof(Vector));
	z->intra = calloc(z->mw, z->mh);
	z->ca = malloc(COEF_A*SLOT*4); z->cb = malloc(COEF_B*SLOT*4); z->cc = malloc(COEF_C*SLOT*4);
	z->na = malloc(NUM_CTX*WIDE*4); z->nb = malloc(NUM_CTX*WIDE*4); z->nc = malloc(NUM_CTX*WIDE*4);
	if (encoder) { z->end = (size_t)z->pw*z->ph*4 + 65536; z->out = malloc(z->end); if (!z->out) ok = 0; }
	if (!ok || !z->mv || !z->old || !z->intra || !z->ca || !z->cb || !z->cc || !z->na || !z->nb || !z->nc) { zsx_fast_close(z); return NULL; }

	scale = quality < 50 ? 5000/quality : 200 - 2*quality;
	for (i = 0; i < 64; i++) {
		int u = scan[i] & 7, v = scan[i] >> 3, a = (base_luma[scan[i]]*scale*16 + 50)/100, b = ((ZSV_FLAT + ZSV_SLOPE*(u+v))*scale*16 + 50)/100;
		int c = ((17 + 6*(u+v))*scale*16 + 50)/100;
		z->step[0][0][i] = clamp(a, 16, 8191); z->step[1][0][i] = clamp(b, 16, 8191);
		z->step[0][1][i] = z->step[1][1][i] = clamp(c, 16, 8191);
	}
	z->lambda = 2 + scale/12;
	z->edge = 1 + scale*ZSV_EDGE/64;
	start_model(z);
	return z;
}

static void start_model(ZsxFastVideo *z) {
	int i, x;
	for (i = 0; i < 4096; i++) {
		int f = i & 127;
		z->squash[i] = (uint16_t)((curve[i >> 7]*(128-f) + curve[(i >> 7)+1]*f) >> 7);
	}
	for (i = 0, x = 0; i < 4096; i++) {
		while (x < 4095 && z->squash[x] < i*16+8) x++;
		z->stretch[i] = x - 2048;
	}
	for (i = 0; i < 1024; i++) z->speed[i] = 16384/(i+i+3);
}

/* ---- sound ---- */

ZsxFastVideo *zsx_fast_open_levels(int encoder) {
	ZsxFastVideo *z = calloc(1, sizeof(*z));
	if (!z) return NULL;
	z->encoder = !!encoder;
	z->na = malloc(NUM_CTX*WIDE*4); z->nb = malloc(NUM_CTX*WIDE*4); z->nc = malloc(NUM_CTX*WIDE*4);
	if (!z->na || !z->nb || !z->nc) { zsx_fast_close(z); return NULL; }
	start_model(z);
	return z;
}
static int grade(int v) { return v < 6 ? v : v < 8 ? 6 : v < 11 ? 7 : v < 16 ? 8 : v < 24 ? 9 : v < 36 ? 10 : v < 60 ? 11 : v < 100 ? 12 : v < 200 ? 13 : v < 500 ? 14 : 15; }

/* a level is guessed from the two below it, the same place one block earlier,
 * and the other channel */
static void code_levels(ZsxFastVideo *z, int32_t *levels, int frames, int channels, int bins) {
	int f, ch, i;
	for (f = 0; f < frames; f++) for (ch = 0; ch < channels; ch++) {
		int32_t *v = levels + ((size_t)f*channels + ch)*bins;
		const int32_t *was = f ? v - (size_t)channels*bins : NULL, *other = ch ? v - bins : NULL;
		int s1 = 0, s2 = 0;
		for (i = 0; i < bins && !z->bad; i++) {
#define SIZE(p, k) ((p) && (k) >= 0 && (k) < bins ? ((p)[k] < 0 ? ((p)[k] < -2000 ? 2000 : -(p)[k]) : (p)[k] > 2000 ? 2000 : (p)[k]) : 0)
			int before = SIZE(was, i-1) + 2*SIZE(was, i) + SIZE(was, i+1), beside = SIZE(other, i);
			int low = grade(2*s1 + s2), zone = size_of(i/4 + 1), m = 0, n;
			if (z->encoder) m = v[i] < 0 ? -(v[i]+1)+1 : v[i];
			n = m > 510 ? 511 : m;
			n = number(z, n+1, 9, 3, low*16 + grade(before), zone*16 + grade(s1 + s2 + before/2),
				(beside > 2 ? 3 : beside)*64 + (ch*4 + (low > 11 ? 3 : low/4))*8 + (zone > 7 ? 7 : zone), z->wn[ch]) - 1;
			if (n > 511) { z->bad = 1; return; }
			if (n == 511) { /* rare : flat bits */
				int rest = m - 510, size = z->encoder ? size_of(rest) : 0;
				size = direct(z, size, 5);
				if (size > 30) { z->bad = 1; return; }
				rest = size ? (int)(direct(z, rest & ((1u << size)-1), size) | (1u << size)) : 1;
				if (rest > INT32_MAX - 510) { z->bad = 1; return; }
				n = 510 + rest;
			}
			if (z->encoder) { if (n) direct(z, v[i] < 0, 1); }
			else v[i] = n && direct(z, 0, 1) ? -n : n;
			s2 = s1; s1 = n > 2000 ? 2000 : n;
		}
	}
}
int zsx_fast_pack_levels(ZsxFastVideo *z, const int32_t *levels, int frames, int channels, int bins, const uint8_t **out, size_t *size) {
	size_t want = (size_t)frames*channels*bins*10 + 64;
	int i;
	if (z->end < want) {
		uint8_t *more = realloc(z->out, want);
		if (!more) return -1;
		z->out = more; z->end = want;
	}
	model_reset(z);
	start_coder(z);
	code_levels(z, (int32_t *)levels, frames, channels, bins);
	for (i = 0; i < 5; i++) carry(z);
	*out = z->out + 1; *size = z->at - 1;
	return z->bad ? -1 : 0;
}
int zsx_fast_unpack_levels(ZsxFastVideo *z, const uint8_t *data, size_t size, int32_t *levels, int frames, int channels, int bins) {
	if (size < 4) return -1;
	model_reset(z);
	start_decoder(z, data, size);
	code_levels(z, levels, frames, channels, bins);
	return z->bad || z->at != size ? -1 : 0;
}
