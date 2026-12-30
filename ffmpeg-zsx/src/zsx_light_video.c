/* ZSXD version 4, see zsx_light_video.h.
 * Everything here is arranged for the decoder to have little to do : one table
 * look-up gives a whole symbol, an untouched block is one symbol, the transform
 * only adds and shifts. What it takes to choose well is left to the coder. */
#include "zsx_light_video.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define PAD 32
#define BITS 11
#define ONE (1 << BITS)
#define SYMS 64

/* contexts, all in one line of tables */
#define TOK_FIRST 6
#define TOK_KIND (TOK_FIRST + 5*3*3)
#define C_TOK 0				/* what comes after a coefficient */
#define C_MB (C_TOK + 4*TOK_KIND)	/* what a 16x16 block is */
#define C_CHROMA (C_MB + 20)
#define C_MOVE (C_CHROMA + 6)
#define C_MODE (C_MOVE + 6)
#define C_LEVEL (C_MODE + 25)
#define C_RUN (C_LEVEL + 8)
#define CONTEXTS (C_RUN + 4)
#define TOKENS 22
#define MB_SKIP 0
#define MB_INTER 1
#define MB_SPLIT 17
#define MB_INTRA 33
#define MB_SYMS 49

#ifndef LAMBDA
#define LAMBDA 0.16f
#endif
#ifndef PRIOR
#define PRIOR 96
#endif
#ifndef RF0
#define RF0 16
#endif
#ifndef RF1
#define RF1 2
#endif
#ifndef EDGE
#define EDGE 48
#endif
#ifndef ROUND
#define ROUND 0.5f
#endif
#ifndef LIMIT
#define LIMIT 4000
#endif

typedef struct { int16_t x, y; } Vector;
typedef struct { uint16_t start, freq; } Slice;

struct ZsxLightVideo {
	int w, h, color, encoder;
	int pw, ph, mw, mh, bw;
	uint8_t *mem[3][3], *src[3], *ref[3], *rec[3];
	int stride[3];
	int16_t step[2][64];		/* [chroma], in scan order, for the inverse */
	float back[2][64];			/* the coder : from a sum to a level */
	float worth[2][64];			/* what one step of error is, squared */
	int edge, ready;
	float lambda;
	Vector *mv;					/* one for each 8x8 block */
	uint8_t *kind;				/* 0 skipped 1 moved 2 intra */
	uint8_t *mode;				/* of each 8x8 block, 4 when not intra */
	uint8_t *count[3], *before[3];
	/* the tables */
	uint8_t (*symbol)[ONE];
	Slice (*slice)[SYMS];
	uint16_t (*seen)[SYMS];
	int total[CONTEXTS], fresh[CONTEXTS];
	/* reading */
	uint32_t state;
	const uint8_t *in, *end, *bit_in, *bit_end;
	uint64_t hold;
	int held, bad;
	/* writing */
	uint16_t (*price)[SYMS];	/* in 1/256 of a bit */
	Slice *list;
	size_t listed, list_room, bits_at, bits_room, out_room;
	uint8_t *bits, *out;
	int commit;
	uint32_t spent;
};

static const uint8_t scan[64] = {
	0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,
	35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63
};
/* tokens : none left, or so many zeroes then a level. The last of each level
 * stands for longer runs, the last level for larger ones */
static const uint8_t tok_level[TOKENS] = {0, 1,1,1,1,1,1,1,1,1, 2,2,2,2,2,2, 3,3,3, 4,4,4};
static const uint8_t tok_run[TOKENS] = {0, 0,1,2,3,4,5,6,7,8, 0,1,2,3,4,5, 0,1,2, 0,1,2};
static const uint8_t tok_long[TOKENS] = {0, 0,0,0,0,0,0,0,0,1, 0,0,0,0,0,1, 0,0,1, 0,0,1};
static const uint8_t zone[64] = {
	0,0,0,1,1,1,2,2,2,2,2,3,3,3,3,3,3,3,3,3,3,4,4,4,4,4,4,4,4,4,4,4,
	4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4
};

static int clamp(int x, int lo, int hi) { return x < lo ? lo : x > hi ? hi : x; }
static int size_of(unsigned v) { int e = 0; while (v > 1) v >>= 1, e++; return e; }

/* ---- tables ---- */

static int alphabet(int c) {
	return c < C_MB ? TOKENS : c < C_CHROMA ? MB_SYMS : c < C_MOVE ? 4 : c < C_MODE ? 23 : c < C_LEVEL ? 4 : c < C_RUN ? 24 : 64;
}
#ifdef TRAIN
static unsigned train[CONTEXTS][SYMS];
#endif
static int first_guess(int c, int i) { return c >= C_MB && c < C_CHROMA && !i ? 8 : 2; }

static void rebuild(ZsxLightVideo *z, int c) {
	int n = alphabet(c), i, at = 0, big = 0, sum = 0, f[SYMS];
	uint32_t scale = ((uint32_t)(ONE - n) << 16) / (uint32_t)z->total[c];
	for (i = 0; i < n; i++) {
		f[i] = 1 + (int)((z->seen[c][i]*scale) >> 16);
		sum += f[i];
		if (f[i] > f[big]) big = i;
	}
	f[big] += ONE - sum;
	for (i = 0; i < n; i++) {
		z->slice[c][i].start = (uint16_t)at; z->slice[c][i].freq = (uint16_t)f[i];
		if (!z->encoder) memset(z->symbol[c] + at, i, f[i]);
		else z->price[c][i] = (uint16_t)(256*log2f((float)ONE/f[i]) + 0.5f);
		at += f[i];
	}
	z->fresh[c] = 0;
}
static void reset_tables(ZsxLightVideo *z) {
	int c, i;
	for (c = 0; c < CONTEXTS; c++) {
		z->total[c] = 0;
		for (i = 0; i < alphabet(c); i++) z->total[c] += z->seen[c][i] = first_guess(c, i);
		rebuild(z, c);
	}
}
/* tables follow what was seen, the less they knew the sooner */
static void refresh(ZsxLightVideo *z) {
	int c, i;
	for (c = 0; c < CONTEXTS; c++) if (z->fresh[c] > RF0 + (z->total[c] >> RF1)) {
		z->total[c] += z->fresh[c];
		if (z->total[c] > LIMIT) {
			z->total[c] = 0;
			for (i = 0; i < alphabet(c); i++) z->total[c] += z->seen[c][i] = (uint16_t)((z->seen[c][i]+1) >> 1);
		}
		rebuild(z, c);
	}
}

/* ---- reading and writing ---- */

