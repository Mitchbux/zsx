// Build on windows: tcc zsx.c -o zsx
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

// .:: / auxilary memory routines /::.
// ...................................

typedef uint8_t byte;
typedef uint16_t ushort;

void *zsx_alloc(size_t item_size, size_t n_item) {
	if(item_size && n_item > (SIZE_MAX - sizeof(size_t) * 2) / item_size)
		return 0;
	size_t *x = (size_t *)calloc(1, sizeof(size_t) * 2 + n_item * item_size);
	if(!x) return 0;
	x[0] = item_size;
	x[1] = n_item;
	return x + 2;
}

#define zsx_new(type, n) zsx_alloc(sizeof(type), n)
#define zsx_del(m) do { if(m) free((size_t *)(m)-2); } while(0)
#define zsx_len(m) *((size_t *)m - 1)

// .:: / binary range coder /::.
// A flat bit costs one bit whatever it says. These do not : every bit is
// coded against a probability that follows how that same bit behaved before,
// so a bit that is nearly always zero ends up costing nearly nothing.
// The range is 32 bits, the low is 64 so a carry has room to show up, and one
// cached byte plus a run length carries it back through the pending 0xFFs.
// .................................

//under this the range no longer splits finely enough, so we push a byte out
#define zsx_top (1<<0x18)

typedef struct {
	uint64_t low;
	unsigned int range;
	byte cache;
	int64_t pending;
	byte *data;
	int start;
} zsx_coder_t;

typedef struct {
	unsigned int range;
	unsigned int code;
	byte *data;
	int start;
	int ends;
	int bad;
} zsx_decoder_t;

zsx_coder_t *zsx_coder(byte *out) {
	zsx_coder_t *c = zsx_new(zsx_coder_t, 1);
	c->low = 0;
	c->range = 0xFFFFFFFF;
	c->cache = 0;
	//the first shift only primes the cache, it must not emit a byte
	c->pending = 1;
	c->data = out;
	c->start = 0;
	return c;
}

//pushes the top byte of the low out. While that byte is 0xFF it can still be
//turned into 0x00 by a later carry, so we only count it and settle the whole
//run once a byte that can absorb the carry shows up
void zsx_carry(zsx_coder_t *c) {
	if((unsigned)(c->low>>0x20) || (unsigned)c->low < 0xFF000000u)
	{
		byte t = c->cache;
		do {
			c->data[c->start++] = t + (byte)(c->low>>0x20);
			t = 0xFF;
		} while(--c->pending);
		c->cache = (byte)((unsigned)c->low>>0x18);
	}
	c->pending++;
	c->low = (unsigned)((unsigned)c->low << 8);
}

//the low still holds five bytes worth of the final interval
void zsx_flush(zsx_coder_t *c) {
	for(int i=0;i<5;i++)
		zsx_carry(c);
}

//past the end of the stream we feed zeroes rather than read out of the buffer
unsigned int zsx_next(zsx_decoder_t *d) {
	if(d->start < d->ends) return (byte)d->data[d->start++];
	d->bad = 1;
	return 0;
}

zsx_decoder_t *zsx_decoder(byte *in, int ends) {
	zsx_decoder_t *d = zsx_new(zsx_decoder_t, 1);
	if(!d) return 0;
	d->range = 0xFFFFFFFF;
	d->code = 0;
	d->data = in;
	//the first byte the coder emits is the primed cache, it carries nothing
	d->start = 1;
	d->ends = ends;
	d->bad = ends < 5;
	for(int i=0;i<4;i++)
		d->code = (d->code<<8) | zsx_next(d);
	return d;
}


static void zsx_put32(byte *p, uint32_t v) {
	p[0]=(byte)v; p[1]=(byte)(v>>8); p[2]=(byte)(v>>16); p[3]=(byte)(v>>24);
}
static uint32_t zsx_get32(const byte *p) {
	return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16)
		| ((uint32_t)p[3]<<24);
}


//buffer size : 32Mb
#define zsx_buffer 0x2000000
//chunk size : 12Mb
#define zsx_chunk 0xC00000
#define zsx_byte 0x100
//The header stores the original length, the coded length, the mark and a spare
//zero. Header integers are 32-bit little endian.
#define header_sizes 16
//marks an encoded buffer, so stacked passes are undone exactly as often as
//they were applied and plain data is never mistaken for a pass
#define zsx_mark 0x3258535A
//the same for a buffer that went through zsx_sorted
#define zsx_mark_sorted 0x3358535A


// .::/ zsx_mix /::.
// The model behind zsx_precomp. Several contexts each give their own opinion on
// the next bit, a match model adds what followed the last time the same bytes
// were seen, and a small network learns online which of them to trust.
// The coder and the decoder run this very same code on the very same history,
// and it only uses integers, so both always agree on every probability.
// .................................

//contexts : the last 1, 2, 3, 4 and 6 bytes, and the word being spelled
#define zsx_mix_ctx 6
//two inputs for each context, two for the match model and a constant
#define zsx_mix_in (zsx_mix_ctx*2+3)
//each context owns 1<<bits counters, in rows of 16 : one check and 15 nodes
#ifndef zsx_mix_bits
#define zsx_mix_bits 22
#endif
//how many times a counter is seen before its speed stops slowing down
#ifndef zsx_mix_limit
#define zsx_mix_limit 24
#endif
#ifndef zsx_mix_rate
#define zsx_mix_rate 6
#endif
//bytes that have to agree before a match is followed
#ifndef zsx_match_min
#define zsx_match_min 5
#endif
#define zsx_match_bits 20
#define zsx_match_max 0x3F

//tcc does not unroll loops, and this one runs for every bit of the data
#define zsx_mix_all(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) \
	X(8) X(9) X(10) X(11) X(12) X(13) X(14)

typedef struct {
	byte *buf;		//everything known so far, the match model reads it back
	int pos;
	int node;		//the bits of the current byte, behind a leading one
	int bits, low;	//how many they are, and where that lands in a row
	uint32_t last4, last8, word;
	uint32_t *slot[zsx_mix_ctx];
	uint32_t *row[zsx_mix_ctx];
	uint32_t hash[zsx_mix_ctx];
	int in[zsx_mix_in];
	int *weight, *weight2, *w, *w2;
	int p, p2;		//what each set of weights said
	int *seen;		//where each hash of the last bytes was met
	int match, match_len, guess;
	uint32_t *trust, *t;
	uint32_t *sse, *e;
	int speed[1024];
	ushort squash[4096];
	int stretch[4096];
} zsx_mix_t;

//65536/(1+exp(-x/256)) every 128 steps, kept as integers on purpose
static const int zsx_curve[33] = {
	22, 36, 60, 98, 162, 267, 439, 720, 1179, 1921, 3108,
	4971, 7812, 11955, 17625, 24743, 32768, 40793, 47911, 53581, 57724, 60565,
	62428, 63615, 64357, 64816, 65097, 65269, 65374, 65438, 65476, 65500, 65514
};

//fills the tables that go from a probability to the scale the network adds on,
//and back, and how fast a counter moves after so many visits
static void zsx_curves(ushort *squash, int *stretch, int *speed) {
	for(int i=0;i<4096;i++) {
		int f = i&127;
		squash[i] = (zsx_curve[i>>7]*(128-f) + zsx_curve[(i>>7)+1]*f)>>7;
	}
	for(int p=0,x=0;p<4096;p++) {
		while(x<4095 && squash[x] < p*16+8) x++;
		stretch[p] = x-2048;
	}
	for(int i=0;i<1024;i++) speed[i] = 16384/(i+i+3);
}

//a counter is a probability on 22 bits over a count on 10
static void zsx_mix_learn(zsx_mix_t *m, uint32_t *c, int bit, int limit) {
	int n = *c & 1023;
	int gap = (bit<<22) - (int)(*c>>10);
	if(n < limit) *c += 1;
	*c += (uint32_t)((gap>>3) * m->speed[n]) & 0xFFFFFC00u;
}

//finds the row of a context, or takes over the least used of two
static uint32_t *zsx_mix_row(uint32_t *slot, uint32_t h) {
	h *= 0x9E3779B1u; h ^= h>>15;
	uint32_t at = (h & ((1u<<(zsx_mix_bits-4))-1)) << 4;
	uint32_t check = (h * 0x85EBCA6Bu) | 1;
	uint32_t *a = slot+at, *b = slot+(at^16);
	if(a[0] == check) return a;
	if(b[0] == check) return b;
	if((b[1]&1023) < (a[1]&1023)) a = b;
	a[0] = check;
	for(int i=1;i<16;i++) a[i] = 1u<<31;
	return a;
}

static void zsx_mix_del(zsx_mix_t *m) {
	if(!m) return;
	for(int i=0;i<zsx_mix_ctx;i++) zsx_del(m->slot[i]);
	zsx_del(m->weight); zsx_del(m->weight2);
	zsx_del(m->seen); zsx_del(m->trust); zsx_del(m->sse);
	zsx_del(m);
}

//a new byte is complete : move every context onto it
static void zsx_mix_byte(zsx_mix_t *m) {
	uint32_t a = m->last4, b = m->last8;
	m->hash[0] = (a&0xFF) * 0x2F0B4C47u + 1;
	m->hash[1] = (a&0xFFFF) * 0x3D4D51CBu + 2;
	m->hash[2] = (a&0xFFFFFF) * 0x1B873593u + 3;
	m->hash[3] = a * 0x2545F491u + 4;
	m->hash[4] = (a * 0x2C1B3C6Du) ^ ((b&0xFFFF) * 0x297A2D39u) + 5;
	m->hash[5] = m->word * 0x36D2C5A7u + (a&0xFF) * 0x1F351F35u + 6;
	for(int i=0;i<zsx_mix_ctx;i++) m->hash[i] ^= m->hash[i]>>16;

	//keep following the match if it was right, else look for another
	if(m->match_len && m->buf[m->match] == m->buf[m->pos-1]) {
		m->match++;
		if(m->match_len < zsx_match_max) m->match_len++;
	} else m->match_len = 0;
	if(m->pos >= zsx_match_min) {
		uint32_t h = 0;
		for(int i=1;i<=zsx_match_min;i++) h = (h + m->buf[m->pos-i] + 1) * 0x2F0B4C47u;
		h >>= 32-zsx_match_bits;
		if(!m->match_len && m->seen[h]) {
			m->match = m->seen[h];
			while(m->match_len < zsx_match_max && m->match_len < m->match
				&& m->buf[m->match-1-m->match_len] == m->buf[m->pos-1-m->match_len])
				m->match_len++;
			if(m->match_len < zsx_match_min) m->match_len = 0;
		}
		m->seen[h] = m->pos;
	}
}