static inline int get(ZsxLightVideo *z, int c) {
	uint32_t x = z->state, low = x & (ONE-1);
	int s = z->symbol[c][low];
	Slice t = z->slice[c][s];
	x = t.freq*(x >> BITS) + low - t.start;
	if (x < 65536) {
		if (z->end - z->in >= 2) x = x << 16 | z->in[0] | (uint32_t)z->in[1] << 8, z->in += 2;
		else z->bad = 1, x |= 65536;
	}
	z->state = x;
	z->seen[c][s]++; z->fresh[c]++;
	return s;
}
/* bits nothing is known about, in a line of their own. 16 at most */
static inline unsigned get_bits(ZsxLightVideo *z, int n) {
	unsigned v;
	while (z->held < n) {
		if (z->bit_in == z->bit_end) { z->bad = 1; z->hold <<= 8; }
		else z->hold = z->hold << 8 | *z->bit_in++;
		z->held += 8;
	}
	z->held -= n;
	v = (unsigned)(z->hold >> z->held) & ((1u << n)-1);
	return v;
}
static void put(ZsxLightVideo *z, int c, int s) {
	z->spent += z->price[c][s];
	if (!z->commit) return;
	if (z->listed == z->list_room) { z->bad = 1; return; }
	z->list[z->listed++] = z->slice[c][s];
#ifdef TRAIN
	train[c][s]++;
#endif
	z->seen[c][s]++; z->fresh[c]++;
}
static void put_bits(ZsxLightVideo *z, unsigned v, int n) {
	z->spent += 256*n;
	if (!z->commit || !n) return;
	z->hold = z->hold << n | (v & ((1u << n)-1)); z->held += n;
	while (z->held >= 8) {
		if (z->bits_at == z->bits_room) { z->bad = 1; return; }
		z->held -= 8; z->bits[z->bits_at++] = (uint8_t)(z->hold >> z->held);
	}
}
/* numbers : small ones are symbols, the others a size and flat bits */
static void put_number(ZsxLightVideo *z, int c, int v, int plain) {
	if (v < 1 << plain) put(z, c, v);
	else { int e = size_of(v); put(z, c, (1 << plain) + e - plain); put_bits(z, v, e); }
}
static inline int get_number(ZsxLightVideo *z, int c, int plain) {
	int s = get(z, c);
	if (s < 1 << plain) return s;
	s += plain - (1 << plain);
	return 1 << s | (int)get_bits(z, s);
}

/* ---- transform : the 8x8 one of H.264, on eight lanes of 16 bits ---- */

static const int8_t basis[8][8] = {
	{8,8,8,8,8,8,8,8}, {12,10,6,3,-3,-6,-10,-12}, {8,4,-4,-8,-8,-4,4,8}, {10,-3,-12,-6,6,12,3,-10},
	{8,-8,-8,8,8,-8,-8,8}, {6,-12,3,10,-10,-3,12,-6}, {4,-8,8,-4,-4,8,-8,4}, {3,-6,10,-12,12,-10,6,-3}
};
static const float norm[8] = {512, 578, 320, 578, 512, 578, 320, 578}; /* sums of the squares */
/* 4096 over the square root of two of them, in 1/1024 */
static const uint8_t sort[8] = {0,1,2,1,0,1,2,1};
static const int gain[3][3] = {{8192,7710,10362}, {7710,7257,9753}, {10362,9753,13107}};
static void forward(const int16_t *in, int *out) {
	int t[64], x, y, u, v;
	for (y = 0; y < 8; y++) for (u = 0; u < 8; u++) {
		int s = 0;
		for (x = 0; x < 8; x++) s += basis[u][x]*in[y*8+x];
		t[u*8+y] = s;
	}
	for (u = 0; u < 8; u++) for (v = 0; v < 8; v++) {
		int s = 0;
		for (y = 0; y < 8; y++) s += basis[v][y]*t[u*8+y];
		out[v*8+u] = s;
	}
}
static inline void pass(int16_t *restrict d, const int16_t *restrict s) {
	int i;
	for (i = 0; i < 8; i++) {
		int16_t s0 = s[i], s1 = s[8+i], s2 = s[16+i], s3 = s[24+i], s4 = s[32+i], s5 = s[40+i], s6 = s[48+i], s7 = s[56+i];
		int16_t a0 = s0+s4, a2 = s0-s4, a4 = (int16_t)(s2 >> 1) - s6, a6 = (int16_t)(s6 >> 1) + s2;
		int16_t b0 = a0+a6, b2 = a2+a4, b4 = a2-a4, b6 = a0-a6;
		int16_t a1 = s5-s3-s7-(int16_t)(s7 >> 1), a3 = s1+s7-s3-(int16_t)(s3 >> 1);
		int16_t a5 = s7-s1+s5+(int16_t)(s5 >> 1), a7 = s3+s5+s1+(int16_t)(s1 >> 1);
		int16_t b1 = (int16_t)(a7 >> 2) + a1, b7 = a7 - (int16_t)(a1 >> 2);
		int16_t b3 = a3 + (int16_t)(a5 >> 2), b5 = (int16_t)(a3 >> 2) - a5;
		d[i] = b0+b7; d[56+i] = b0-b7; d[8+i] = b2+b5; d[48+i] = b2-b5;
		d[16+i] = b4+b3; d[40+i] = b4-b3; d[24+i] = b6+b1; d[32+i] = b6-b1;
	}
}
#if defined(__clang__) || (defined(__GNUC__) && __GNUC__ >= 12)
#define HAVE_LANES
typedef int16_t Lane __attribute__((vector_size(16)));
static inline void turn(int16_t *p) {
	Lane r[8], t[8];
	int i;
	memcpy(r, p, 128);
	for (i = 0; i < 4; i++) {
		t[i*2] = __builtin_shufflevector(r[i], r[i+4], 0,8,1,9,2,10,3,11);
		t[i*2+1] = __builtin_shufflevector(r[i], r[i+4], 4,12,5,13,6,14,7,15);
	}
	for (i = 0; i < 4; i++) {
		r[i*2] = __builtin_shufflevector(t[i], t[i+4], 0,8,1,9,2,10,3,11);
		r[i*2+1] = __builtin_shufflevector(t[i], t[i+4], 4,12,5,13,6,14,7,15);
	}
	for (i = 0; i < 4; i++) {
		t[i*2] = __builtin_shufflevector(r[i], r[i+4], 0,8,1,9,2,10,3,11);
		t[i*2+1] = __builtin_shufflevector(r[i], r[i+4], 4,12,5,13,6,14,7,15);
	}
	memcpy(p, t, 128);
}
#else
static void turn(int16_t *p) {
	int x, y;
	for (y = 0; y < 8; y++) for (x = 0; x < y; x++) { int16_t t = p[y*8+x]; p[y*8+x] = p[x*8+y]; p[x*8+y] = t; }
}
#endif
/* adds the block to what was guessed, and clears it */
static void add_block(int16_t *coef, int only_mean, uint8_t *restrict d, int stride) {
	int16_t t[64], u[64];
	int x, y;
	if (only_mean) {
		int16_t m = (int16_t)((coef[0] + 32) >> 6);
		for (y = 0; y < 8; y++, d += stride) for (x = 0; x < 8; x++) { int16_t v = d[x] + m; d[x] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
		coef[0] = 0;
		return;
	}
	coef[0] += 32;
	pass(t, coef);
	turn(t);
	pass(u, t);
	turn(u);
	for (y = 0; y < 8; y++, d += stride) for (x = 0; x < 8; x++) {
		int16_t v = d[x] + (int16_t)(u[y*8+x] >> 6);
		d[x] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
	}
	memset(coef, 0, 128);
}

/* ---- prediction ---- */

static void borders(ZsxLightVideo *z, uint8_t **planes) {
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
/* luma moves by quarters of a pixel, through four neighbours */
static const int8_t taps[4][4] = {{0,64,0,0}, {-4,53,18,-3}, {-4,36,36,-4}, {-3,18,53,-4}};
#define MOVER(N) \
static void move_##N(const uint8_t *restrict r, int s, int fx, int fy, uint8_t *restrict o, int os) { \
	int x, y; \
	if (!(fx | fy)) { for (y = 0; y < N; y++, r += s, o += os) memcpy(o, r, N); return; } \
	if (!fy || !fx) { \
		const int8_t *f = taps[fx | fy]; \
		int16_t a = f[0], b = f[1], c = f[2], e = f[3]; \
		ptrdiff_t k = fx ? 1 : s; \
		for (y = 0; y < N; y++, r += s, o += os) for (x = 0; x < N; x++) { \
			int16_t v = (int16_t)(a*r[x-k] + b*r[x] + c*r[x+k] + e*r[x+2*k] + 32) >> 6; \
			o[x] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); \
		} \
		return; \
	} \
	{ \
		int16_t t[(N+3)*N]; \
		const int8_t *f = taps[fx]; \
		int16_t a = f[0], b = f[1], c = f[2], e = f[3]; \
		r -= s; \
		for (y = 0; y < N+3; y++, r += s) for (x = 0; x < N; x++) \
			t[y*N+x] = (int16_t)(a*r[x-1] + b*r[x] + c*r[x+1] + e*r[x+2] + 32) >> 6; \
		f = taps[fy]; a = f[0]; b = f[1]; c = f[2]; e = f[3]; \
		for (y = 0; y < N; y++, o += os) for (x = 0; x < N; x++) { \
			const int16_t *q = t + y*N + x; \
			int16_t v = (int16_t)(a*q[0] + b*q[N] + c*q[2*N] + e*q[3*N] + 32) >> 6; \
			o[x] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); \
		} \
	} \
}
MOVER(16)
MOVER(8)
static void move_luma(const uint8_t *r, int s, Vector v, uint8_t *o, int os, int n) {
	r += (v.y >> 2)*s + (v.x >> 2);
	if (n == 16) move_16(r, s, v.x & 3, v.y & 3, o, os); else move_8(r, s, v.x & 3, v.y & 3, o, os);
}
static void move_chroma(const uint8_t *restrict r, int s, Vector v, uint8_t *restrict o, int os, int n) {
	int x, y, fx = v.x & 7, fy = v.y & 7;
	uint16_t a = (8-fx)*(8-fy), b = fx*(8-fy), c = (8-fx)*fy, d = fx*fy;
	r += (v.y >> 3)*s + (v.x >> 3);
	for (y = 0; y < n; y++, r += s, o += os) for (x = 0; x < n; x++)
		o[x] = (uint8_t)((uint16_t)(a*r[x] + b*r[x+1] + c*r[x+s] + d*r[x+s+1] + 32) >> 6);
}
/* a vector may point into the border, never past it. In pixels, n wide */
static int reachable(const ZsxLightVideo *z, int x, int y, int n, Vector v) {
	x += v.x >> 2; y += v.y >> 2;
	return x >= 2-PAD && y >= 2-PAD && x+n+3 <= z->pw+PAD && y+n+3 <= z->ph+PAD;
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
 * edges of the picture and stay */
static inline void soften(const uint8_t *restrict a, uint8_t *restrict b, uint8_t *restrict c, const uint8_t *restrict d, int16_t t) {
	int i;
	for (i = 0; i < 8; i++) {
		int16_t v = a[i] - 4*b[i] + 4*c[i] - d[i], m = v < 0 ? -v : v, k, p, q;
		m >>= 3;
		k = 2*t - m; k = m < k ? m : k; k = k < 0 ? 0 : k;
		k = v < 0 ? -k : k;
		p = b[i] + k; q = c[i] - k;
		b[i] = (uint8_t)(p < 0 ? 0 : p > 255 ? 255 : p);
		c[i] = (uint8_t)(q < 0 ? 0 : q > 255 ? 255 : q);
	}
}
/* an edge between untouched blocks that moved almost together needs nothing */
static inline int apart(Vector a, Vector b) {
	return (unsigned)(a.x - b.x + 3) > 6 || (unsigned)(a.y - b.y + 3) > 6;
}
#ifdef HAVE_LANES
typedef uint8_t Line __attribute__((vector_size(16)));
/* the same on an upright edge : eight lines are turned, smoothed, turned back */
static void soften_upright(uint8_t *q, int s, int16_t t) {
	uint8_t e[4][8];
	Line r[4], u, v;
	int l;
	for (l = 0; l < 4; l++) memcpy((uint8_t *)&r[l], q + l*s - 2, 4), memcpy((uint8_t *)&r[l] + 4, q + (l+4)*s - 2, 4);
	u = __builtin_shufflevector(r[0], r[1], 0,16,1,17,2,18,3,19,4,20,5,21,6,22,7,23);
	v = __builtin_shufflevector(r[2], r[3], 0,16,1,17,2,18,3,19,4,20,5,21,6,22,7,23);
	r[0] = __builtin_shufflevector(u, v, 0,1,16,17,8,9,24,25,2,3,18,19,10,11,26,27);
	r[1] = __builtin_shufflevector(u, v, 4,5,20,21,12,13,28,29,6,7,22,23,14,15,30,31);
	memcpy(e, r, 32);
	soften(e[0], e[1], e[2], e[3], t);
	memcpy((uint8_t *)&u, e[1], 8); memcpy((uint8_t *)&v, e[2], 8);
	u = __builtin_shufflevector(u, v, 0,16,1,17,2,18,3,19,4,20,5,21,6,22,7,23);
	{
		uint8_t o[16];
		memcpy(o, &u, 16);
		for (l = 0; l < 8; l++) memcpy(q + l*s - 1, o + l*2, 2);
	}
}
#else
static void soften_upright(uint8_t *q, int s, int16_t t) {
	uint8_t e[4][8];
	int l;
	for (l = 0; l < 8; l++) e[0][l] = q[l*s-2], e[1][l] = q[l*s-1], e[2][l] = q[l*s], e[3][l] = q[l*s+1];
	soften(e[0], e[1], e[2], e[3], t);
	for (l = 0; l < 8; l++) q[l*s-1] = e[1][l], q[l*s] = e[2][l];
}
#endif
static void smooth_picture(ZsxLightVideo *z) {
	int bw = z->bw, s = z->stride[0], x, y, k;
	int16_t t = (int16_t)z->edge;
	const Vector *v = z->mv;
	for (y = 0; y < z->mh; y++) for (x = 0; x < z->mw; x++) {
		const uint8_t *kind = z->kind + y*z->mw + x, *n = z->count[0] + y*2*bw + x*2;
		const Vector *m = v + y*2*bw + x*2;
		uint8_t *p = z->rec[0] + (y*s + x)*16;
		int inside = *kind == 2, other;
		if (x) {
			other = inside || kind[-1] == 2;
			for (k = 0; k < 2; k++) if (other || n[k*bw] | n[k*bw-1] || apart(m[k*bw], m[k*bw-1])) soften_upright(p + k*8*s, s, t);
		}
		if (*kind) for (k = 0; k < 2; k++)
			if (inside || n[k*bw] | n[k*bw+1] || apart(m[k*bw], m[k*bw+1])) soften_upright(p + k*8*s + 8, s, t);
		if (y) {
			other = inside || kind[-z->mw] == 2;
			for (k = 0; k < 2; k++) if (other || n[k] | n[k-bw] || apart(m[k], m[k-bw])) {
				uint8_t *q = p + k*8;
				soften(q - 2*s, q - s, q, q + s, t);
			}
		}
		if (*kind) for (k = 0; k < 2; k++) if (inside || n[k] | n[k+bw] || apart(m[k], m[k+bw])) {
			uint8_t *q = p + 8*s + k*8;
			soften(q - 2*s, q - s, q, q + s, t);
		}
	}
}

/* ---- what both sides know before a block ---- */

static int middle(int a, int b, int c) { return a < b ? (b < c ? b : a < c ? c : a) : (a < c ? a : b < c ? c : b); }
/* i is a quarter of the block, or 4 for all of it */
static Vector guess_vector(const ZsxLightVideo *z, int bx, int by, int i, int *spread) {
	Vector zero = {0, 0}, l, u, r, g;
	int x = bx*2 + (i == 1 || i == 3), y = by*2 + (i == 2 || i == 3), at = y*z->bw + x;
	l = x ? z->mv[at-1] : zero;
	u = y ? z->mv[at-z->bw] : l;
	if (i == 3) r = z->mv[at-z->bw-1];
	else if (i == 2) r = z->mv[at-z->bw+1];
	else if (i == 0) r = y ? z->mv[at-z->bw+1] : u;
	else r = y && bx+1 < z->mw ? z->mv[at-z->bw + (i == 4 ? 2 : 1)] : u;
	g.x = (int16_t)middle(l.x, u.x, r.x); g.y = (int16_t)middle(l.y, u.y, r.y);
	{
		int d = abs(l.x-u.x) + abs(u.x-r.x) + abs(l.y-u.y) + abs(u.y-r.y);
		*spread = d < 3 ? 0 : d < 16 ? 1 : 2;
	}
	return g;
}
static int block_context(const ZsxLightVideo *z, int bx, int by, int key) {
	const uint8_t *n = z->count[0] + by*2*z->bw + bx*2;
	int at = by*z->mw + bx, busy = 0, still = 0;
	if (bx) busy += !!n[-1] + !!n[z->bw-1], still += !z->kind[at-1];
	if (by) busy += !!n[-z->bw] + !!n[1-z->bw], still += !z->kind[at-z->mw];
	return C_MB + (key ? 15 + busy : busy*3 + still);
}
static inline int busy_around(const ZsxLightVideo *z, int plane, int at, int bw, int x, int y) {
	const uint8_t *n = z->count[plane];
	int l = x ? n[at-1] : 0, u = y ? n[at-bw] : 0;
	if (!x) l = u;
	if (!y) u = l;
	return 2*(l + u) + z->before[plane][at];
}
static inline int first_context(int a) { return a < 2 ? 0 : a < 6 ? 1 : a < 13 ? 2 : a < 27 ? 3 : a < 55 ? 4 : 5; }
static inline int side_context(int a) { return a < 8 ? 0 : a < 30 ? 1 : 2; }

/* ---- the decoder ---- */

static int read_block(ZsxLightVideo *z, int kind, int busy, const int16_t *step, int16_t *coef, int *last) {
	int base = C_TOK + kind*TOK_KIND, c = base + first_context(busy), n = 0, k = 0;
	int after = base + TOK_FIRST + side_context(busy)*3 - 1, held = z->held;
	const uint8_t *in = z->in, *end = z->end;
	uint32_t x = z->state;
	uint64_t hold = z->hold;
	for (;;) {
		uint32_t low = x & (ONE-1);
		int s = z->symbol[c][low], m, q;
		Slice t = z->slice[c][s];
		x = t.freq*(x >> BITS) + low - t.start;
		if (x < 65536) {
			if (end - in < 2) { z->bad = 1; return 0; }
			x = x << 16 | in[0] | (uint32_t)in[1] << 8; in += 2;
		}
		z->seen[c][s]++; z->fresh[c]++;
		if (!s) break;
		m = tok_level[s];
		k += tok_run[s];
		if (tok_long[s] | (m == 4)) {
			/* rare : the general way */
			z->state = x; z->in = in; z->hold = hold; z->held = held;
			if (tok_long[s]) k += get(z, C_RUN + kind);
			if (m == 4) m += get_number(z, C_LEVEL + kind*2 + (k > 0), 3);
			if (z->bad) return 0;
			x = z->state; in = z->in; hold = z->hold; held = z->held;
		}
		if (k > 63) { z->bad = 1; return 0; }
		c = after + zone[k]*9 + (m > 3 ? 3 : m);
		q = m > 4095 ? 32767 : m*step[k];
		if (q > 32767) q = 32767;
		if (!held) {
			const uint8_t *b = z->bit_in;
			if (z->bit_end - b >= 4) hold = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3], held = 32, z->bit_in += 4;
			else if (b < z->bit_end) hold = *b, held = 8, z->bit_in++;
			else { z->bad = 1; return 0; }
		}
		m = -(int)(hold >> --held & 1);
		coef[scan[k]] = (int16_t)((q ^ m) - m);
		n++;
		if (++k == 64) break;
	}
	z->state = x; z->in = in; z->hold = hold; z->held = held;
	*last = k-1;
	return n;
}
static Vector read_vector(ZsxLightVideo *z, Vector g, int spread) {
	int x = get_number(z, C_MOVE + spread, 4), y = get_number(z, C_MOVE + 3 + spread, 4);
	g.x = (int16_t)(g.x + (x & 1 ? -(x+1)/2 : x/2)); g.y = (int16_t)(g.y + (y & 1 ? -(y+1)/2 : y/2));
	return g;
}
static void set_vectors(ZsxLightVideo *z, int bx, int by, Vector v) {
	Vector *m = z->mv + by*2*z->bw + bx*2;
	m[0] = m[1] = m[z->bw] = m[z->bw+1] = v;
}
static void move_block(ZsxLightVideo *z, int bx, int by, int split) {
	const Vector *m = z->mv + by*2*z->bw + bx*2;
	int i, p, s = z->stride[0];
	size_t at = (size_t)(by*s + bx)*16;
	if (!split) move_luma(z->ref[0] + at, s, m[0], z->rec[0] + at, s, 16);
	else for (i = 0; i < 4; i++) {
		size_t o = at + (i >> 1)*8*s + (i & 1)*8;
		move_luma(z->ref[0] + o, s, m[(i >> 1)*z->bw + (i & 1)], z->rec[0] + o, s, 8);
	}
	if (z->color) for (p = 1; p < 3; p++) {
		s = z->stride[p]; at = (size_t)(by*s + bx)*8;
		if (!split) move_chroma(z->ref[p] + at, s, m[0], z->rec[p] + at, s, 8);
		else for (i = 0; i < 4; i++) {
			size_t o = at + (i >> 1)*4*s + (i & 1)*4;
			move_chroma(z->ref[p] + o, s, m[(i >> 1)*z->bw + (i & 1)], z->rec[p] + o, s, 4);
		}
	}
}
static int mode_context(const ZsxLightVideo *z, int x, int y, int at) {
	return C_MODE + (x ? z->mode[at-1] : 4)*5 + (y ? z->mode[at-z->bw] : 4);
}