//gathers every opinion on the next bit, returns the chance of a one on 16 bits
static int zsx_mix_p(zsx_mix_t *m) {
	int node = m->node, k = 0;
	if(node == 1)
		for(int i=0;i<zsx_mix_ctx;i++) m->row[i] = zsx_mix_row(m->slot[i], m->hash[i]);
	else if(node >= 16 && node < 32)
		for(int i=0;i<zsx_mix_ctx;i++)
			m->row[i] = zsx_mix_row(m->slot[i], m->hash[i] + node*0x3C6EF372u);
	//the node inside the row, both halves of a byte are numbered from 1 to 15
	int low = m->low = node<16 ? node : node<32 ? 1 : node<64 ? 2+(node&1) : node<128 ? 4+(node&3) : 8+(node&7);
	int *in = m->in, *st = m->stretch;
	for(int i=0;i<zsx_mix_ctx;i++) {
		uint32_t c = m->row[i][low];
		//a context never met has nothing to say
		if(c&1023) {
			int p = c>>20;
			in[k] = st[p];
			in[k+1] = (p-2048)>>1;
		} else in[k] = 0, in[k+1] = 0;
		k += 2;
	}

	//the match only speaks while the bits already sent agree with it
	int set = 0;
	m->t = 0;
	if(m->match_len) {
		int c = m->buf[m->match] | 0x100, bits = m->bits;
		if((c>>(8-bits)) == node) {
			m->guess = (c>>(7-bits))&1;
			m->t = m->trust + m->match_len;
			int p = *m->t>>20;
			int sp = st[p], li = (p-2048)>>1;
			m->in[k++] = m->guess ? sp : -sp;
			m->in[k++] = m->guess ? li : -li;
			set = m->match_len < 12 ? 1 : m->match_len < 24 ? 2 : m->match_len < zsx_match_max ? 3 : 4;
		}
	}
	if(!m->t) m->in[k++] = 0, m->in[k++] = 0;
	m->in[k] = 256;

	//one set of weights follows the byte being spelled, the other the match
	//and how many of the long contexts were met before
	int known = 0;
	for(int i=2;i<5;i++) known += m->in[i*2] != 0 || m->in[i*2+1] != 0;
	m->w = m->weight + node*zsx_mix_in;
	m->w2 = m->weight2 + (set*4+known)*zsx_mix_in;
	int64_t d = 0, d2 = 0;
	int *w = m->w, *w2 = m->w2;
	#define zsx_mix_dot(i) d += (int64_t)in[i]*w[i]; d2 += (int64_t)in[i]*w2[i];
	zsx_mix_all(zsx_mix_dot)
	d >>= 16; d2 >>= 16;
	if(d>2047) d=2047; if(d<-2047) d=-2047;
	if(d2>2047) d2=2047; if(d2<-2047) d2=-2047;
	m->p = m->squash[d+2048];
	m->p2 = m->squash[d2+2048];
	int x = (int)((d+d2)>>1) + 2048;
	int p = m->squash[x];

	//last, correct the verdict by how such verdicts turned out after this byte
	uint32_t *e = m->sse + (((m->last4&0xFF)<<8) + node)*33 + (x>>7);
	int f = x&127;
	int q = (int)(((e[0]>>16)*(128-f) + (e[1]>>16)*f)>>7);
	m->e = e + (f>=64);
	p = (p+q)>>1;
	return p<16 ? 16 : p>65520 ? 65520 : p;
}

//tells every part of the model what the bit really was
static void zsx_mix_update(zsx_mix_t *m, int bit) {
	int node = m->node;
	int low = m->low;
	int err = (((bit<<16) - m->p) * zsx_mix_rate)>>4;
	int err2 = (((bit<<16) - m->p2) * zsx_mix_rate)>>4;
	int *in = m->in, *w = m->w, *w2 = m->w2;
	#define zsx_mix_train(i) w[i] += (in[i]*err + 0x8000)>>16; w2[i] += (in[i]*err2 + 0x8000)>>16;
	zsx_mix_all(zsx_mix_train)
	int goal = bit<<22, *speed = m->speed;
	for(int i=0;i<zsx_mix_ctx;i++) {
		uint32_t *c = m->row[i]+low, v = *c;
		int n = v&1023;
		*c = v + (n<zsx_mix_limit) + ((uint32_t)(((goal-(int)(v>>10))>>3) * speed[n]) & 0xFFFFFC00u);
	}
	if(m->t) zsx_mix_learn(m, m->t, bit == m->guess, 1023);
	zsx_mix_learn(m, m->e, bit, 127);

	m->bits++;
	m->node = node = (node<<1) + bit;
	if(node < 0x100) return;
	node &= 0xFF;
	m->buf[m->pos++] = (byte)node;
	m->last8 = (m->last8<<8) | (m->last4>>24);
	m->last4 = (m->last4<<8) | node;
	int c = node>='A' && node<='Z' ? node+32 : node;
	if((c>='a' && c<='z') || c>=0x80) m->word = (m->word + c + 1) * 0x2F0B4C47u;
	else m->word = 0;
	m->node = 1;
	m->bits = 0;
	zsx_mix_byte(m);
}

//buf is the plain data : complete for the coder, being filled for the decoder
static zsx_mix_t *zsx_mix(byte *buf) {
	zsx_mix_t *m = zsx_new(zsx_mix_t, 1);
	if(!m) return 0;
	int ok = 1;
	for(int i=0;i<zsx_mix_ctx;i++)
		if(!(m->slot[i] = zsx_new(uint32_t, 1<<zsx_mix_bits))) ok = 0;
	m->weight = zsx_new(int, 0x100*zsx_mix_in);
	m->weight2 = zsx_new(int, 20*zsx_mix_in);
	m->seen = zsx_new(int, 1<<zsx_match_bits);
	m->trust = zsx_new(uint32_t, zsx_match_max+1);
	m->sse = zsx_new(uint32_t, 0x10000*33);
	if(!ok || !m->weight || !m->weight2 || !m->seen || !m->trust || !m->sse) {
		zsx_mix_del(m);
		return 0;
	}
	zsx_curves(m->squash, m->stretch, m->speed);
	for(int i=0;i<0x100*zsx_mix_in;i++) m->weight[i] = 0x2800;
	for(int i=0;i<20*zsx_mix_in;i++) m->weight2[i] = 0x2800;
	for(int i=0;i<=zsx_match_max;i++) m->trust[i] = 3u<<30;
	for(int i=0;i<0x10000;i++)
		for(int j=0;j<33;j++) m->sse[i*33+j] = ((uint32_t)zsx_curve[j]<<16) | 24;
	m->buf = buf;
	m->node = 1;
	zsx_mix_byte(m);
	return m;
}

//cuts the range where the model says, the bit picks a side
static void zsx_code_mix(zsx_coder_t *c, zsx_mix_t *m, int bit) {
	unsigned int bound = (c->range>>16) * zsx_mix_p(m);
	if(bit) c->range = bound;
	else c->low += bound, c->range -= bound;
	zsx_mix_update(m, bit);
	while(c->range < zsx_top)
		c->range <<= 8, zsx_carry(c);
}

static int zsx_decode_mix(zsx_decoder_t *d, zsx_mix_t *m) {
	unsigned int bound = (d->range>>16) * zsx_mix_p(m);
	int bit = d->code < bound;
	if(bit) d->range = bound;
	else d->code -= bound, d->range -= bound;
	zsx_mix_update(m, bit);
	while(d->range < zsx_top)
		d->range <<= 8, d->code = (d->code<<8) | zsx_next(d);
	return bit;
}

// .::/ zsx_precomp /::.
// Compress a byte buffer using the mixed contexts of zsx_mix.
// .......................
// byte * data 			: the data to compress
// zsx_coder_t * rc 	: the bit coder
// .......................
// returns the number of literals encoded, -1 if out of memory
int zsx_precomp(byte *data, zsx_coder_t *rc) {
	int len = zsx_len(data);
	zsx_mix_t *m = zsx_mix(data);
	if(!m) return -1;

	for(int s=0;s<len;s++)
	{
		//read first : the model writes the byte back once it is complete
		int code = data[s];
		for(int z=7;z>=0;z--)
			zsx_code_mix(rc, m, (code>>z)&1);
	}

	zsx_mix_del(m);
	return len;
}

// .::/ zsx_sais /::.
// Suffix sorting by induced copying, in linear time whatever the data is.
// Written after sais-lite :
//   Copyright (c) 2008-2010 Yuta Mori All Rights Reserved.
//   Permission is hereby granted, free of charge, to any person obtaining a copy
//   of this software and associated documentation files (the "Software"), to deal
//   in the Software without restriction, including without limitation the rights
//   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
//   copies of the Software, and to permit persons to whom the Software is
//   furnished to do so, subject to the following conditions:
//   The above copyright notice and this permission notice shall be included in
//   all copies or substantial portions of the Software.
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
//   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
//   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
//   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
//   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
//   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
//   THE SOFTWARE.
// The same code comes twice, over ints for the recursion then over bytes : tcc
// does not inline, and one shared version would pay for a test on every access.
// .................................

//the scans jump all over the data but know where they go next, so ask for it
//early. It is only a hint : a position that is not one yet does no harm
#ifndef zsx_ahead
#define zsx_ahead 32
#endif
#if defined(__x86_64__) || defined(__i386__)
#define zsx_fetch(p) __asm__ __volatile__("prefetcht0 (%0)" : : "r"(p))
#else
#define zsx_fetch(p) ((void)0)
#endif

//where each bucket starts, or ends
static void zsx_bucket(const int *C, int *B, int k, int end) {
	int sum = 0;
	for(int i=0;i<k;i++) {
		sum += C[i];
		B[i] = end ? sum : sum-C[i];
	}
}

static void zsx_sort_lms_int(const int *T, int *SA, int *C, int *B, int n, int k) {
	int *b, i, j, c0, c1;
	zsx_bucket(C, B, k, 0);
	j = n-1; b = SA + B[c1 = T[j]]; j--;
	*b++ = T[j] < c1 ? ~j : j;
	for(i=0;i<n;i++) {
		if(i < n-zsx_ahead) zsx_fetch(T+SA[i+zsx_ahead]);
		if((j = SA[i]) > 0) {
			if((c0 = T[j]) != c1) { B[c1] = b-SA; b = SA + B[c1 = c0]; }
			j--;
			*b++ = T[j] < c1 ? ~j : j;
			SA[i] = 0;
		} else if(j < 0) SA[i] = ~j;
	}
	zsx_bucket(C, B, k, 1);
	for(i=n-1,b=SA+B[c1=0];i>=0;i--) {
		if(i >= zsx_ahead) zsx_fetch(T+SA[i-zsx_ahead]);
		if((j = SA[i]) > 0) {
			if((c0 = T[j]) != c1) { B[c1] = b-SA; b = SA + B[c1 = c0]; }
			j--;
			*--b = T[j] > c1 ? ~(j+1) : j;
			SA[i] = 0;
		}
	}
}

static int zsx_name_lms_int(const int *T, int *SA, int n, int m) {
	int i, j, p, q, plen, qlen, name, diff, c0, c1;
	for(i=0;(p = SA[i]) < 0;i++) SA[i] = ~p;
	if(i < m)
		for(j=i,i++;;i++)
			if((p = SA[i]) < 0) {
				SA[j++] = ~p; SA[i] = 0;
				if(j == m) break;
			}
	i = j = n-1; c0 = T[n-1];
	do c1 = c0; while(--i >= 0 && (c0 = T[i]) >= c1);
	while(i >= 0) {
		do c1 = c0; while(--i >= 0 && (c0 = T[i]) <= c1);
		if(i >= 0) {
			SA[m+((i+1)>>1)] = j-i; j = i+1;
			do c1 = c0; while(--i >= 0 && (c0 = T[i]) >= c1);
		}
	}
	for(i=0,name=0,q=n,qlen=0;i<m;i++) {
		p = SA[i]; plen = SA[m+(p>>1)]; diff = 1;
		if(plen == qlen && q+plen < n) {
			for(j=0;j<plen && T[p+j]==T[q+j];j++);
			if(j == plen) diff = 0;
		}
		if(diff) name++, q = p, qlen = plen;
		SA[m+(p>>1)] = name;
	}
	return name;
}

//sorts the suffixes, SA has room for n+fs. With bwt on it leaves the transform
//in SA instead and returns the primary index. Negative if out of memory
static int zsx_sais_int(const int *T, int *SA, int fs, int n, int k, int bwt) {
	int *C = zsx_new(int, k), *B = zsx_new(int, k), *RA, *b, skip;
	int i, j, m, p, q, c0, c1, name, primary = 0;
	if(!C || !B) { zsx_del(C); zsx_del(B); return -2; }
	for(i=0;i<n;i++) C[T[i]]++;
	zsx_bucket(C, B, k, 1);
	memset(SA, 0, (size_t)n*sizeof(int));
	b = &skip; i = n-1; j = n; m = 0; c0 = T[n-1];
	do c1 = c0; while(--i >= 0 && (c0 = T[i]) >= c1);
	while(i >= 0) {
		do c1 = c0; while(--i >= 0 && (c0 = T[i]) <= c1);
		if(i >= 0) {
			*b = j; b = SA + --B[c1]; j = i; m++;
			do c1 = c0; while(--i >= 0 && (c0 = T[i]) >= c1);
		}
	}
	name = 0;
	if(m > 1) {
		zsx_sort_lms_int(T, SA, C, B, n, k);
		name = zsx_name_lms_int(T, SA, n, m);
	} else if(m == 1) *b = j+1, name = 1;

	//names that are not all different are sorted by the same means
	if(name < m) {
		int room = n+fs-m*2;
		RA = SA+m+room;
		for(i=m+(n>>1)-1,j=m-1;i>=m;i--)
			if(SA[i]) RA[j--] = SA[i]-1;
		if(zsx_sais_int(RA, SA, room, m, name, 0) < 0) { zsx_del(C); zsx_del(B); return -2; }
		i = n-1; j = m-1; c0 = T[n-1];
		do c1 = c0; while(--i >= 0 && (c0 = T[i]) >= c1);
		while(i >= 0) {
			do c1 = c0; while(--i >= 0 && (c0 = T[i]) <= c1);
			if(i >= 0) {
				RA[j--] = i+1;
				do c1 = c0; while(--i >= 0 && (c0 = T[i]) >= c1);
			}
		}
		for(i=0;i<m;i++) SA[i] = RA[SA[i]];
	}

	//put the sorted ones at the end of their buckets and induce all the others
	if(m > 1) {
		zsx_bucket(C, B, k, 1);
		i = m-1; j = n; p = SA[m-1]; c1 = T[p];
		do {
			q = B[c0 = c1];
			while(q < j) SA[--j] = 0;
			do {
				SA[--j] = p;
				if(--i < 0) break;
				p = SA[i];
			} while((c1 = T[p]) == c0);
		} while(i >= 0);
		while(j > 0) SA[--j] = 0;
	}
	zsx_bucket(C, B, k, 0);
	j = n-1; b = SA + B[c1 = T[j]];
	*b++ = j>0 && T[j-1] < c1 ? ~j : j;
	if(bwt) {
		for(i=0;i<n;i++) {
			if(i < n-zsx_ahead) zsx_fetch(T+SA[i+zsx_ahead]);
			if((j = SA[i]) > 0) {
				j--;
				SA[i] = ~(c0 = T[j]);
				if(c0 != c1) { B[c1] = b-SA; b = SA + B[c1 = c0]; }
				*b++ = j>0 && T[j-1] < c1 ? ~j : j;
			} else if(j) SA[i] = ~j;
		}
		zsx_bucket(C, B, k, 1);
		for(i=n-1,b=SA+B[c1=0];i>=0;i--) {
			if(i >= zsx_ahead) zsx_fetch(T+SA[i-zsx_ahead]);
			if((j = SA[i]) > 0) {
				j--;
				SA[i] = c0 = T[j];
				if(c0 != c1) { B[c1] = b-SA; b = SA + B[c1 = c0]; }
				if(j>0 && (c0 = T[j-1]) > c1) *--b = ~c0;
				else *--b = j;
			} else if(j) SA[i] = ~j;
			else primary = i;
		}
	} else {
		for(i=0;i<n;i++) {
			if(i < n-zsx_ahead) zsx_fetch(T+SA[i+zsx_ahead]);
			j = SA[i]; SA[i] = ~j;
			if(j > 0) {
				j--;
				if((c0 = T[j]) != c1) { B[c1] = b-SA; b = SA + B[c1 = c0]; }
				*b++ = j>0 && T[j-1] < c1 ? ~j : j;
			}
		}
		zsx_bucket(C, B, k, 1);
		for(i=n-1,b=SA+B[c1=0];i>=0;i--) {
			if(i >= zsx_ahead) zsx_fetch(T+SA[i-zsx_ahead]);
			if((j = SA[i]) > 0) {
				j--;
				if((c0 = T[j]) != c1) { B[c1] = b-SA; b = SA + B[c1 = c0]; }
				*--b = j==0 || T[j-1] > c1 ? ~j : j;
			} else SA[i] = ~j;
		}
	}
	zsx_del(C); zsx_del(B);
	return primary;
}

static void zsx_sort_lms_byte(const byte *T, int *SA, int *C, int *B, int n, int k) {
	int *b, i, j, c0, c1;
	zsx_bucket(C, B, k, 0);
	j = n-1; b = SA + B[c1 = T[j]]; j--;
	*b++ = T[j] < c1 ? ~j : j;
	for(i=0;i<n;i++) {
		if(i < n-zsx_ahead) zsx_fetch(T+SA[i+zsx_ahead]);
		if((j = SA[i]) > 0) {
			if((c0 = T[j]) != c1) { B[c1] = b-SA; b = SA + B[c1 = c0]; }
			j--;
			*b++ = T[j] < c1 ? ~j : j;
			SA[i] = 0;
		} else if(j < 0) SA[i] = ~j;
	}
	zsx_bucket(C, B, k, 1);
	for(i=n-1,b=SA+B[c1=0];i>=0;i--) {
		if(i >= zsx_ahead) zsx_fetch(T+SA[i-zsx_ahead]);
		if((j = SA[i]) > 0) {
			if((c0 = T[j]) != c1) { B[c1] = b-SA; b = SA + B[c1 = c0]; }
			j--;
			*--b = T[j] > c1 ? ~(j+1) : j;
			SA[i] = 0;
		}
	}
}

static int zsx_name_lms_byte(const byte *T, int *SA, int n, int m) {
	int i, j, p, q, plen, qlen, name, diff, c0, c1;
	for(i=0;(p = SA[i]) < 0;i++) SA[i] = ~p;
	if(i < m)
		for(j=i,i++;;i++)
			if((p = SA[i]) < 0) {
				SA[j++] = ~p; SA[i] = 0;
				if(j == m) break;
			}
	i = j = n-1; c0 = T[n-1];
	do c1 = c0; while(--i >= 0 && (c0 = T[i]) >= c1);
	while(i >= 0) {
		do c1 = c0; while(--i >= 0 && (c0 = T[i]) <= c1);
		if(i >= 0) {
			SA[m+((i+1)>>1)] = j-i; j = i+1;
			do c1 = c0; while(--i >= 0 && (c0 = T[i]) >= c1);
		}
	}
	for(i=0,name=0,q=n,qlen=0;i<m;i++) {
		p = SA[i]; plen = SA[m+(p>>1)]; diff = 1;
		if(plen == qlen && q+plen < n) {
			for(j=0;j<plen && T[p+j]==T[q+j];j++);
			if(j == plen) diff = 0;
		}
		if(diff) name++, q = p, qlen = plen;
		SA[m+(p>>1)] = name;
	}
	return name;
}