static void read_picture(ZsxLightVideo *z, int key) {
	int bx, by, i, p, bw = z->bw;
	int16_t coef[64];
	memset(coef, 0, sizeof(coef));
	for (by = 0; by < z->mh; by++) {
		for (bx = 0; bx < z->mw; bx++) {
			int at = by*z->mw + bx, b = by*2*bw + bx*2, s = z->stride[0], split, intra, coded, spread, chroma = 0;
			int what = get(z, block_context(z, bx, by, key));
			Vector zero = {0, 0};
			uint8_t *n = z->count[0] + b, *mode = z->mode + b;
			if (key && what < MB_INTRA) { z->bad = 1; return; }
			intra = what >= MB_INTRA; split = !intra && what >= MB_SPLIT;
			coded = what ? (what-1) & 15 : 0;
			n[0] = n[1] = n[bw] = n[bw+1] = 0;
			if (intra) set_vectors(z, bx, by, zero);
			else {
				mode[0] = mode[1] = mode[bw] = mode[bw+1] = 4;
				if (split) for (i = 0; i < 4; i++) {
					/* two statements : C leaves the order of arguments open, and
					 * spread must be set before it is passed on (gcc differs) */
					Vector g = guess_vector(z, bx, by, i, &spread);
					Vector v = read_vector(z, g, spread);
					if (!reachable(z, bx*16 + (i & 1)*8, by*16 + (i >> 1)*8, 8, v)) { z->bad = 1; return; }
					z->mv[b + (i >> 1)*bw + (i & 1)] = v;
				} else {
					Vector v = guess_vector(z, bx, by, 4, &spread);
					if (what) v = read_vector(z, v, spread);
					if (!reachable(z, bx*16, by*16, 16, v)) { z->bad = 1; return; }
					set_vectors(z, bx, by, v);
				}
				move_block(z, bx, by, split);
			}
			z->kind[at] = (uint8_t)(intra ? 2 : what ? 1 : 0);
			if (z->color) {
				z->count[1][at] = z->count[2][at] = 0;
				if (what) chroma = get(z, C_CHROMA + intra*3 + (bx ? !!(z->count[1][at-1] | z->count[2][at-1]) : 0) + (by ? !!(z->count[1][at-z->mw] | z->count[2][at-z->mw]) : 0));
			}
			if (intra || coded) for (i = 0; i < 4; i++) {
				int x = bx*2 + (i & 1), y = by*2 + (i >> 1), a = y*bw + x, last;
				uint8_t *o = z->rec[0] + (y*s + x)*8;
				if (intra) {
					int m = get(z, mode_context(z, x, y, a));
					z->mode[a] = (uint8_t)m;
					guess_block(o, s, m, x, y);
				}
				if (!(coded >> i & 1)) continue;
				z->count[0][a] = (uint8_t)read_block(z, intra, busy_around(z, 0, a, bw, x, y), z->step[0], coef, &last);
				if (z->bad) return;
				add_block(coef, last == 0, o, s);
			}
			if (z->color && (intra || chroma)) for (p = 1; p < 3; p++) {
				int last;
				uint8_t *o;
				s = z->stride[p]; o = z->rec[p] + (by*s + bx)*8;
				if (intra) guess_block(o, s, 0, bx, by);
				if (!(chroma >> (p-1) & 1)) continue;
				z->count[p][at] = (uint8_t)read_block(z, 2+intra, busy_around(z, p, at, z->mw, bx, by), z->step[1], coef, &last);
				if (z->bad) return;
				add_block(coef, last == 0, o, s);
			}
			if (z->bad) return;
		}
		refresh(z);
	}
}