//sorts the suffixes, SA has room for n+fs. With bwt on it leaves the transform
//in SA instead and returns the primary index. Negative if out of memory
static int zsx_sais_byte(const byte *T, int *SA, int fs, int n, int k, int bwt) {
	int *C = zsx_new(int, k), *B = zsx_new(int, k), *RA, *b, skip;
	int i, j, m, p, q, c0, c1, name, primary = 0;
	if(!C || !B) { zsx_del(C); zsx_del(B); return -2; }
	for(i=0;i<n;i++) C[T[i]]++;
	zsx_bucket(C, B, k, 1);
	memset(SA, 0, (size_t)n*sizeof(int));
	b = &skip; i = n-1; j = n; m = 0; c0 = T[n-1];
	do c1 = c0; while(--i >= 0 && (c0 = T[i]) >= c1);
	while(i >= 0) {
		do c1 = c0; while(--i >= 0 && (c0 = T[i]) <= c1);
		if(i >= 0) {
			*b = j; b = SA + --B[c1]; j = i; m++;
			do c1 = c0; while(--i >= 0 && (c0 = T[i]) >= c1);
		}
	}
	name = 0;
	if(m > 1) {
		zsx_sort_lms_byte(T, SA, C, B, n, k);
		name = zsx_name_lms_byte(T, SA, n, m);
	} else if(m == 1) *b = j+1, name = 1;

	//names that are not all different are sorted by the same means
	if(name < m) {
		int room = n+fs-m*2;
		RA = SA+m+room;
		for(i=m+(n>>1)-1,j=m-1;i>=m;i--)
			if(SA[i]) RA[j--] = SA[i]-1;
		if(zsx_sais_int(RA, SA, room, m, name, 0) < 0) { zsx_del(C); zsx_del(B); return -2; }
		i = n-1; j = m-1; c0 = T[n-1];
		do c1 = c0; while(--i >= 0 && (c0 = T[i]) >= c1);
		while(i >= 0) {
			do c1 = c0; while(--i >= 0 && (c0 = T[i]) <= c1);
			if(i >= 0) {
				RA[j--] = i+1;
				do c1 = c0; while(--i >= 0 && (c0 = T[i]) >= c1);
			}
		}
		for(i=0;i<m;i++) SA[i] = RA[SA[i]];
	}

	//put the sorted ones at the end of their buckets and induce all the others
	if(m > 1) {
		zsx_bucket(C, B, k, 1);
		i = m-1; j = n; p = SA[m-1]; c1 = T[p];
		do {
			q = B[c0 = c1];
			while(q < j) SA[--j] = 0;
			do {
				SA[--j] = p;
				if(--i < 0) break;
				p = SA[i];
			} while((c1 = T[p]) == c0);
		} while(i >= 0);
		while(j > 0) SA[--j] = 0;
	}
	zsx_bucket(C, B, k, 0);
	j = n-1; b = SA + B[c1 = T[j]];
	*b++ = j>0 && T[j-1] < c1 ? ~j : j;
	if(bwt) {
		for(i=0;i<n;i++) {
			if(i < n-zsx_ahead) zsx_fetch(T+SA[i+zsx_ahead]);
			if((j = SA[i]) > 0) {
				j--;
				SA[i] = ~(c0 = T[j]);
				if(c0 != c1) { B[c1] = b-SA; b = SA + B[c1 = c0]; }
				*b++ = j>0 && T[j-1] < c1 ? ~j : j;
			} else if(j) SA[i] = ~j;
		}
		zsx_bucket(C, B, k, 1);
		for(i=n-1,b=SA+B[c1=0];i>=0;i--) {
			if(i >= zsx_ahead) zsx_fetch(T+SA[i-zsx_ahead]);
			if((j = SA[i]) > 0) {
				j--;
				SA[i] = c0 = T[j];
				if(c0 != c1) { B[c1] = b-SA; b = SA + B[c1 = c0]; }
				if(j>0 && (c0 = T[j-1]) > c1) *--b = ~c0;
				else *--b = j;
			} else if(j) SA[i] = ~j;
			else primary = i;
		}
	} else {
		for(i=0;i<n;i++) {
			if(i < n-zsx_ahead) zsx_fetch(T+SA[i+zsx_ahead]);
			j = SA[i]; SA[i] = ~j;
			if(j > 0) {
				j--;
				if((c0 = T[j]) != c1) { B[c1] = b-SA; b = SA + B[c1 = c0]; }
				*b++ = j>0 && T[j-1] < c1 ? ~j : j;
			}
		}
		zsx_bucket(C, B, k, 1);
		for(i=n-1,b=SA+B[c1=0];i>=0;i--) {
			if(i >= zsx_ahead) zsx_fetch(T+SA[i-zsx_ahead]);
			if((j = SA[i]) > 0) {
				j--;
				if((c0 = T[j]) != c1) { B[c1] = b-SA; b = SA + B[c1 = c0]; }
				*--b = j==0 || T[j-1] > c1 ? ~j : j;
			} else SA[i] = ~j;
		}
	}
	zsx_del(C); zsx_del(B);
	return primary;
}

// .::/ zsx_run /::.
// Codes what the transform made of the data : long runs of the same byte. Each
// run is its length, then how many other bytes come before this one is back.
// Every decision is judged under three contexts and a small network weighs them.
// The same function codes and decodes, so both sides cannot drift apart.
// .................................

#define zsx_run_half (1<<20)

typedef struct {
	int stretch[4096];
	ushort squash[4096];
	int speed[1024];
	uint32_t *a, *b, *c;	//lengths in the first half, ranks in the second
	int w[128*4];
	zsx_coder_t *rc;		//one of these two is set
	zsx_decoder_t *rd;
} zsx_run_t;

static void zsx_run_del(zsx_run_t *m) {
	if(!m) return;
	zsx_del(m->a); zsx_del(m->b); zsx_del(m->c);
	zsx_del(m);
}

static zsx_run_t *zsx_run(zsx_coder_t *rc, zsx_decoder_t *rd) {
	zsx_run_t *m = zsx_new(zsx_run_t, 1);
	if(!m) return 0;
	m->a = zsx_new(uint32_t, 2*zsx_run_half);
	m->b = zsx_new(uint32_t, 2*zsx_run_half);
	m->c = zsx_new(uint32_t, 2*zsx_run_half);
	if(!m->a || !m->b || !m->c) { zsx_run_del(m); return 0; }
	for(int i=0;i<2*zsx_run_half;i++) m->a[i] = m->b[i] = m->c[i] = 1u<<31;
	zsx_curves(m->squash, m->stretch, m->speed);
	for(int i=0;i<128*4;i++) m->w[i] = 0x6000;
	m->rc = rc;
	m->rd = rd;
	return m;
}

//codes one decision, or reads it when there is a decoder
static int zsx_run_bit(zsx_run_t *m, int bit, uint32_t *a, uint32_t *b, uint32_t *c, int *w) {
	uint32_t va = *a, vb = *b, vc = *c;
	int *st = m->stretch;
	int x = st[va>>20], y = st[vb>>20], z = st[vc>>20];
	int d = (int)(((int64_t)x*w[0] + (int64_t)y*w[1] + (int64_t)z*w[2])>>16);
	if(d>2047) d=2047; else if(d<-2047) d=-2047;
	int p = m->squash[d+2048];
	if(p<32) p=32; else if(p>65504) p=65504;
	if(m->rd) {
		zsx_decoder_t *r = m->rd;
		unsigned int bound = (r->range>>16)*p;
		if(r->code < bound) r->range = bound, bit = 1;
		else r->code -= bound, r->range -= bound, bit = 0;
		while(r->range < zsx_top) r->range <<= 8, r->code = (r->code<<8) | zsx_next(r);
	} else {
		zsx_coder_t *r = m->rc;
		unsigned int bound = (r->range>>16)*p;
		if(bit) r->range = bound;
		else r->low += bound, r->range -= bound;
		while(r->range < zsx_top) r->range <<= 8, zsx_carry(r);
	}
	int err = ((bit<<16)-p)>>1, goal = bit<<22, *speed = m->speed, n;
	w[0] += (x*err+0x8000)>>16; w[1] += (y*err+0x8000)>>16; w[2] += (z*err+0x8000)>>16;
	//the context that follows the byte adapts fastest
	n = va&1023; *a = va + (n<60) + ((uint32_t)(((goal-(int)(va>>10))>>3)*speed[n]) & 0xFFFFFC00u);
	n = vb&1023; *b = vb + (n<250) + ((uint32_t)(((goal-(int)(vb>>10))>>3)*speed[n]) & 0xFFFFFC00u);
	n = vc&1023; *c = vc + (n<250) + ((uint32_t)(((goal-(int)(vc>>10))>>3)*speed[n]) & 0xFFFFFC00u);
	return bit;
}

//a number from 1 up : its size in unary, then the bits under the leading one.
//Up to tree bits they are all modelled, past that only the first three
static int zsx_run_num(zsx_run_t *m, int v, int top, int tree, uint32_t *a, uint32_t *b, uint32_t *c, int *w) {
	int size = 0, e = 0, n = 1, node = 1;
	if(!m->rd) while((v>>size) > 1) size++;
	while(e < top && zsx_run_bit(m, e<size, a+e, b+e, c+e, w+e*4)) e++;
	for(int k=e-1;k>=0;k--) {
		int at = e<=tree ? 24+(1<<e)+node : 24+(2<<tree)+(e<<3)+(e-1-k<3 ? node : 0);
		int bit = zsx_run_bit(m, (v>>k)&1, a+at, b+at, c+at, w+(24+e)*4);
		n = n*2+bit;
		if(e<=tree || e-1-k<2) node = node*2+bit;
	}
	return n;
}

//the coder reads data and rank, the decoder fills data and needs no rank. List
//holds every byte in the order they first show up, and is used up on the way
static int zsx_run_all(zsx_run_t *m, byte *data, int n, byte *rank, byte *list) {
	int last_len[zsx_byte], mean_len[zsx_byte], last_rank[zsx_byte], mean_rank[zsx_byte];
	memset(last_len, 0, sizeof(last_len)); memset(mean_len, 0, sizeof(mean_len));
	memset(last_rank, 0, sizeof(last_rank)); memset(mean_rank, 0, sizeof(mean_rank));
	int i = 0;
	unsigned int ranks = 0, lens = 0;
	while(i < n)
	{
		int c = list[0], len = 0;
		if(!m->rd) while(i+len<n && data[i+len]==c) len++;
		int ql = mean_len[c]>>3, qr = mean_rank[c]>>3;
		if(ql>15) ql=15;
		if(qr>15) qr=15;
		len = zsx_run_num(m, len, 24, 3,
			m->a + ((c*16+last_len[c])<<8),
			m->b + ((ql*64+(lens&63))<<8),
			m->c + (((ranks&15)*256+ql*16+qr)<<8), m->w);
		if(len < 1 || len > n-i || (m->rd && m->rd->bad)) return 0;
		if(m->rd) memset(data+i, c, len);
		i += len;
		int size = 0;
		while((len>>size) > 1) size++;
		int s3 = size>3 ? 3 : size;
		if(i < n)
		{
			int r = m->rd ? 0 : *rank++;
			r = zsx_run_num(m, r, 7, 7,
				m->a + zsx_run_half + ((c*8+last_rank[c])<<9),
				m->b + zsx_run_half + (((ranks&63)*16+qr)<<9),
				m->c + zsx_run_half + ((s3*256+qr*16+ql)<<9), m->w+64*4);
			int away = 0;
			while((r>>away) > 1) away++;
			last_rank[c] = away;
			mean_rank[c] += (away*32-mean_rank[c])>>3;
			ranks = (ranks<<2) | (away>3 ? 3 : away);
			for(int j=0;j<r;j++) list[j] = list[j+1];
			list[r] = c;
		}
		last_len[c] = s3;
		mean_len[c] += (size*32-mean_len[c])>>3;
		lens = (lens<<2) | s3;
	}
	return 1;
}

// .::/ zsx_sorted /::.
// Compress a byte buffer by sorting it : bytes that come before the same text end
// up side by side, and what is left to code is mostly runs.
// .......................
// byte * data 			: the data to compress, 1 to zsx_sorted_max bytes
// byte * out 			: room for the length and an eighth more, plus 1Kb
// .......................
// returns the number of bytes written, -1 if out of memory
// stream : int32 primary index, byte used-1, byte list[used], the coded runs

//the way back packs a position and a byte together on 32 bits
#define zsx_sorted_max 0xFFFFFF

int zsx_sorted(byte *data, byte *out) {
	int n = zsx_len(data), res = -1, runs = 0;
	int *sa = zsx_new(int, n+1);
	byte *line = zsx_new(byte, n+1), *rank = zsx_new(byte, n+1);
	zsx_coder_t *rc = 0;
	zsx_run_t *m = 0;
	int primary = sa && line && rank ? zsx_sais_byte(data, sa, 0, n, zsx_byte, 1) : -1;
	if(primary >= 0)
	{
		//the end of the data sorts first, and what comes before it is its last byte
		line[0] = data[n-1];
		for(int i=0;i<primary;i++) line[i+1] = (byte)sa[i];
		for(int i=primary+1;i<n;i++) line[i] = (byte)sa[i];
		primary++;
		zsx_del(sa); sa = 0;

		//walking back tells how far away the next run of the same byte is
		byte list[zsx_byte], seen[zsx_byte];
		int used = 0;
		memset(seen, 0, sizeof(seen));
		for(int i=0;i<zsx_byte;i++) list[i] = (byte)i;
		for(int i=0;i<n;i++) {
			if(!i || line[i] != line[i-1]) runs++;
			if(!seen[line[i]]) seen[line[i]] = 1, used++;
		}
		int k = runs-1;
		for(int i=n-1;i>=0;i--)
			if(!i || line[i] != line[i-1]) {
				int r = 0;
				byte c = line[i], held = list[0];
				while(held != c) {
					byte next = list[++r];
					list[r] = held;
					held = next;
				}
				list[0] = c;
				rank[k--] = (byte)r;
			}

		zsx_put32(out, (uint32_t)primary);
		out[4] = (byte)(used-1);
		memcpy(out+5, list, used);
		rc = zsx_coder(out+5+used);
		m = rc ? zsx_run(rc, 0) : 0;
		if(m) {
			zsx_run_all(m, line, n, rank, list);
			zsx_flush(rc);
			res = 5+used+rc->start;
		}
	}
	zsx_run_del(m);
	zsx_del(rc); zsx_del(sa); zsx_del(line); zsx_del(rank);
	return res;
}

// .::/ zsx_sorted_read /::.
// The way back from zsx_sorted. Returns result, 0 if failed

byte *zsx_sorted_read(byte *stream, byte *result, int len, int stream_len) {
	if(len < 1 || len > zsx_sorted_max || stream_len < 6) return 0;
	int primary = (int)zsx_get32(stream), used = stream[4]+1;
	if(primary < 1 || primary > len || stream_len < 5+used+5) return 0;

	byte list[zsx_byte], seen[zsx_byte];
	memset(seen, 0, sizeof(seen));
	for(int i=0;i<used;i++) {
		if(seen[stream[5+i]]++) return 0;
		list[i] = stream[5+i];
	}
	for(int i=0,k=used;i<zsx_byte;i++) if(!seen[i]) list[k++] = (byte)i;

	int ok = 0;
	byte *line = zsx_new(byte, len+1);
	uint32_t *next = zsx_new(uint32_t, len+1);
	zsx_decoder_t *rd = zsx_decoder(stream+5+used, stream_len-5-used);
	zsx_run_t *m = rd ? zsx_run(0, rd) : 0;
	if(line && next && m && zsx_run_all(m, line, len, 0, list) && !rd->bad)
	{
		uint32_t at[zsx_byte], sum = 1;
		memset(at, 0, sizeof(at));
		for(int i=0;i<len;i++) at[line[i]]++;
		for(int i=0;i<zsx_byte;i++) { uint32_t c = at[i]; at[i] = sum; sum += c; }
		byte *p = line;
		for(int i=0;i<=len;i++)
			if(i != primary) { int c = *p++; next[i] = (at[c]++<<8) | c; }
		uint32_t row = 0;
		for(int i=len-1;i>=0;i--) {
			uint32_t x = next[row];
			result[i] = (byte)x;
			row = x>>8;
		}
		//a healthy stream comes back exactly to the row it left out
		ok = row == (uint32_t)primary;
	}
	zsx_run_del(m);
	zsx_del(rd); zsx_del(line); zsx_del(next);
	if(!ok) return 0;
	zsx_len(result) = len;
	return result;
}

// .::/ zsx_encode /::.
// Compress a byte buffer : zsx_encode sorts it and is fast, zsx_encode_max uses
// zsx_precomp, about eight times slower for a slightly smaller result.
// .......................
// byte * data 			: the data to compress
// .......................
// returns the compressed byte* buffer, 0 if failed

static byte *zsx_encode_with(byte *data, int best) {
	if(!data) return 0;
	size_t length = zsx_len(data);
	if(length > zsx_buffer-header_sizes || length > INT32_MAX)
		return 0;

	//too small or too large to be sorted
	if(length < 1 || length > zsx_sorted_max) best = 1;

	//both ways read the plain data until the end, so code into another buffer
	byte *buffer = zsx_new(byte, length+length/8+0x400);
	if(!buffer) return 0;
	int len = -1;
	if(best) {
		zsx_coder_t *rc = zsx_coder(buffer);
		if(rc && zsx_precomp(data, rc) >= 0) {
			zsx_flush(rc);
			len = rc->start;
		}
		zsx_del(rc);
	} else len = zsx_sorted(data, buffer);
	if(len < 0 || len > zsx_buffer-header_sizes) {
		zsx_del(buffer);
		return 0;
	}
	memcpy(data+header_sizes, buffer, len);
	zsx_len(data)=header_sizes+len;

	//set size header
	zsx_put32(data, (uint32_t)length);
	zsx_put32(data+4, (uint32_t)len);
	zsx_put32(data+8, best ? zsx_mark : zsx_mark_sorted);
	zsx_put32(data+12, 0);

	zsx_del(buffer);
	return data;
}

byte *zsx_encode(byte *data) { return zsx_encode_with(data, 0); }
byte *zsx_encode_max(byte *data) { return zsx_encode_with(data, 1); }


// .::/ zsx_precomp_read /::.
// Decode the precomp algorithm to a byte buffer. The model only ever looks at
// bytes already decoded, so it grows exactly as it did in zsx_precomp.
// .......................
// byte * stream	 	: the whole compressed payload
// byte * result	    : the decoded data buffer
// int len				: the size of the initial data
// int stream_len		: how many coded bytes the stream holds
// .......................
// returns the decoded byte * result buffer, 0 if failed

byte * zsx_precomp_read(byte *stream, byte*result, int len, int stream_len)
{
	int decoded = 0;
	zsx_decoder_t *rc = zsx_decoder(stream, stream_len);
	zsx_mix_t *m = zsx_mix(result);
	if(!rc || !m) {
		zsx_del(rc);
		zsx_mix_del(m);
		return 0;
	}

	//the model itself writes every finished byte to result
	while(decoded < len && !rc->bad)
	{
		for(int z=0;z<8;z++) zsx_decode_mix(rc, m);
		decoded++;
	}

	int bad = rc->bad;
	zsx_del(rc);
	zsx_mix_del(m);

	if (bad || decoded != len) return 0;

	zsx_len(result) = len;
	result[len] = 0;

	return result;
}

// .::/ zsx_decode /::.
// Decompress a byte buffer, the mark in its header says how it was made.
// On failure data is left untouched.
// .......................
// byte * data 			: the buffer to decompress, header first
// .......................
// returns the decompressed byte* buffer
byte *zsx_decode(byte *data) {
	if(!data) return 0;

	size_t archive_len = zsx_len(data);
	if(archive_len < header_sizes+5 || archive_len > zsx_buffer) return 0;
	uint32_t length = zsx_get32(data);
	int stream_len = (int)archive_len-header_sizes;
	uint32_t mark = zsx_get32(data+8);
	if((mark != zsx_mark && mark != zsx_mark_sorted) || length > zsx_buffer-header_sizes
		|| zsx_get32(data+4) != (uint32_t)stream_len)
		return 0;

	byte *plain = zsx_new(byte, (size_t)length+1);
	byte *result = 0;
	if(plain && (mark == zsx_mark
		? zsx_precomp_read(data+header_sizes, plain, length, stream_len)
		: zsx_sorted_read(data+header_sizes, plain, length, stream_len)))
	{
		memcpy(data, plain, length);
		zsx_len(data) = length;
		result = data;
	}
	zsx_del(plain);
	return result;
}