/* ---- the coder ---- */

static float distance(const uint8_t *a, int as, const uint8_t *b, int bs, int n) {
	int x, y, sum = 0;
	for (y = 0; y < n; y++, a += as, b += bs) for (x = 0; x < n; x++) { int d = a[x] - b[x]; sum += d*d; }
	return (float)sum;
}
/* bits of a block of levels, as tokens. Also writes them when committed */
static void write_block(ZsxLightVideo *z, const int16_t *level, int kind, int busy) {
	int base = C_TOK + kind*TOK_KIND, c = base + first_context(busy), k, run = 0, last = 63;
	int after = base + TOK_FIRST + side_context(busy)*3 - 1;
	while (last >= 0 && !level[last]) last--;
	for (k = 0; k <= last; k++) {
		int v = level[k], m = v < 0 ? -v : v, l = m > 4 ? 4 : m, s, top;
		if (!v) { run++; continue; }
		top = l == 1 ? 8 : l == 2 ? 5 : 2;
		s = (l == 1 ? 1 : l == 2 ? 10 : l == 3 ? 16 : 19) + (run < top ? run : top);
		put(z, c, s);
		if (run >= top) put(z, C_RUN + kind, run - top);
		c = after + zone[k]*9 + (m > 3 ? 3 : m);
		if (m > 3) put_number(z, C_LEVEL + kind*2 + (k > 0), m-4, 3);
		put_bits(z, v < 0, 1);
		run = 0;
	}
	if (last < 63) put(z, c, 0);
}
static uint32_t block_price(ZsxLightVideo *z, const int16_t *level, int kind, int busy) {
	uint32_t was = z->spent, r;
	int commit = z->commit;
	z->commit = 0; z->spent = 0;
	write_block(z, level, kind, busy);
	r = z->spent; z->spent = was; z->commit = commit;
	return r;
}
/* chooses the levels of a block : what each costs against what it brings */
static int choose_levels(ZsxLightVideo *z, const uint8_t *s, int ss, const uint8_t *d, int ds, int kind, int busy, int16_t *level) {
	int16_t in[64];
	int out[64], x, y, k, any = 0, chroma = kind > 1;
	float exact[64], lambda = z->lambda/256, now;
	for (y = 0; y < 8; y++) for (x = 0; x < 8; x++) in[y*8+x] = s[y*ss+x] - d[y*ds+x];
	forward(in, out);
	for (k = 0; k < 64; k++) {
		float e = out[scan[k]]*z->back[chroma][k], m = fabsf(e);
		int v = (int)(m + ROUND);
		exact[k] = m;
		if (v > 4000) v = 4000;
		if (v) any = 1;
		level[k] = (int16_t)(e < 0 ? -v : v);
	}
	if (!any) return 0;
	now = lambda*block_price(z, level, kind, busy);
	for (k = 63; k >= 0; k--) if (level[k]) {
		int v = level[k], m = v < 0 ? -v : v, t;
		float w = z->worth[chroma][k], had = (exact[k]-m)*(exact[k]-m)*w;
		for (t = 0; t < 2; t++) {
			int less = t ? 0 : m-1;
			float cost, miss;
			if (t && m == 1) break;
			if (t && m > 2) break;
			miss = (exact[k]-less)*(exact[k]-less)*w - had;
			if (miss > 12*256*lambda) continue;
			level[k] = (int16_t)(v < 0 ? -less : less);
			cost = lambda*block_price(z, level, kind, busy);
			if (cost + miss < now) { now = cost; had += miss; v = level[k]; }
			else level[k] = (int16_t)v;
			if (!v) break;
		}
	}
	for (any = 0, k = 0; k < 64; k++) any += level[k] != 0;
	return any;
}
static void rebuild_block(ZsxLightVideo *z, const int16_t *level, int chroma, uint8_t *o, int s) {
	int16_t coef[64];
	int k, last = 0;
	memset(coef, 0, sizeof(coef));
	for (k = 0; k < 64; k++) if (level[k]) coef[scan[k]] = (int16_t)clamp(level[k]*z->step[chroma][k], -32767, 32767), last = k;
	add_block(coef, last == 0, o, s);
}
static void write_vector(ZsxLightVideo *z, Vector v, Vector g, int spread) {
	int x = v.x - g.x, y = v.y - g.y;
	put_number(z, C_MOVE + spread, x < 0 ? -2*x-1 : 2*x, 4);
	put_number(z, C_MOVE + 3 + spread, y < 0 ? -2*y-1 : 2*y, 4);
}