#ifndef ZSX_LIBRARY

static int zsx_io64(FILE *f, uint64_t v) {
	byte b[8];
	for(int i=0;i<8;i++) b[i]=(byte)(v>>(8*i));
	return fwrite(b, 1, 8, f) == 8;
}
static int zsx_read64(FILE *f, uint64_t *v) {
	byte b[8];
	*v=0;
	if(fread(b,1,8,f)!=8) return 0;
	for(int i=0;i<8;i++) *v |= (uint64_t)b[i]<<(8*i);
	return 1;
}

static int zsx_seek64(FILE *f, uint64_t offset) {
	return offset <= INT64_MAX && _fseeki64(f, (long long)offset, SEEK_SET) == 0;
}

static long long zsx_tell64(FILE *f) {
	fpos_t pos;
	return fgetpos(f, &pos) == 0 ? (long long)pos : -1;
}

static int zsx_file_read(FILE *f, void *data, size_t size, uint64_t end) {
	long long pos = zsx_tell64(f);
	if(pos < 0 || (uint64_t)pos > end || size > end-(uint64_t)pos) return 0;
	return fread(data, 1, size, f) == size;
}


int zsx_bytes_read;

void CALLBACK FIO(DWORD E1, DWORD N2, LPOVERLAPPED ol) {
  zsx_bytes_read = N2;
}

#define max_thread 0x10

int decode = 0;
int high = 0;
volatile LONG zsx_unpack_error = 0;

//compressing cannot go on without memory : stop rather than write a bad file
static byte *zsx_encode_or_quit(byte *data, int best) {
	byte *x = best ? zsx_encode_max(data) : zsx_encode(data);
	if(!x) {
		fprintf(stderr, "\nCan't compress a chunk (out of memory?), output is incomplete.\n");
		ExitProcess(1);
	}
	return x;
}

//undoes every pass of one chunk, returns how many there were, 0 if failed
static DWORD WINAPI zsx_layers_thread(LPVOID data) {
	int layers = 0;
	while(layers < 64 && zsx_decode((byte*)data)) layers++;
	//a mark still standing is a pass that could not be undone
	byte *x = (byte*)data;
	if(zsx_len(x) >= header_sizes && (zsx_get32(x+8) == zsx_mark
		|| zsx_get32(x+8) == zsx_mark_sorted)) return 0;
	return layers;
}

DWORD WINAPI ThreadFunc(LPVOID data)
{
	byte * buffer = (byte*)data;
	size_t initial = zsx_len(data);

	buffer = zsx_encode_or_quit(buffer, high);

	size_t len_zsx = zsx_len(buffer);

	double ratio = (double) len_zsx / (double) initial;
	printf("\r%.2f%% ", 100.0 - ratio*100.0);
	return 0;
}


int test(char *filename) {
	if(decode)
	{
		FILE *in = fopen(filename, "rb");
		if(!in)
		{
			printf("Can't read file!\n");
			return 0;
		}
		char *outfilename = zsx_new(char, strlen(filename) + 16);
		sprintf(outfilename, "%s.decoded", filename);
		FILE *out = fopen(outfilename, "wb");
		if(!out)
		{
			printf("Can't create file!\n");
			fclose(in);
			zsx_del(outfilename);
			return 0;
		}

		int start = GetTickCount();
		uint64_t packed = 0, unpacked = 0;
		int fail = 0, more = 1;
		HANDLE threads[max_thread];
		byte *chunk[max_thread];
		while(more && !fail)
		{
			//read a batch of chunks, each one is decoded by its own thread
			int live = 0;
			while(live < max_thread)
			{
				size_t chunk_len = 0;
				size_t got = fread(&chunk_len, 1, sizeof(chunk_len), in);
				if(!got) { more = 0; break; }
				if(got != sizeof(chunk_len) || !chunk_len || chunk_len > zsx_buffer)
				{
					fail = 1;
					break;
				}
				byte *buffer = zsx_new(byte, zsx_buffer);
				if(!buffer || fread(buffer, 1, chunk_len, in) != chunk_len)
				{
					zsx_del(buffer);
					fail = 1;
					break;
				}
				zsx_len(buffer) = chunk_len;
				packed += chunk_len;
				chunk[live] = buffer;
				threads[live] = CreateThread(NULL, 0, zsx_layers_thread, (LPVOID)buffer, 0, NULL);
				live++;
			}
			//and write them back in the order they were read
			for(int s=0;s<live;s++)
			{
				DWORD layers = 0;
				if(threads[s])
				{
					WaitForSingleObject(threads[s], INFINITE);
					if(!GetExitCodeThread(threads[s], &layers)) layers = 0;
					CloseHandle(threads[s]);
				}
				else layers = zsx_layers_thread(chunk[s]);
				size_t size = zsx_len(chunk[s]);
				if(!layers || fail || fwrite(chunk[s], 1, size, out) != size) fail = 1;
				else unpacked += size;
				zsx_del(chunk[s]);
			}
		}
		fclose(in);
		fclose(out);
		printf("\n%s %s to %s (%llu -> %llu bytes). Took %d seconds.\n",
			fail ? "Failed to decode" : "Decompressed",
			filename, outfilename, (unsigned long long)packed,
			(unsigned long long)unpacked, (int)(GetTickCount()-start)/1000);
		zsx_del(outfilename);
		return !fail;
	}

	//win32 file handling

	int start = GetTickCount();

	OVERLAPPED ol;
	memset(&ol, 0, sizeof(ol));

	HANDLE hFile = CreateFile(filename,GENERIC_READ,
		FILE_SHARE_READ,NULL,OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,NULL);

	if (hFile == INVALID_HANDLE_VALUE) {
		printf("Can't read file!\n");
		return 0;
	};

	uint64_t encoded = 0;
	DWORD file_high;
	DWORD file_low = GetFileSize(hFile, &file_high);
	uint64_t file_size = ((uint64_t)file_high << 32) | file_low;
	char *outfilename = zsx_new(char, 0x100);
	strcpy(outfilename, filename);
	strcat(outfilename, ".zsx");

	FILE *f = fopen(outfilename, "wb");

	if (f == NULL) {
		printf("Can't create file!\n");
		zsx_del(outfilename);
		CloseHandle(hFile);
		return 0;
	};

	printf("\nMulti-thread Encoding...\n");

	//zsx library has a few set of macros.
	//this one takes care of everything about initialization
	HANDLE *threads = zsx_new(HANDLE, max_thread);
	DWORD *ids = zsx_new(DWORD, max_thread);
	byte ** results = zsx_new(byte*, max_thread);
	int next_thread = 0;
	size_t bytesWritten = 0;

		while (encoded < file_size)
		{
			results[next_thread]=zsx_new(byte, zsx_buffer);
				zsx_bytes_read = 0;
				ReadFileEx(hFile, results[next_thread], zsx_chunk, &ol, FIO);
				SleepEx(INFINITE, TRUE);
				encoded += zsx_bytes_read;
				ol.Offset += zsx_bytes_read;
			//a short read means the file ended early : stop instead of looping
			if(zsx_bytes_read == 0)
			{
				zsx_del(results[next_thread]);
				break;
			}
			printf("\r       Bytes read : %d", zsx_bytes_read);
			zsx_len(results[next_thread]) = zsx_bytes_read;
			threads[next_thread] = CreateThread(NULL, 0, ThreadFunc, (LPVOID)results[next_thread], 0, &ids[next_thread]);
			next_thread++;
			if(next_thread==max_thread)
			{

				WaitForMultipleObjects(next_thread, threads, TRUE, INFINITE);

				for(int s=0;s<next_thread;s++)
				{
					//file writing
					size_t len_zsx = zsx_len(results[s]);
					bytesWritten += len_zsx;
					fwrite(&len_zsx, sizeof(size_t), 1, f);
					fwrite(results[s], len_zsx, 1, f);
					zsx_del(results[s]);
					CloseHandle(threads[s]);
				}

				next_thread=0;
				printf("               Total : %.2f%%", ((double)encoded / (double)file_size)*100.0);
			}
		}

		//waiting on an empty set is an error, the last batch can be empty
		if(next_thread)
			WaitForMultipleObjects(next_thread, threads, TRUE, INFINITE);


		for(int s=0;s<next_thread;s++)
		{
			//file writing
			size_t len_zsx = zsx_len(results[s]);
			bytesWritten += len_zsx;
			fwrite(&len_zsx, sizeof(size_t), 1, f);
			fwrite(results[s], len_zsx, 1, f);
			zsx_del(results[s]);
			CloseHandle(threads[s]);
		}
		if(next_thread)
		printf("               Total : %.2f%%", ((double)encoded / (double)file_size)*100.0);

		double ratio = (double)bytesWritten / (double)encoded;
		printf("\rRatio : %.8f%%. ", ratio*100.0);

	fclose(f);
	CloseHandle(hFile);
	printf("\nCompressed to %s.\n", outfilename);
	int elapsed = GetTickCount() - start;
	printf("Took %d seconds.", elapsed/1000);

	//the per run buffers go back to the heap
	zsx_del(threads);
	zsx_del(ids);
	zsx_del(results);
	zsx_del(outfilename);
	return 1;
}

// .:: / ZSX3 archive /::.
// Archive entries follow any existing file content. A fixed footer at EOF
// records the archive body's offset and size, ending in the ZSX3 magic.
// .......................
// per entry :
//   int    name_len       zero ends the archive
//   char   name[name_len] relative, forward slashed, no drive and no ".."
//   byte   kind           0 a file, 1 a folder
//   int64  size           what the file held, for the listing
//   per chunk :
//     int  len            zero ends the chunks of this entry
//     byte data[len]      one zsx_encode chunk, its own header first
// footer : uint64 body offset, uint64 body size, "ZSX3"
// .................................

#define zsx3_magic "ZSX3"

char *zsx_str(const char *s) {
	size_t n = strlen(s);
	char *x = zsx_new(char, n+1);
	memcpy(x, s, n+1);
	return x;
}

//sticks a name under a path, unless the path already ends on a separator
char *zsx_join(const char *a, const char *b) {
	size_t n = strlen(a), m = strlen(b);
	if(!n) return zsx_str(b);
	int sep = !(a[n-1]=='/' || a[n-1]=='\\' || a[n-1]==':');
	char *x = zsx_new(char, n+m+2);
	memcpy(x, a, n);
	if(sep) x[n++] = '/';
	memcpy(x+n, b, m+1);
	return x;
}

//a name inside the archive is relative and forward slashed : the drive, the
//leading separators and every step back up the tree are dropped here, so that
//nothing unpacked can ever land outside the folder it was asked to land in
char *zsx_clean(const char *path) {
	char *out = zsx_new(char, strlen(path)+1);
	const char *s = path;
	int n = 0;
	if(s[0] && s[1]==':') s+=2;
	while(*s=='/' || *s=='\\') s++;
	while(*s)
	{
		const char *e = s;
		while(*e && *e!='/' && *e!='\\') e++;
		int len = e-s;
		if(!(len==1 && s[0]=='.') && !(len==2 && s[0]=='.' && s[1]=='.'))
		{
			if(n) out[n++]='/';
			memcpy(out+n, s, len);
			n += len;
		}
		s = e;
		while(*s=='/' || *s=='\\') s++;
	}
	out[n]=0;
	return out;
}

//and the same read the other way round : a name that came out of an archive
//somebody else made is only trusted if it could have come out of zsx_clean
int zsx_safe(const char *name) {
	if(!*name || name[0]=='/' || name[0]=='\\' || name[1]==':') return 0;
	for(const char *s=name;*s;s++)
		if(s[0]=='.' && s[1]=='.' && (!s[2] || s[2]=='/' || s[2]=='\\')
			&& (s==name || s[-1]=='/' || s[-1]=='\\')) return 0;
	return 1;
}

//every folder on the way to a file is made before the file is
void zsx_mkpath(const char *path) {
	char *x = zsx_str(path);
	for(char *s=x;*s;s++)
		if(*s=='/' || *s=='\\')
		{
			char t = *s;
			*s = 0;
			if(s!=x && s[-1]!=':') CreateDirectory(x, NULL);
			*s = t;
		}
	zsx_del(x);
}

typedef struct {
	char *path;		//where it is on disk
	char *name;		//what it is called inside the archive
	int folder;
} zsx_entry_t;

typedef struct {
	zsx_entry_t *item;
	int count;
	int room;
} zsx_list_t;

void zsx_list_add(zsx_list_t *l, const char *path, const char *name, int folder) {
	if(l->count == l->room)
	{
		int room = l->room ? l->room*2 : 0x40;
		zsx_entry_t *item = zsx_new(zsx_entry_t, room);
		for(int s=0;s<l->count;s++)
			item[s] = l->item[s];
		if(l->item) zsx_del(l->item);
		l->item = item;
		l->room = room;
	}
	l->item[l->count].path = zsx_str(path);
	l->item[l->count].name = zsx_str(name);
	l->item[l->count].folder = folder;
	l->count++;
}

void zsx_list_del(zsx_list_t *l) {
	for(int s=0;s<l->count;s++)
	{
		zsx_del(l->item[s].path);
		zsx_del(l->item[s].name);
	}
	if(l->item) zsx_del(l->item);
	l->item = 0;
	l->count = l->room = 0;
}