/* does a 16x16 block one way, returns its cost. The picture, the counts and the
 * vectors are left as the decoder will have them */
static float do_block(ZsxLightVideo *z, int bx, int by, int key, int type, const Vector *vec, int commit) {
	int at = by*z->mw + bx, bw = z->bw, b = by*2*bw + bx*2, i, p, s = z->stride[0], coded = 0, chroma = 0, spread[4];
	int intra = type == MB_INTRA, split = type == MB_SPLIT, context = block_context(z, bx, by, key), k, cc = 0;
	int16_t level[6][64];
	uint8_t modes[4], *n = z->count[0] + b, *mode = z->mode + b;
	uint32_t extra = 0;
	Vector zero = {0, 0}, g[4];
	float cost, off = 0;
	z->commit = 0; z->spent = 0;
	n[0] = n[1] = n[bw] = n[bw+1] = 0;
	if (intra) set_vectors(z, bx, by, zero);
	else {
		mode[0] = mode[1] = mode[bw] = mode[bw+1] = 4;
		if (split) for (i = 0; i < 4; i++) {
			g[i] = guess_vector(z, bx, by, i, &spread[i]);
			z->mv[b + (i >> 1)*bw + (i & 1)] = vec[i];
		} else {
			g[0] = guess_vector(z, bx, by, 4, &spread[0]);
			set_vectors(z, bx, by, type == MB_SKIP ? g[0] : vec[0]);
		}
		move_block(z, bx, by, split);
	}
	if (type != MB_SKIP) for (i = 0; i < 4; i++) {
		int x = bx*2 + (i & 1), y = by*2 + (i >> 1), a = y*bw + x, around = busy_around(z, 0, a, bw, x, y), some;
		uint8_t *o = z->rec[0] + (y*s + x)*8;
		const uint8_t *q = z->src[0] + (y*s + x)*8;
		float without, with;
		if (intra) {
			float best = 1e30f;
			int c = mode_context(z, x, y, a), m = 0;
			for (k = 0; k < 4; k++) {
				float d;
				if ((k == 1 && !y) || (k == 2 && !x) || (k == 3 && !(x && y))) continue;
				guess_block(o, s, k, x, y);
				d = 0;
				{
					/* sums of differences follow the bits better than squares here */
					int xx, yy, sum = 0;
					for (yy = 0; yy < 8; yy++) for (xx = 0; xx < 8; xx++) sum += abs(q[yy*s+xx] - o[yy*s+xx]);
					d = (float)sum + sqrtf(z->lambda)*z->price[c][k]/256;
				}
				if (d < best) best = d, m = k;
			}
			guess_block(o, s, m, x, y);
			modes[i] = z->mode[a] = (uint8_t)m;
			extra += z->price[c][m];
		}
		some = choose_levels(z, q, s, o, s, intra, around, level[i]);
		if (!some) continue;
		without = distance(q, s, o, s, 8);
		{
			uint8_t keep[64];
			for (k = 0; k < 8; k++) memcpy(keep + k*8, o + k*s, 8);
			rebuild_block(z, level[i], 0, o, s);
			with = distance(q, s, o, s, 8) + z->lambda/256*(block_price(z, level[i], intra, around) + 128);
			if (with < without) { coded |= 1 << i; z->count[0][a] = (uint8_t)some; }
			else for (k = 0; k < 8; k++) memcpy(o + k*s, keep + k*8, 8);
		}
	}
	if (z->color) {
		z->count[1][at] = z->count[2][at] = 0;
		cc = C_CHROMA + intra*3 + (bx ? !!(z->count[1][at-1] | z->count[2][at-1]) : 0) + (by ? !!(z->count[1][at-z->mw] | z->count[2][at-z->mw]) : 0);
		for (p = 1; p < 3; p++) {
			int cs = z->stride[p], around = busy_around(z, p, at, z->mw, bx, by), some;
			uint8_t *o = z->rec[p] + (by*cs + bx)*8;
			const uint8_t *q = z->src[p] + (by*cs + bx)*8;
			if (intra) guess_block(o, cs, 0, bx, by);
			if (type != MB_SKIP && (some = choose_levels(z, q, cs, o, cs, 2+intra, around, level[3+p]))) {
				chroma |= 1 << (p-1);
				z->count[p][at] = (uint8_t)some;
				rebuild_block(z, level[3+p], 1, o, cs);
			}
			off += distance(q, cs, o, cs, 8);
		}
	}
	z->kind[at] = (uint8_t)(intra ? 2 : type ? 1 : 0);
	/* now everything is known, in the order it is read */
	z->commit = commit; z->spent = 0;
	put(z, context, type ? type + coded : 0);
	if (split) for (i = 0; i < 4; i++) write_vector(z, vec[i], g[i], spread[i]);
	else if (type == MB_INTER) write_vector(z, vec[0], g[0], spread[0]);
	if (z->color && type) put(z, cc, chroma);
	for (i = 0; i < 4 && type; i++) {
		int x = bx*2 + (i & 1), y = by*2 + (i >> 1), a = y*bw + x;
		if (intra) put(z, mode_context(z, x, y, a), modes[i]);
		if (coded >> i & 1) write_block(z, level[i], intra, busy_around(z, 0, a, bw, x, y));
	}
	for (p = 1; p < 3 && chroma; p++) if (chroma >> (p-1) & 1)
		write_block(z, level[3+p], 2+intra, busy_around(z, p, at, z->mw, bx, by));
	(void)extra;
	cost = off + distance(z->src[0] + (by*s + bx)*16, s, z->rec[0] + (by*s + bx)*16, s, 16) + z->lambda/256*z->spent;
	z->commit = 0;
	return cost;
}

typedef struct { const uint8_t *s, *r; int ss, x, y, n, best; Vector g, v; int rate; } Search;
static int differ(const uint8_t *restrict a, int as, const uint8_t *restrict b, int bs, int n, int stop) {
	int x, y, sum = 0;
	for (y = 0; y < n; y++, a += as, b += bs) {
		int row = 0;
		if (n == 16) for (x = 0; x < 16; x++) row += abs(a[x] - b[x]);
		else for (x = 0; x < 8; x++) row += abs(a[x] - b[x]);
		sum += row;
		if (sum >= stop) return sum;
	}
	return sum;
}
static void try_vector(const ZsxLightVideo *z, Search *q, int x, int y) {
	Vector v = {(int16_t)x, (int16_t)y};
	int cost, dx = abs(x - q->g.x), dy = abs(y - q->g.y);
	if (abs(x) > 1000 || abs(y) > 1000 || !reachable(z, q->x, q->y, q->n, v)) return;
	cost = q->rate*(2*size_of(2*dx+1) + 2*size_of(2*dy+1) + 2) >> 4;
	if (cost >= q->best) return;
	if ((x | y) & 3) {
		uint8_t t[256];
		move_luma(q->r, q->ss, v, t, 16, q->n);
		cost += differ(q->s, q->ss, t, 16, q->n, q->best - cost);
	} else cost += differ(q->s, q->ss, q->r + (y >> 2)*q->ss + (x >> 2), q->ss, q->n, q->best - cost);
	if (cost < q->best) q->best = cost, q->v = v;
}
static const int8_t around[8][2] = {{1,0},{-1,0},{0,1},{0,-1},{1,1},{-1,1},{1,-1},{-1,-1}};
static Vector search(ZsxLightVideo *z, int bx, int by, int i, Vector hint, const Vector *was, int *cost) {
	int n = i == 4 ? 16 : 8, step, k, spread, s = z->stride[0], x = bx*16 + (i < 4 && i & 1)*8, y = by*16 + (i < 4 && i & 2 ? 8 : 0);
	Search q;
	q.s = z->src[0] + y*s + x; q.r = z->ref[0] + y*s + x; q.ss = s; q.x = x; q.y = y; q.n = n;
	q.best = 1 << 30; q.v.x = q.v.y = 0; q.rate = (int)(16*sqrtf(z->lambda));
	q.g = guess_vector(z, bx, by, i, &spread);
	try_vector(z, &q, q.g.x, q.g.y);
	try_vector(z, &q, 0, 0);
	try_vector(z, &q, hint.x, hint.y);
	if (i == 4) {
		int b = by*2*z->bw + bx*2;
		if (bx) try_vector(z, &q, z->mv[b-1].x, z->mv[b-1].y);
		if (by) try_vector(z, &q, z->mv[b-z->bw].x, z->mv[b-z->bw].y);
		if (by && bx+1 < z->mw) try_vector(z, &q, z->mv[b-z->bw+2].x, z->mv[b-z->bw+2].y);
		if (was) try_vector(z, &q, was[b].x, was[b].y);
	}
	for (step = i == 4 ? 64 : 8; step >= 1; step >>= 1) {
		int again = 1, turns = 0;
		while (again && turns++ < 16) {
			int vx = q.v.x, vy = q.v.y, old = q.best;
			if (step >= 4) vx &= ~3, vy &= ~3;
			for (k = 0; k < 8; k++) try_vector(z, &q, vx + around[k][0]*step, vy + around[k][1]*step);
			again = q.best < old && step >= 4;
		}
	}
	*cost = q.best;
	return q.v;
}

static void write_picture(ZsxLightVideo *z, int key, const Vector *was) {
	int bx, by, i;
	for (by = 0; by < z->mh; by++) {
		for (bx = 0; bx < z->mw; bx++) {
			int best = MB_INTRA, whole, parts = 0, spread;
			Vector v[4], one[4], none = {0, 0};
			float cost, c;
			if (!key) {
				Vector g = guess_vector(z, bx, by, 4, &spread);
				cost = 1e30f;
				if (reachable(z, bx*16, by*16, 16, g)) {
					cost = do_block(z, bx, by, 0, MB_SKIP, 0, 0);
					best = MB_SKIP;
				}
				/* less than a bit or two to gain : leave it */
				if (cost > 3*z->lambda) {
					one[0] = search(z, bx, by, 4, none, was, &whole);
					c = do_block(z, bx, by, 0, MB_INTER, one, 0);
					if (c < cost) cost = c, best = MB_INTER;
					if (cost > 24*z->lambda) {
						for (i = 0; i < 4; i++) {
							int e;
							v[i] = search(z, bx, by, i, one[0], 0, &e);
							z->mv[(by*2 + (i >> 1))*z->bw + bx*2 + (i & 1)] = v[i];
							parts += e;
						}
						if (parts < whole) {
							c = do_block(z, bx, by, 0, MB_SPLIT, v, 0);
							if (c < cost) cost = c, best = MB_SPLIT;
						}
						c = do_block(z, bx, by, 0, MB_INTRA, 0, 0);
						if (c < cost) cost = c, best = MB_INTRA;
					}
				}
			}
			do_block(z, bx, by, key, best, best == MB_SPLIT ? v : one, 1);
			if (z->bad) return;
		}
		refresh(z);
	}
}

static void finish_picture(ZsxLightVideo *z) {
	int p;
	smooth_picture(z);
	borders(z, z->rec);
	for (p = 0; p < 3; p++) {
		uint8_t *t = z->ref[p], *c = z->before[p];
		z->ref[p] = z->rec[p]; z->rec[p] = t;
		z->before[p] = z->count[p]; z->count[p] = c;
	}
	z->ready = 1;
}
static void start_over(ZsxLightVideo *z) {
	int p;
	reset_tables(z);
	for (p = 0; p < (z->color ? 3 : 1); p++) memset(z->before[p], 0, (size_t)(p ? z->mw*z->mh : 4*z->mw*z->mh));
}