//walks a folder down to its leaves. A junction is stepped over rather than
//followed : it can point back up the tree and the walk would never end
void zsx_scan(zsx_list_t *l, const char *path, const char *name) {
	char *pattern = zsx_join(path, "*");
	WIN32_FIND_DATA fd;
	HANDLE h = FindFirstFile(pattern, &fd);
	int found = 0;
	if(h != INVALID_HANDLE_VALUE)
	{
		do {
			if(!strcmp(fd.cFileName,".") || !strcmp(fd.cFileName,"..")) continue;
			if(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
			char *child = zsx_join(path, fd.cFileName);
			char *label = zsx_join(name, fd.cFileName);
			if(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				zsx_scan(l, child, label);
			else
				zsx_list_add(l, child, label, 0);
			found = 1;
			zsx_del(child);
			zsx_del(label);
		} while(FindNextFile(h, &fd));
		FindClose(h);
	}
	//a folder with nothing in it has no file to carry it, so it is named itself
	if(!found) zsx_list_add(l, path, name, 1);
	zsx_del(pattern);
}

//one thing asked for on the command line : a file, a folder taken whole, or a
//wildcard. Win32 matches the wildcard, and a folder it matched is taken whole
//too, so -a out.zsx src\* picks up everything under src
void zsx_add(zsx_list_t *l, const char *arg) {
	if(strchr(arg,'*') || strchr(arg,'?'))
	{
		//the pattern is matched where it lives, which is the path in front of
		//its last separator
		size_t n = strlen(arg);
		while(n && arg[n-1]!='/' && arg[n-1]!='\\' && arg[n-1]!=':') n--;
		char *base = zsx_new(char, n+1);
		memcpy(base, arg, n);
		base[n] = 0;
		char *label = zsx_clean(base);
		WIN32_FIND_DATA fd;
		HANDLE h = FindFirstFile(arg, &fd);
		int found = 0;
		if(h != INVALID_HANDLE_VALUE)
		{
			do {
				if(!strcmp(fd.cFileName,".") || !strcmp(fd.cFileName,"..")) continue;
				if(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
				char *child = zsx_join(base, fd.cFileName);
				char *name = zsx_join(label, fd.cFileName);
				if(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
					zsx_scan(l, child, name);
				else
					zsx_list_add(l, child, name, 0);
				found = 1;
				zsx_del(child);
				zsx_del(name);
			} while(FindNextFile(h, &fd));
			FindClose(h);
		}
		if(!found) printf("Nothing matches %s\n", arg);
		zsx_del(base);
		zsx_del(label);
		return;
	}

	DWORD at = GetFileAttributes(arg);
	if(at == INVALID_FILE_ATTRIBUTES)
	{
		printf("Can't read %s\n", arg);
		return;
	}
	char *name = zsx_clean(arg);
	if(!*name)
		printf("Can't name %s inside an archive\n", arg);
	else if(at & FILE_ATTRIBUTE_DIRECTORY)
		zsx_scan(l, arg, name);
	else
		zsx_list_add(l, arg, name, 0);
	zsx_del(name);
}

DWORD WINAPI zsx_pack_thread(LPVOID data) {
	zsx_encode_or_quit((byte*)data, 0);
	return 0;
}

DWORD WINAPI zsx_unpack_thread(LPVOID data) {
	return zsx_decode((byte*)data) ? 1 : 0;
}

//waits on a batch of chunks and writes what they turned into. They are written
//in the order they were read whatever order they finished in
uint64_t zsx_batch(FILE *f, HANDLE *threads, byte **chunk, int live, int packing) {
	uint64_t written = 0;
	for(int s=0;s<live;s++)
	{
		int valid = 1;
		if(threads[s]) {
			WaitForSingleObject(threads[s], INFINITE);
			if(!packing) {
				DWORD status = 0;
				valid = GetExitCodeThread(threads[s], &status) && status == 1;
			}
			CloseHandle(threads[s]);
		}
		if(!valid) InterlockedExchange(&zsx_unpack_error, 1);
		size_t len = zsx_len(chunk[s]);
		if(packing && valid)
		{
			int coded = len;
			if(f) fwrite(&coded, sizeof(int), 1, f);
		}
		if(valid) {
			if(!f || fwrite(chunk[s], 1, len, f) == len)
				written += len;
			else if(!packing)
				InterlockedExchange(&zsx_unpack_error, 1);
		}
		zsx_del(chunk[s]);
	}
	return written;
}

// .::/ zsx_pack /::.
// Builds a ZSX3 archive out of files, folders and wildcards.
// .......................
// returns 1 when the archive was written
int zsx_pack(const char *outname, char **args, int count) {
	zsx_list_t list;
	memset(&list, 0, sizeof(list));
	for(int s=0;s<count;s++)
		zsx_add(&list, args[s]);

	if(!list.count)
	{
		printf("Nothing to pack.\n");
		zsx_list_del(&list);
		return 0;
	}

	//Keep any file already at outname as the host prefix; append the archive
	//body and its locator footer after it.
	FILE *f = fopen(outname, "ab+");
	if(!f)
	{
		printf("Can't create %s\n", outname);
		zsx_list_del(&list);
		return 0;
	}

	int start = GetTickCount();
	if(_fseeki64(f, 0, SEEK_END)) {
		fclose(f);
		zsx_list_del(&list);
		return 0;
	}
	long long body_start_signed = zsx_tell64(f);
	if(body_start_signed < 0) {
		fclose(f);
		zsx_list_del(&list);
		return 0;
	}
	uint64_t body_start = (uint64_t)body_start_signed;
	printf("\nPacking %d entries into %s...\n", list.count, outname);

	HANDLE *threads = zsx_new(HANDLE, max_thread);
	byte **chunk = zsx_new(byte*, max_thread);
	uint64_t total_in = 0, total_out = 0;
	int stored = 0;

	for(int s=0;s<list.count;s++)
	{
		HANDLE hFile = INVALID_HANDLE_VALUE;
		byte kind = list.item[s].folder ? 1 : 0;
		uint64_t size = 0;

		if(!kind)
		{
			hFile = CreateFile(list.item[s].path, GENERIC_READ, FILE_SHARE_READ,
				NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
			if(hFile == INVALID_HANDLE_VALUE)
			{
				printf("Can't read %s, skipped.\n", list.item[s].path);
				continue;
			}
			DWORD file_high;
			DWORD file_low = GetFileSize(hFile, &file_high);
			size = ((uint64_t)file_high << 32) | file_low;
	
		}

		int name_len = strlen(list.item[s].name);
		fwrite(&name_len, sizeof(int), 1, f);
		fwrite(list.item[s].name, name_len, 1, f);
		fwrite(&kind, 1, 1, f);
		fwrite(&size, sizeof(uint64_t), 1, f);
		stored++;

		int live = 0;
		while(!kind)
		{
			byte *buffer = zsx_new(byte, zsx_buffer);
			DWORD got = 0;
			//a read that brought nothing back is the end of the file
			if(!ReadFile(hFile, buffer, zsx_chunk, &got, NULL) || !got)
			{
				zsx_del(buffer);
				break;
			}
			zsx_len(buffer) = got;
			total_in += got;
			chunk[live] = buffer;
			threads[live] = CreateThread(NULL, 0, zsx_pack_thread, (LPVOID)buffer, 0, NULL);
			//no thread to be had is not a reason to lose the chunk
			if(!threads[live]) zsx_encode_or_quit(buffer, high);
			live++;
			if(live == max_thread)
				total_out += zsx_batch(f, threads, chunk, live, 1), live = 0;
		}
		if(live) total_out += zsx_batch(f, threads, chunk, live, 1);

		//the chunks of this entry are over
		int ends = 0;
		fwrite(&ends, sizeof(int), 1, f);
		if(hFile != INVALID_HANDLE_VALUE) CloseHandle(hFile);

		printf("\r%-52.52s %6.2f%% ", list.item[s].name,
			total_in ? 100.0 - ((double)total_out/(double)total_in)*100.0 : 0.0);
	}

	//A name of no length at all ends the archive body.
	int ends = 0;
	fwrite(&ends, sizeof(int), 1, f);
	long long body_end_signed = zsx_tell64(f);
	int footer_ok = body_end_signed >= 0
		&& (uint64_t)body_end_signed >= body_start
		&& zsx_io64(f, body_start)
		&& zsx_io64(f, (uint64_t)body_end_signed-body_start)
		&& fwrite(zsx3_magic, 1, 4, f) == 4;
	fclose(f);
	if(!footer_ok) {
		printf("Failed to write the ZSX3 footer.\n");
		zsx_del(threads);
		zsx_del(chunk);
		zsx_list_del(&list);
		return 0;
	}

	printf("\rPacked %d entries, %llu bytes into %llu. Ratio : %.4f%%.\n",
		stored, (unsigned long long)total_in, (unsigned long long)total_out,
		total_in ? ((double)total_out/(double)total_in)*100.0 : 0.0);
	printf("Took %d seconds.\n", (int)(GetTickCount()-start)/1000);

	zsx_del(threads);
	zsx_del(chunk);
	zsx_list_del(&list);
	return 1;
}

// .::/ zsx_unpack /::.
// Reads a ZSX3 archive back out. With naming on, nothing is written : the
// entries are only named and measured.
// .......................
// returns 1 when the whole archive was read
int zsx_unpack(const char *inname, const char *root, int naming) {
	InterlockedExchange(&zsx_unpack_error, 0);
	FILE *in = fopen(inname, "rb");
	if(!in)
	{
		printf("Can't read %s\n", inname);
		return 0;
	}

	char magic[4];
	if(_fseeki64(in, 0, SEEK_END)) { fclose(in); return 0; }
	long long file_end_signed = zsx_tell64(in);
	if(file_end_signed < 0) { fclose(in); return 0; }
	uint64_t file_end = (uint64_t)file_end_signed;
	uint64_t body_start = 0, body_end = file_end;
	int found_footer = 0;
	if(file_end >= 20 && zsx_seek64(in, file_end-4)
		&& fread(magic, 1, 4, in)==4 && !memcmp(magic, zsx3_magic, 4))
	{
		uint64_t footer_start = file_end-20, body_size = 0;
		if(zsx_seek64(in, footer_start)
			&& zsx_read64(in, &body_start)
			&& zsx_read64(in, &body_size)
			&& body_start <= footer_start
			&& body_size == footer_start-body_start)
		{
			body_end = footer_start;
			found_footer = 1;
		}
	}
	//Read older ZSX3 files too; their magic was at byte zero and they have no
	//footer, so their entry stream begins immediately after that magic.
	if(!found_footer) {
		if(file_end < 4 || !zsx_seek64(in, 0) || fread(magic, 1, 4, in)!=4
			|| memcmp(magic, zsx3_magic, 4)) {
			printf("%s is not a ZSX3 archive.\n", inname);
			fclose(in);
			return 0;
		}
		body_start = 4;
		body_end = file_end;
	}
	if(!zsx_seek64(in, body_start)) { fclose(in); return 0; }

	int start = GetTickCount();
	HANDLE *threads = zsx_new(HANDLE, max_thread);
	byte **chunk = zsx_new(byte*, max_thread);
	char *name = zsx_new(char, 0x1000);
	uint64_t total_in = 0, total_out = 0;
	int count = 0, fail = 0;

	if(!naming) printf("\nUnpacking %s...\n", inname);

	for(;;)
	{
		int name_len = 0;
		if(!zsx_file_read(in, &name_len, sizeof(int), body_end)) {fail=1; break;}
		//a name of no length at all is the end of the archive
		if(!name_len) {
			if((uint64_t)zsx_tell64(in) != body_end) fail=1;
			break;
		}
		if(name_len < 0 || name_len >= 0x1000) {fail=1; break;}
		if(!zsx_file_read(in, name, (size_t)name_len, body_end)) {fail=1; break;}
		name[name_len] = 0;

		byte kind = 0;
		uint64_t size = 0;
		if(!zsx_file_read(in, &kind, 1, body_end) || kind>1) {fail=1; break;}
		if(!zsx_file_read(in, &size, sizeof(uint64_t), body_end)) {fail=1; break;}

		//a name that could not have come out of zsx_clean is not followed
		int keep = zsx_safe(name);
		if(!keep) printf("Refusing %s\n", name);

		char *full = zsx_join(root, name);
		FILE *out = 0;
		if(!naming && keep)
		{
			zsx_mkpath(full);
			if(kind) {
				if(!CreateDirectory(full, NULL)
					&& GetLastError()!=ERROR_ALREADY_EXISTS) {
					printf("Can't create %s\n", full);
					fail=1;
				} else {
					DWORD attributes=GetFileAttributes(full);
					if(attributes==INVALID_FILE_ATTRIBUTES
						|| !(attributes&FILE_ATTRIBUTE_DIRECTORY)) {
						printf("Can't create directory %s\n", full);
						fail=1;
					}
				}
			} else if(!(out = fopen(full, "wb"))) {
				printf("Can't create %s\n", full);
				fail=1;
			}
		}
		if(naming) printf("%12llu  %s%s\n", (unsigned long long)size, name, kind?"/":"");
		count++;

		uint64_t entry_out_start = total_out;
		int live = 0;
		for(;;)
		{
			int len = 0;
			if(!zsx_file_read(in, &len, sizeof(int), body_end)) {fail=1; break;}
			//and a chunk of no length at all is the end of this entry
			if(!len) break;
			if(len < 0 || len > zsx_buffer) {fail=1; break;}
			byte *buffer = zsx_new(byte, zsx_buffer);
			if(!zsx_file_read(in, buffer, (size_t)len, body_end)) {zsx_del(buffer); fail=1; break;}
			zsx_len(buffer) = len;
			total_in += len;
			if(naming || !keep || (!kind && !out))
			{
				zsx_del(buffer);
				continue;
			}
			chunk[live] = buffer;
			threads[live] = CreateThread(NULL, 0, zsx_unpack_thread, (LPVOID)buffer, 0, NULL);
			if(!threads[live] && !zsx_decode(buffer)) {
				zsx_del(buffer);
				fail = 1;
				break;
			}
			live++;
			if(live == max_thread)
			{
				total_out += zsx_batch(out, threads, chunk, live, 0);
				live = 0;
				if(zsx_unpack_error) { fail = 1; break; }
			}
		}
		if(live) total_out += zsx_batch(out, threads, chunk, live, 0);
		if(zsx_unpack_error) fail = 1;
		if(!naming && keep && !kind && !fail && total_out-entry_out_start != size) {
			printf("\nSize mismatch for %s: expected %llu bytes, decoded %llu.\n",
				name, (unsigned long long)size,
				(unsigned long long)(total_out-entry_out_start));
			fail = 1;
		}

		if(out && fclose(out)) fail=1;
		if(!naming && keep && !kind)
			printf("\r%-52.52s ", name);
		zsx_del(full);
		if(fail) break;
	}

	fclose(in);
	zsx_del(threads);
	zsx_del(chunk);
	zsx_del(name);

	if(fail)
	{
		printf("\n%s ends short or is damaged.\n", inname);
		return 0;
	}
	if(naming)
		printf("%d entries, %llu bytes stored.\n", count, (unsigned long long)total_in);
	else
	{
		printf("\rUnpacked %d entries, %llu bytes into %llu.\n", count,
			(unsigned long long)total_in, (unsigned long long)total_out);
		printf("Took %d seconds.\n", (int)(GetTickCount()-start)/1000);
	}
	return 1;
}

void zsx_usage(const char *self) {
	printf("Usage : %s file                compress one file to file.zsx\n", self);
	printf("        %s -d file.zsx         decode a file.zsx\n", self);
	printf("        %s -z file             smallest result, about 8 times slower\n", self);
	printf("        %s -f out.zsx path...  fast pack files, folders and wildcards\n", self);
	printf("        %s -x out.zsx [into]   unpack an archive, here by default\n", self);
	printf("        %s -l out.zsx          name what an archive holds\n", self);
}

int main(int argc, char **argv) {

	if(argc<2)
	{
		zsx_usage(argv[0]);
	}else if (argv[1][0]=='-' && argv[1][1]=='f')
	{
		if(argc<4) zsx_usage(argv[0]);
		else zsx_pack(argv[2], argv+3, argc-3);
	}else if (argv[1][0]=='-' && argv[1][1]=='x')
	{
		if(argc<3) {
			zsx_usage(argv[0]);
			return 1;
		}
		return zsx_unpack(argv[2], argc>3 ? argv[3] : ".", 0) ? 0 : 1;
	}else if (argv[1][0]=='-' && argv[1][1]=='l')
	{
		if(argc<3) zsx_usage(argv[0]);
		else zsx_unpack(argv[2], ".", 1);
	}else if (argv[1][0]=='-' && argv[1][1]=='d')
	{
		if(argc<3) {
			zsx_usage(argv[0]);
			return 1;
		}
		decode = 1;
		return test(argv[2]) ? 0 : 1;
	}else if (argv[1][0]=='-' && argv[1][1]=='z')
	{
		if(argc<3) {
			zsx_usage(argv[0]);
			return 1;
		}
		high = 1;
		return test(argv[2]) ? 0 : 1;
	}else if (argc==2)
	{
		test(argv[1]);
	}else
	{
		zsx_usage(argv[0]);
	}
	return 0;

}
#endif