/* is the picture so unlike the last one that starting over is cheaper */
static int scene_cut(const ZsxLightVideo *z) {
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

/* payload : how long the symbols are on 32 bits, the symbols, the flat bits */
int zsx_light_encode(ZsxLightVideo *z, const uint8_t *const planes[3], const int strides[3], int *key, const uint8_t **out, size_t *size) {
	int p, y;
	size_t i, at, n;
	uint32_t x = 65536;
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
	if (*key) start_over(z);
	z->listed = z->bits_at = 0; z->hold = 0; z->held = 0; z->bad = 0;
	write_picture(z, *key, z->mv);
	z->commit = 1;
	if (z->held) put_bits(z, 0, 8 - z->held);
	if (z->bad) return -1;
	/* the last symbol goes first, so that the first comes out first */
	at = z->out_room;
	for (i = z->listed; i-- > 0;) {
		Slice t = z->list[i];
		if (x >= (uint32_t)t.freq << (32 - BITS)) {
			if (at < 16) return -1;
			z->out[--at] = (uint8_t)(x >> 8); z->out[--at] = (uint8_t)x;
			x >>= 16;
		}
		x = ((x / t.freq) << BITS) + x % t.freq + t.start;
	}
	for (p = 3; p >= 0; p--) z->out[--at] = (uint8_t)(x >> 8*p);
	n = z->out_room - at;
	if (at < z->bits_at + 4) return -1;
	memmove(z->out + 4, z->out + at, n);
	for (p = 0; p < 4; p++) z->out[p] = (uint8_t)(n >> 8*p);
	memcpy(z->out + 4 + n, z->bits, z->bits_at);
	finish_picture(z);
	*out = z->out; *size = 4 + n + z->bits_at;
	return 0;
}

int zsx_light_decode(ZsxLightVideo *z, const uint8_t *data, size_t size, int key) {
	uint32_t n;
	if (!z || z->encoder || !data || size < 8 || (!key && !z->ready)) return -1;
	n = data[0] | (uint32_t)data[1] << 8 | (uint32_t)data[2] << 16 | (uint32_t)data[3] << 24;
	if (n < 4 || n > size - 4) return -1;
	if (key) start_over(z);
	z->in = data + 4; z->end = z->bit_in = data + 4 + n; z->bit_end = data + size;
	z->state = z->in[0] | (uint32_t)z->in[1] << 8 | (uint32_t)z->in[2] << 16 | (uint32_t)z->in[3] << 24;
	z->in += 4; z->hold = 0; z->held = 0; z->bad = z->state < 65536;
	if (!z->bad) read_picture(z, key);
	/* a healthy picture uses all it was given and ends on the first state */
	if (z->bad || z->in != z->end || z->bit_in != z->bit_end || z->state != 65536) { z->ready = 0; return -1; }
	finish_picture(z);
	return 0;
}

const uint8_t *zsx_light_plane(const ZsxLightVideo *z, int plane, int *stride) {
	*stride = z->stride[plane];
	return z->ref[plane];
}

void zsx_light_close(ZsxLightVideo *z) {
	int i, p;
	if (!z) return;
	for (p = 0; p < 3; p++) {
		for (i = 0; i < 3; i++) free(z->mem[i][p]);
		free(z->count[p]); free(z->before[p]);
	}
	free(z->mv); free(z->kind); free(z->mode); free(z->symbol); free(z->slice); free(z->seen);
	free(z->price); free(z->list); free(z->bits); free(z->out);
	free(z);
}

ZsxLightVideo *zsx_light_open(int width, int height, int color, int quality, int encoder) {
	ZsxLightVideo *z;
	int i, p, scale, ok = 1;
	size_t blocks;
	if (width < 2 || height < 2 || width > 4096 || height > 4096 || (width | height) & 1 || quality < 1 || quality > 100) return NULL;
	if (!(z = calloc(1, sizeof(*z)))) return NULL;
	z->w = width; z->h = height; z->color = !!color; z->encoder = !!encoder;
	z->pw = (width+15) & ~15; z->ph = (height+15) & ~15; z->mw = z->pw/16; z->mh = z->ph/16; z->bw = z->mw*2;
	blocks = (size_t)z->mw*z->mh;
	for (p = 0; p < (color ? 3 : 1); p++) {
		int w = p ? z->pw/2 : z->pw, h = p ? z->ph/2 : z->ph, pad = p ? PAD/2 : PAD;
		size_t bytes = (size_t)(w + 2*pad)*(h + 2*pad);
		z->stride[p] = w + 2*pad;
		for (i = encoder ? 0 : 1; i < 3; i++) if (!(z->mem[i][p] = calloc(1, bytes))) ok = 0;
		z->count[p] = calloc(p ? 1 : 4, blocks); z->before[p] = calloc(p ? 1 : 4, blocks);
		if (!z->count[p] || !z->before[p]) ok = 0;
		if (ok) {
			size_t o = (size_t)pad*z->stride[p] + pad;
			if (encoder) z->src[p] = z->mem[0][p] + o;
			z->ref[p] = z->mem[1][p] + o; z->rec[p] = z->mem[2][p] + o;
		}
	}
	z->mv = calloc(blocks*4, sizeof(Vector)); z->kind = calloc(1, blocks); z->mode = calloc(4, blocks);
	z->slice = calloc(CONTEXTS, sizeof(*z->slice)); z->seen = calloc(CONTEXTS, sizeof(*z->seen));
	if (!z->mv || !z->kind || !z->mode || !z->slice || !z->seen) ok = 0;
	if (encoder) {
		z->list_room = blocks*1536 + 64; z->bits_room = blocks*2048 + 64; z->out_room = blocks*4096 + 4096;
		z->price = calloc(CONTEXTS, sizeof(*z->price)); z->list = malloc(z->list_room*sizeof(Slice));
		z->bits = malloc(z->bits_room); z->out = malloc(z->out_room);
		if (!z->price || !z->list || !z->bits || !z->out) ok = 0;
	} else if (!(z->symbol = malloc(CONTEXTS*sizeof(*z->symbol)))) ok = 0;
	if (!ok) { zsx_light_close(z); return NULL; }

	scale = quality < 50 ? 6750/quality : 270 - 27*quality/10;
	for (p = 0; p < 2; p++) for (i = 0; i < 64; i++) {
		int u = scan[i] & 7, v = scan[i] >> 3;
		/* the step wanted in tenths, then what the inverse needs for it */
		int want = (p ? 170 + 30*(u+v) : 155 + 12*(u+v))*scale;
		int q = (int)(((int64_t)want*gain[sort[u]][sort[v]] + 512000)/1024000);
		float n = norm[u]*norm[v];
		q = clamp(q, 5, 32767);
		z->step[p][i] = (int16_t)q;
		z->back[p][i] = 64*64/(q*n);
		z->worth[p][i] = (float)q*q*n/(64.f*64.f*64.f*64.f);
	}
	{
		float q = 17.f*scale/100;
		if (q < 1) q = 1;
		z->lambda = LAMBDA*q*q;
	}
	z->edge = 1 + scale/EDGE;
	return z;
}
