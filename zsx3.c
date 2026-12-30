// Build on windows: tcc zsx3.c -o zsx3
// -z uses a network of 64 cells, -z128 a larger one : smaller and slower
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
#define zsx_mark 0x3358535A


// .::/ zsx_curves /::.
// Integer tables shared by the coder and the decoder, so both always agree on
// every probability.
// .................................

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

//a counter is a probability on 22 bits over a count on 10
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
// Compress a byte buffer with zsx_sorted and put the header in front of it.
// .......................
// byte * data 			: the data to compress, 1 to zsx_sorted_max bytes
// .......................
// returns the compressed byte* buffer, 0 if failed

byte *zsx_encode(byte *data) {
	if(!data) return 0;
	size_t length = zsx_len(data);
	if(length < 1 || length > zsx_sorted_max)
		return 0;

	//the result can be larger than the data, so code into another buffer
	byte *buffer = zsx_new(byte, length+length/8+0x400);
	if(!buffer) return 0;
	int len = zsx_sorted(data, buffer);
	if(len < 0 || len > zsx_buffer-header_sizes) {
		zsx_del(buffer);
		return 0;
	}
	memcpy(data+header_sizes, buffer, len);
	zsx_len(data)=header_sizes+len;

	//set size header
	zsx_put32(data, (uint32_t)length);
	zsx_put32(data+4, (uint32_t)len);
	zsx_put32(data+8, zsx_mark);
	zsx_put32(data+12, 0);

	zsx_del(buffer);
	return data;
}


// .::/ zsx_decode /::.
// Decompress a byte buffer, if its header carries the mark of zsx_encode.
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
	if(mark != zsx_mark || length > zsx_sorted_max
		|| zsx_get32(data+4) != (uint32_t)stream_len)
		return 0;

	byte *plain = zsx_new(byte, (size_t)length+1);
	byte *result = 0;
	if(plain && zsx_sorted_read(data+header_sizes, plain, length, stream_len))
	{
		memcpy(data, plain, length);
		zsx_len(data) = length;
		result = data;
	}
	zsx_del(plain);
	return result;
}

#include <math.h>
// .::/ zsx_lstm /::.
// A recurrent network that reads the text one byte at a time and keeps a
// memory of what it read in its cells, as the large language models do with
// words. After each byte it gives a chance to each of the 256 bytes that may
// come next, and it learns from its own mistakes as it goes.
// It learns from every zsx_lstm_span bytes at once, on more threads, while the
// first one goes on with the weights it had. The new weights are taken at the
// end of the next span, never before and never after, so the coder and the
// decoder see the same weights at the same byte whatever the threads do.
// Only float additions and products in a fixed order, no library call : the
// same build always gets the same chances.
// The number of cells is chosen when compressing and travels in the header.
// The time grows with its square : 64 cells cost about a third more than the
// model alone, 128 almost three times as much. Past that the weights no longer
// fit the cache of one core and each byte has to fetch them from further away.
// .................................

#define zsx_lstm_span 20
//the cells of -z when it is given no number
#ifndef zsx_lstm_cells
#define zsx_lstm_cells 64
#endif
#define zsx_lstm_least 16
#define zsx_lstm_most 1024
#define zsx_lstm_rate 0.004f
//threads that learn at most : one goes back through the cells, all share the rest
#define zsx_lstm_crew 8

//what one span leaves behind for learning
typedef struct {
	float *hs;		//cells before and after each byte, and 1 : span+1 rows of x
	float *cs;		//the memory behind them : span+1 rows of h
	float *f;		//the gates of each byte : forget, output, candidate
	float *tc;
	float *ex;		//the chances, not divided by their total
	float *dy, *dz;
	float total[zsx_lstm_span];
	byte in[zsx_lstm_span], to[zsx_lstm_span];
} zsx_lstm_log_t;

typedef struct {
	float k[80];		//constants for the assembly : keep it first, 16 byte aligned
	float kt[80];		//the same for the learning threads
	float sum[512];		//the chances summed over every node of the byte tree
	int h, g, x;		//cells, rows of the gates, inputs of a gate (cells and 1)
	float *x4;			//inputs of this byte, each one 4 times
	float *b4[2];		//cells after, before each byte of a span, 4 times
	float *dh, *dc;
	//two versions of the weights : one is read while the other is learnt
	float *w[2], *y[2], *e;
	//each slope is followed by its mean and the mean of its square
	float *gw, *gy, *ge;
	int nw, ny, ver, cur, t, ready, crew;
	zsx_lstm_log_t log[2];
	byte used[256];
	float b1, b2, lr;
	volatile LONG job[zsx_lstm_crew], back;
	HANDLE thread[zsx_lstm_crew], go[zsx_lstm_crew];
	struct zsx_lstm_part { void *l; int part; } part[zsx_lstm_crew];
	void *room;
} zsx_lstm_t;

#if defined(__x86_64__)
#ifdef __TINYC__
#define zsx_lstm_clobber "memory"
#define zsx_lstm_used "memory"
#else
#define zsx_lstm_clobber "memory","cc","xmm0","xmm1","xmm2","xmm3","xmm4","xmm5"
#define zsx_lstm_used "memory","cc","rax","rdx","r8","r9","r10","r11","xmm0","xmm1","xmm2","xmm3"
#endif
//out[0..16) += x[i]*m[i*stride .. +16) for every i < n. Each x comes 4 times
static void zsx_lstm_mv16(float *out, float *m, float *x4, int64_t n, int64_t stride) {
	__asm__ __volatile__(
		"movups (%0),%%xmm0\n"
		"movups 16(%0),%%xmm1\n"
		"movups 32(%0),%%xmm2\n"
		"movups 48(%0),%%xmm3\n"
		"1:\n"
		"movups (%2),%%xmm4\n"
		"movups (%1),%%xmm5\n"
		"mulps %%xmm4,%%xmm5\n"
		"addps %%xmm5,%%xmm0\n"
		"movups 16(%1),%%xmm5\n"
		"mulps %%xmm4,%%xmm5\n"
		"addps %%xmm5,%%xmm1\n"
		"movups 32(%1),%%xmm5\n"
		"mulps %%xmm4,%%xmm5\n"
		"addps %%xmm5,%%xmm2\n"
		"movups 48(%1),%%xmm5\n"
		"mulps %%xmm4,%%xmm5\n"
		"addps %%xmm5,%%xmm3\n"
		"add $16,%2\n"
		"add %4,%1\n"
		"sub $1,%3\n"
		"jg 1b\n"
		"movups %%xmm0,(%0)\n"
		"movups %%xmm1,16(%0)\n"
		"movups %%xmm2,32(%0)\n"
		"movups %%xmm3,48(%0)\n"
		: "+r"(out), "+r"(m), "+r"(x4), "+r"(n) : "r"(stride) : zsx_lstm_clobber);
}
//y += b*x, b points to four copies of one float, n is a multiple of 4
static void zsx_lstm_axpy(float *y, float *b, float *x, int64_t n) {
	y += n; x += n; n = -n;
	__asm__ __volatile__(
		"movups (%3),%%xmm0\n"
		"1:\n"
		"movups (%1,%2,4),%%xmm1\n"
		"mulps %%xmm0,%%xmm1\n"
		"movups (%0,%2,4),%%xmm2\n"
		"addps %%xmm1,%%xmm2\n"
		"movups %%xmm2,(%0,%2,4)\n"
		"add $4,%2\n"
		"js 1b\n"
		: "+r"(y), "+r"(x), "+r"(n), "+r"(b) : : zsx_lstm_clobber);
}
//a.b in a fixed order, n is a multiple of 8
static float zsx_lstm_dot(float *a, float *b, int64_t n) {
	float r[4], *o = r;
	a += n; b += n; n = -n;
	__asm__ __volatile__(
		"pxor %%xmm0,%%xmm0\n"
		"pxor %%xmm3,%%xmm3\n"
		"1:\n"
		"movups (%0,%2,4),%%xmm1\n"
		"movups (%1,%2,4),%%xmm2\n"
		"mulps %%xmm2,%%xmm1\n"
		"addps %%xmm1,%%xmm0\n"
		"movups 16(%0,%2,4),%%xmm4\n"
		"movups 16(%1,%2,4),%%xmm5\n"
		"mulps %%xmm5,%%xmm4\n"
		"addps %%xmm4,%%xmm3\n"
		"add $8,%2\n"
		"js 1b\n"
		"addps %%xmm3,%%xmm0\n"
		"movups %%xmm0,(%3)\n"
		: "+r"(a), "+r"(b), "+r"(n), "+r"(o) : : zsx_lstm_clobber);
	return (r[0]+r[1])+(r[2]+r[3]);
}
//s = 0 : v = exp(v). s = 16 : v = 1/(1+exp(-v)). s = 32 : v = 1/(1+exp(-2v))
//2^x is a polynomial on the fraction, the whole part goes in the exponent
static void zsx_lstm_sig(float *v, int64_t n, float *k, int64_t s) {
	__asm__ __volatile__(
		"1:\n"
		"movups (%0),%%xmm0\n"
		"mulps 160(%2,%3,1),%%xmm0\n"
		"minps (%2),%%xmm0\n"
		"maxps 16(%2),%%xmm0\n"
		"mulps 32(%2),%%xmm0\n"
		"pxor %%xmm1,%%xmm1\n"
		"por %%xmm0,%%xmm1\n"
		"addps 48(%2),%%xmm1\n"
		"pxor %%xmm2,%%xmm2\n"
		"por %%xmm1,%%xmm2\n"
		"subps 48(%2),%%xmm2\n"
		"subps %%xmm2,%%xmm0\n"
		"psubd 48(%2),%%xmm1\n"
		"pslld $23,%%xmm1\n"
		"movups 64(%2),%%xmm2\n"
		"mulps %%xmm0,%%xmm2\n"
		"addps 80(%2),%%xmm2\n"
		"mulps %%xmm0,%%xmm2\n"
		"addps 96(%2),%%xmm2\n"
		"mulps %%xmm0,%%xmm2\n"
		"addps 112(%2),%%xmm2\n"
		"mulps %%xmm0,%%xmm2\n"
		"addps 128(%2),%%xmm2\n"
		"mulps %%xmm0,%%xmm2\n"
		"addps 144(%2),%%xmm2\n"
		"paddd %%xmm1,%%xmm2\n"
		"test %3,%3\n"
		"jz 2f\n"
		"addps 144(%2),%%xmm2\n"
		"movups 144(%2),%%xmm3\n"
		"divps %%xmm2,%%xmm3\n"
		"pxor %%xmm2,%%xmm2\n"
		"por %%xmm3,%%xmm2\n"
		"2:\n"
		"movups %%xmm2,(%0)\n"
		"add $16,%0\n"
		"sub $4,%1\n"
		"jg 1b\n"
		: "+r"(v), "+r"(n) : "r"(k), "r"(s) : zsx_lstm_clobber);
}

typedef struct {
	float *from, *to, *g;	//weights read, weights written, slopes then means
	int64_t n;
	float *k;
	int64_t bytes;			//from a slope to its mean
} zsx_lstm_adam_t;

//Adam : each weight moves against the mean of its slope, divided by the root
//of the mean of its square. The slope is cleared for the next span
static void zsx_lstm_adam(zsx_lstm_adam_t *a) {
	__asm__ __volatile__(
		"mov (%%rcx),%%r8\n"
		"mov 8(%%rcx),%%r9\n"
		"mov 16(%%rcx),%%r10\n"
		"mov 24(%%rcx),%%r11\n"
		"mov 32(%%rcx),%%rax\n"
		"mov 40(%%rcx),%%rdx\n"
		"1:\n"
		"movups (%%r10),%%xmm0\n"
		"movups (%%r10,%%rdx,1),%%xmm1\n"
		"mulps 208(%%rax),%%xmm1\n"
		"movups 224(%%rax),%%xmm2\n"
		"mulps %%xmm0,%%xmm2\n"
		"addps %%xmm2,%%xmm1\n"
		"movups %%xmm1,(%%r10,%%rdx,1)\n"
		"movups (%%r10,%%rdx,2),%%xmm3\n"
		"mulps 240(%%rax),%%xmm3\n"
		"mulps %%xmm0,%%xmm0\n"
		"mulps 256(%%rax),%%xmm0\n"
		"addps %%xmm0,%%xmm3\n"
		"movups %%xmm3,(%%r10,%%rdx,2)\n"
		"sqrtps %%xmm3,%%xmm3\n"
		"addps 272(%%rax),%%xmm3\n"
		"mulps 288(%%rax),%%xmm1\n"
		"divps %%xmm3,%%xmm1\n"
		"movups (%%r8),%%xmm2\n"
		"subps %%xmm1,%%xmm2\n"
		"movups %%xmm2,(%%r9)\n"
		"pxor %%xmm0,%%xmm0\n"
		"movups %%xmm0,(%%r10)\n"
		"add $16,%%r8\n"
		"add $16,%%r9\n"
		"add $16,%%r10\n"
		"sub $4,%%r11\n"
		"jg 1b\n"
		: : "c"(a) : zsx_lstm_used);
}
static void zsx_lstm_pause(void) {
	__asm__ __volatile__("pause" : : : "memory");
}
#endif

//out[0..rows) += x[i]*m[i*rows ..] for every i < n, rows a multiple of 16
static void zsx_lstm_mv(float *out, float *m, float *x4, int n, int rows) {
	for(int r=0;r<rows;r+=16) zsx_lstm_mv16(out+r, m+r, x4, n, (int64_t)rows*4);
}

static void zsx_lstm_four(float *x4, float *v, int n) {
	for(int j=0;j<n;j++, x4+=4) x4[0] = x4[1] = x4[2] = x4[3] = v[j];
}

static void zsx_lstm_set(float *k, int at, float v) {
	for(int i=0;i<4;i++) k[at+i] = v;
}

static void zsx_lstm_step(zsx_lstm_t *l, float *from, float *to, float *g, int n, int stride) {
	zsx_lstm_adam_t a;
	a.from = from; a.to = to; a.g = g; a.n = n; a.k = l->kt; a.bytes = (int64_t)stride*4;
	zsx_lstm_adam(&a);
}

// .::/ zsx_lstm_learn /::.
// Goes back over a span from its last byte : how far each chance was from the
// byte that came, then through the cells, how much each weight is to blame.
// Reads the weights of version ver, writes the other version. Part 0 goes back
// through the cells, which can only be done one byte after the other, while
// the others learn the scores of the bytes. Then every part takes its share of
// the rows of the gates. No two parts write the same thing, so the result does
// not depend on which ends first. The slopes of what each byte adds are left
// for zsx_lstm_byte, the first thread reads those.
static void zsx_lstm_share(int x, int part, int parts, int *from, int *to) {
	*from = x*part/parts;
	*to = x*(part+1)/parts;
}

static void zsx_lstm_learn(zsx_lstm_t *l, int part) {
	int g = l->g, H = l->h, X = l->x, S = zsx_lstm_span, v = l->ver, a, b;
	zsx_lstm_log_t *L = l->log+(l->cur^1);
	float *w = l->w[v], *y = l->y[v];
	if(part) {
		//every cell after every byte, times every error on the bytes
		zsx_lstm_share(X, part-1, l->crew-1, &a, &b);
		for(int j=a;j<b;j++) {
			float *x = l->b4[0]+j*S*4;
			for(int s=0;s<S;s++, x+=4) x[0] = x[1] = x[2] = x[3] = L->hs[(s+1)*X+j];
			zsx_lstm_mv(l->gy+j*256, L->dy, l->b4[0]+j*S*4, S, 256);
		}
		if(b > a) zsx_lstm_step(l, y+a*256, l->y[v^1]+a*256, l->gy+a*256, (b-a)*256, l->ny);
		while(!l->back) zsx_lstm_pause();
	} else {
		float *dh = l->dh, *dc = l->dc, one[4] = {1, 1, 1, 1};
		memset(dh, 0, H*sizeof(float));
		memset(dc, 0, H*sizeof(float));
		for(int s=S-1;s>=0;s--) {
			float *z = L->f+s*g, *tc = L->tc+s*H, *cp = L->cs+s*H, *dz = L->dz+s*g, *dy = L->dy+s*256;
			for(int j=0;j<H;j++) dh[j] += zsx_lstm_dot(y+j*256, dy, 256);
			for(int j=0;j<H;j++) {
				float f = z[j], o = z[H+j], c = z[2*H+j], t = tc[j], d = dh[j];
				float m = d*o*(1-t*t)+dc[j];
				dz[j] = m*(cp[j]-c)*f*(1-f);
				dz[H+j] = d*t*o*(1-o);
				dz[2*H+j] = m*(1-f)*(1-c*c);
				dc[j] = m*f;
			}
			zsx_lstm_axpy(l->ge+L->in[s]*g, one, dz, g);
			l->used[L->in[s]] = 1;
			if(s) for(int j=0;j<H;j++) dh[j] = zsx_lstm_dot(w+j*g, dz, g);
		}
		InterlockedExchange(&l->back, 1);
	}
	//every cell before every byte, times every error on the gates
	zsx_lstm_share(X, part, l->crew, &a, &b);
	for(int j=a;j<b;j++) {
		float *x = l->b4[1]+j*S*4;
		for(int s=0;s<S;s++, x+=4) x[0] = x[1] = x[2] = x[3] = L->hs[s*X+j];
		zsx_lstm_mv(l->gw+j*g, L->dz, l->b4[1]+j*S*4, S, g);
	}
	if(b > a) zsx_lstm_step(l, w+a*g, l->w[v^1]+a*g, l->gw+a*g, (b-a)*g, l->nw);
}

static DWORD WINAPI zsx_lstm_thread(LPVOID data) {
	struct zsx_lstm_part *p = (struct zsx_lstm_part*)data;
	zsx_lstm_t *l = (zsx_lstm_t*)p->l;
	volatile LONG *job = l->job+p->part;
	//they sleep between two spans, so that the first thread keeps its speed
	for(;;) {
		WaitForSingleObject(l->go[p->part], INFINITE);
		if(*job == 2) break;
		zsx_lstm_learn(l, p->part);
		InterlockedExchange(job, 0);
	}
	return 0;
}

//stops the threads that were started, then the others are done here in turn
static void zsx_lstm_stop(zsx_lstm_t *l) {
	for(int i=0;i<zsx_lstm_crew;i++) {
		if(l->thread[i]) {
			while(l->job[i]) zsx_lstm_pause();
			InterlockedExchange(l->job+i, 2);
			SetEvent(l->go[i]);
			WaitForSingleObject(l->thread[i], INFINITE);
			CloseHandle(l->thread[i]);
			l->thread[i] = 0;
		}
		if(l->go[i]) CloseHandle(l->go[i]);
		l->go[i] = 0;
	}
}

static void zsx_lstm_del(zsx_lstm_t *l) {
	if(!l) return;
	zsx_lstm_stop(l);
	zsx_del(l->room);
	zsx_del(l);
}

static float zsx_lstm_rand(uint32_t *seed, float scale) {
	*seed = *seed*1664525u+1013904223u;
	return ((int)(*seed>>8)-0x800000)*(scale/0x800000);
}

// .::/ zsx_lstm_see /::.
// Reads one byte, then works out the chances of the next one
static void zsx_lstm_see(zsx_lstm_t *l, int c) {
	int s = l->t, g = l->g, H = l->h, X = l->x;
	zsx_lstm_log_t *L = l->log+l->cur;
	float *x4 = l->x4, *z = L->f+s*g, *k = l->k;
	float *cp = L->cs+s*H, *cn = cp+H, *tc = L->tc+s*H, *hn = L->hs+(s+1)*X;
	zsx_lstm_four(x4, L->hs+s*X, X);
	memcpy(z, l->e+c*g, g*sizeof(float));
	zsx_lstm_mv(z, l->w[l->ver], x4, X, g);
	zsx_lstm_sig(z, 2*H, k, 16);
	zsx_lstm_sig(z+2*H, H, k, 32);
	for(int j=0;j<H;j++) {
		float f = z[j], v = z[2*H+j]*2-1;
		z[2*H+j] = v;
		cn[j] = tc[j] = f*cp[j]+(1-f)*v;
	}
	zsx_lstm_sig(tc, H, k, 32);
	for(int j=0;j<H;j++) {
		tc[j] = tc[j]*2-1;
		hn[j] = z[H+j]*tc[j];
	}
	hn[H] = 1.0f;
	float *ex = L->ex+s*256, *sum = l->sum;
	memset(ex, 0, 256*sizeof(float));
	zsx_lstm_four(x4, hn, X);
	zsx_lstm_mv(ex, l->y[l->ver], x4, X, 256);
	zsx_lstm_sig(ex, 256, k, 0);
	memcpy(sum+256, ex, 256*sizeof(float));
	for(int i=255;i>0;i--) sum[i] = sum[2*i]+sum[2*i+1];
	L->total[s] = sum[1];
	L->in[s] = (byte)c;
	l->t = s+1;
}

// .::/ zsx_lstm_byte /::.
// The byte that was coded. At the end of a span : take the weights learnt from
// the span before, have this one learnt while the next is read
static void zsx_lstm_byte(zsx_lstm_t *l, int c) {
	zsx_lstm_log_t *L = l->log+l->cur;
	int S = zsx_lstm_span, g = l->g;
	if(l->t) L->to[l->t-1] = (byte)c;
	if(l->t == S) {
		if(l->ready) {
			if(l->thread[0])
				for(int i=0;i<l->crew;i++) while(l->job[i]) zsx_lstm_pause();
			else {
				//the same parts one after the other : the cells go first
				l->back = 1;
				for(int i=0;i<l->crew;i++) zsx_lstm_learn(l, i);
			}
			for(int i=0;i<256;i++) if(l->used[i]) {
				zsx_lstm_step(l, l->e+i*g, l->e+i*g, l->ge+i*g, g, 256*g);
				l->used[i] = 0;
			}
			l->ver ^= 1;
		}
		zsx_lstm_log_t *n = l->log+(l->cur^1);
		memcpy(n->hs, L->hs+S*l->x, l->x*sizeof(float));
		memcpy(n->cs, L->cs+S*l->h, l->h*sizeof(float));
		//how far each chance was from the byte that came
		for(int s=0;s<S;s++) {
			float *dy = L->dy+s*256, inv[4];
			inv[0] = inv[1] = inv[2] = inv[3] = 1/L->total[s];
			memset(dy, 0, 256*sizeof(float));
			zsx_lstm_axpy(dy, inv, L->ex+s*256, 256);
			dy[L->to[s]] -= 1;
		}
		//the steps are larger while the means have seen little
		l->b1 *= 0.9f;
		l->b2 *= 0.9999f;
		zsx_lstm_set(l->kt, 72, l->lr*(float)sqrt(1-l->b2)/(1-l->b1));
		l->cur ^= 1;
		l->t = 0;
		l->ready = 1;
		InterlockedExchange(&l->back, 0);
		if(l->thread[0]) for(int i=0;i<l->crew;i++) {
			InterlockedExchange(l->job+i, 1);
			SetEvent(l->go[i]);
		}
	}
	zsx_lstm_see(l, c);
}

//the chance on 12 bits that the next bit is a one, inside the byte at node
static int zsx_lstm_p(zsx_lstm_t *l, int node) {
	float *sum = l->sum;
	int p = (int)(sum[node*2+1]*4096.0f/sum[node]);
	return p<1 ? 1 : p>4095 ? 4095 : p;
}

//a size the network can take : the rows go 16 at a time
static int zsx_lstm_fits(int cells) {
	return cells>=zsx_lstm_least && cells<=zsx_lstm_most && !(cells&15);
}

//cells is how many cells, threads says if more threads may learn
static zsx_lstm_t *zsx_lstm(int cells, int threads) {
	if(!zsx_lstm_fits(cells)) return 0;
	zsx_lstm_t *l = zsx_new(zsx_lstm_t, 1);
	if(!l) return 0;
	int H = l->h = cells, g = l->g = 3*cells, X = l->x = cells+1, S = zsx_lstm_span;
	//more cells need more hands, the first thread still has to be fastest
	l->crew = cells<=64 ? 2 : cells<=192 ? 3 : 4;
	l->nw = X*g;
	l->ny = X*256;
	size_t per = (size_t)(S+1)*X+(size_t)(S+1)*H+(size_t)S*g*2+(size_t)S*H+(size_t)S*256*2;
	size_t n = (size_t)l->nw*5+(size_t)l->ny*5+(size_t)256*g*4
		+per*2+(size_t)X*4+(size_t)X*S*8+(size_t)H*2;
	float *at = (float*)(l->room = zsx_new(float, n));
	if(!at) { zsx_del(l); return 0; }
	l->w[0] = at; at += l->nw;
	l->w[1] = at; at += l->nw;
	l->gw = at; at += l->nw*3;
	l->y[0] = at; at += l->ny;
	l->y[1] = at; at += l->ny;
	l->gy = at; at += l->ny*3;
	l->e = at; at += 256*g;
	l->ge = at; at += 256*g*3;
	for(int i=0;i<2;i++) {
		zsx_lstm_log_t *L = l->log+i;
		L->hs = at; at += (S+1)*X;
		L->cs = at; at += (S+1)*H;
		L->f = at; at += S*g;
		L->dz = at; at += S*g;
		L->tc = at; at += S*H;
		L->ex = at; at += S*256;
		L->dy = at; at += S*256;
	}
	l->x4 = at; at += X*4;
	l->b4[0] = at; at += X*S*4;
	l->b4[1] = at; at += X*S*4;
	l->dh = at; at += H;
	l->dc = at;
	uint32_t seed = 0x5A535834;
	for(int i=0;i<l->nw;i++) l->w[0][i] = zsx_lstm_rand(&seed, 0.2f);
	for(int i=0;i<256*g;i++) l->e[i] = zsx_lstm_rand(&seed, 0.2f);
	//the forget gates start open
	for(int r=0;r<H;r++) l->w[0][H*g+r] = 1.0f;
	memcpy(l->w[1], l->w[0], l->nw*sizeof(float));
	float *k = l->k;
	zsx_lstm_set(k, 0, 87.0f);
	zsx_lstm_set(k, 4, -87.0f);
	zsx_lstm_set(k, 8, 1.44269504f);
	zsx_lstm_set(k, 12, 12582912.0f);
	zsx_lstm_set(k, 16, 1.333355e-3f);
	zsx_lstm_set(k, 20, 9.618129e-3f);
	zsx_lstm_set(k, 24, 5.550411e-2f);
	zsx_lstm_set(k, 28, 2.402265e-1f);
	zsx_lstm_set(k, 32, 6.931472e-1f);
	zsx_lstm_set(k, 36, 1.0f);
	zsx_lstm_set(k, 40, 1.0f);
	zsx_lstm_set(k, 44, -1.0f);
	zsx_lstm_set(k, 48, -2.0f);
	zsx_lstm_set(k, 52, 0.9f);
	zsx_lstm_set(k, 56, 0.1f);
	zsx_lstm_set(k, 60, 0.9999f);
	zsx_lstm_set(k, 64, 0.0001f);
	zsx_lstm_set(k, 68, 1e-6f);
	memcpy(l->kt, k, sizeof(l->kt));
	l->log[0].hs[H] = 1.0f;
	l->lr = zsx_lstm_rate;
	l->b1 = l->b2 = 1.0f;
	int all = threads;
	for(int i=0;i<l->crew && all;i++) {
		l->part[i].l = l;
		l->part[i].part = i;
		l->go[i] = CreateEvent(NULL, FALSE, FALSE, NULL);
		if(l->go[i]) l->thread[i] = CreateThread(NULL, 0, zsx_lstm_thread, l->part+i, 0, NULL);
		if(!l->thread[i]) all = 0;
	}
	//all of them or none : without them the parts are done here, in turn
	if(!all) zsx_lstm_stop(l);
	zsx_lstm_see(l, 0);
	return l;
}

// .::/ zsx_max /::.
// The model behind -z. It reads the data as one piece and guesses every bit
// from many contexts at once. What a context saw is kept as a small state, a
// table learns what each state is worth, several sets of weights mix those
// opinions and a last set mixes the mixes. It only uses integers and the coder
// and the decoder run the same code, so both always agree on every probability.
// .................................

//contexts that own a table of states
#define zsx_max_ctx 18
//contexts that also remember the last byte they led to
#define zsx_max_runs 10
//inputs of the first layer : two for each context, two for each match, two for
//a constant, one for each run. The mixers work on eight of them at a time
#define zsx_max_in 64
//sets of weights in the first layer, and a constant to make eight
#define zsx_max_set 7
//bytes that have to agree before a match is followed
#define zsx_max_long 20
#define zsx_max_short 6
//how many times a state is seen before its worth stops slowing down
#define zsx_max_limit 255
//how fast both layers of weights learn, and the last correction
#define zsx_max_rate 6
#define zsx_max_late 3
#define zsx_max_rate2 2
#define zsx_max_drift 6
//each context gets up to 1<<top rows of 16 bytes
#define zsx_max_top 22
#define zsx_max_apm 16

typedef struct {
	int from, len, guess;		//where it is followed, for how long, the next bit
	int *seen;
	int min, bits;
	uint32_t trust[64*2];
	uint32_t *t;
} zsx_max_match_t;

//what the two inner loops need, laid out for their assembly
typedef struct {
	int64_t goal, low;
	short *in;
	int *stretch;
	uint32_t *map;
	int *speed;
	byte *next;
	int64_t spare;		//row starts at 64, the assembly counts on it
	byte *row[zsx_max_ctx];
	uint32_t *hit[zsx_max_ctx];
} zsx_max_hot_t;

typedef struct {
	zsx_max_hot_t hot;
	byte *buf;
	int pos, node, bits;
	uint32_t c4, c8;
	uint32_t word, word1, word2, word3;
	int line, above, first;		//start of this line, of the one above, its first byte
	int open;					//the last bracket still open
	uint32_t link;				//the word that followed it
	uint32_t after[256];		//the last bytes seen after each byte
	uint32_t *after2;			//and after each pair of bytes
	int slots;					//rows of a table, less one
	byte *table[zsx_max_ctx];
	uint32_t hash[zsx_max_ctx];
	uint32_t at[zsx_max_ctx];
	uint32_t *map;				//what each state is worth, for each context
	short in[zsx_max_in];
	short *weight[zsx_max_set];
	short *w[zsx_max_set];
	int said[zsx_max_set];
	short in2[8];
	short *weight2, *w2, *weight3, *w3;
	uint32_t *run[zsx_max_runs];	//a check, how many times, and the last byte
	uint32_t *last[zsx_max_runs];	//where each context is in there
	uint32_t *worth, *hope[zsx_max_runs];
	int bet[zsx_max_runs];			//the bit each of them expects
	int reach;						//how far the best match goes back
	short k[16];
	int p, p2, rate;
	ushort *apm[3], *a[3];
	zsx_max_match_t match[2];
	zsx_lstm_t *lstm;			//the network, none when it has no cells
	byte next[256][2];			//the state after a zero and after a one
	byte rich[256];				//how much each state has seen
	int speed[1024];
	int stretch[4096];
	ushort squash[4096];
	void *room;
} zsx_max_t;

// A state is how many zeroes and ones were seen, and which came last. A bit
// that contradicts many others makes most of them forgotten.
static int zsx_max_fits(int a, int b) {
	static const byte top[5] = {48, 30, 14, 8, 6};
	int lo = a<b ? a : b, hi = a<b ? b : a;
	return lo<5 && hi<=top[lo];
}

static void zsx_max_states(zsx_max_t *m) {
	int key[256], count = 1;
	memset(key, 0, sizeof(key));
	memset(m->next, 0, sizeof(m->next));
	uint32_t *map = m->map;
	for(int s=0;s<count;s++) {
		int a = key[s]>>8, b = (key[s]>>2)&63, last = key[s]&3;
		//half a hit is added to each side
		map[s] = (uint32_t)(((uint64_t)(b*2+1)<<22)/(a*2+b*2+2)-(b>a))<<10;
		m->rich[s] = a+b;
		for(int bit=0;bit<2;bit++) {
			int x = a, y = b;
			int *same = bit ? &y : &x, *other = bit ? &x : &y;
			++*same;
			if(*other > 2) {
				int n = 0;
				while((*other>>n) > 1) n++;
				*other = n+1;
			}
			while(!zsx_max_fits(x, y)) {
				if(*same > *other) --*same; else --*other;
			}
			//short histories also remember the bit before the last
			int h = x+y<=5 ? ((last&1)<<1)|bit : bit;
			int k = (x<<8)|(y<<2)|h;
			if(x+y==1) k = (x<<8)|(y<<2)|bit;
			int found = 0;
			for(int i=1;i<count && !found;i++) if(key[i]==k) found = i;
			if(!found) {
				//the limits above make fewer than 256 of them
				found = count++;
				key[found] = k;
			}
			m->next[s][bit] = (byte)found;
		}
	}
	for(int i=1;i<zsx_max_ctx;i++) memcpy(map+i*256, map, 256*sizeof(uint32_t));
}

#if defined(__x86_64__)
#ifdef __TINYC__
#define zsx_max_clobber "memory"
#else
#define zsx_max_clobber "memory","cc","xmm0","xmm1","xmm2","xmm3"
#endif
static int zsx_max_dot(short *t, short *w, int64_t n) {
	int r[4], *o = r;
	t += n; w += n; n = -n;
	__asm__ __volatile__(
		"pxor %%xmm0,%%xmm0\n"
		"1:\n"
		"movups (%0,%2,2),%%xmm1\n"
		"movups (%1,%2,2),%%xmm2\n"
		"pmaddwd %%xmm2,%%xmm1\n"
		"psrad $8,%%xmm1\n"
		"paddd %%xmm1,%%xmm0\n"
		"add $8,%2\n"
		"js 1b\n"
		"movups %%xmm0,(%3)\n"
		: "+r"(t), "+r"(w), "+r"(n), "+r"(o) : : zsx_max_clobber);
	return r[0]+r[1]+r[2]+r[3];
}
//k holds the error eight times, then eight ones
static void zsx_max_train(short *t, short *w, int64_t n, short *k) {
	t += n; w += n; n = -n;
	__asm__ __volatile__(
		"movups (%3),%%xmm0\n"
		"movups 16(%3),%%xmm1\n"
		"1:\n"
		"movups (%0,%2,2),%%xmm3\n"
		"paddsw %%xmm3,%%xmm3\n"
		"pmulhw %%xmm0,%%xmm3\n"
		"paddsw %%xmm1,%%xmm3\n"
		"psraw $1,%%xmm3\n"
		"movups (%1,%2,2),%%xmm2\n"
		"paddsw %%xmm3,%%xmm2\n"
		"movups %%xmm2,(%1,%2,2)\n"
		"add $8,%2\n"
		"js 1b\n"
		: "+r"(t), "+r"(w), "+r"(n), "+r"(k) : : zsx_max_clobber);
}
#else
static int zsx_max_dot(short *t, short *w, int64_t n) {
	int d = 0;
	for(int i=0;i<n;i+=2) d += (t[i]*w[i]+t[i+1]*w[i+1])>>8;
	return d;
}
static void zsx_max_train(short *t, short *w, int64_t n, short *k) {
	for(int i=0;i<n;i++) {
		int x = w[i]+((((t[i]*2*k[0])>>16)+1)>>1);
		w[i] = (short)(x>32767 ? 32767 : x<-32768 ? -32768 : x);
	}
}
#endif

#define zsx_max_str2(x) #x
#define zsx_max_str(x) zsx_max_str2(x)
#define zsx_max_row_at "64(%%rcx,%%rdx,8)"
#define zsx_max_hit_at "64+8*" zsx_max_str(zsx_max_ctx) "(%%rcx,%%rdx,8)"
#if defined(__x86_64__)
#ifdef __TINYC__
#define zsx_max_used "memory"
#else
#define zsx_max_used "memory","cc","rax","rdx","r8","r9","r10","r11"
#endif
//two inputs for each context : what its state is worth, on both scales
static void zsx_max_ask(zsx_max_hot_t *h) {
	__asm__ __volatile__(
		"mov 16(%%rcx),%%r8\n"
		"mov 24(%%rcx),%%r9\n"
		"mov 32(%%rcx),%%r10\n"
		"xor %%edx,%%edx\n"
		"1:\n"
		"mov " zsx_max_row_at ",%%rax\n"
		"add 8(%%rcx),%%rax\n"
		"movzbl (%%rax),%%eax\n"
		"lea (%%r10,%%rax,4),%%r11\n"
		"mov %%r11," zsx_max_hit_at "\n"
		"test %%eax,%%eax\n"
		"je 2f\n"
		"mov (%%r11),%%eax\n"
		"shr $20,%%eax\n"
		"mov (%%r9,%%rax,4),%%r11d\n"
		"mov %%r11w,(%%r8)\n"
		"sub $2048,%%eax\n"
		"sar $1,%%eax\n"
		"mov %%ax,2(%%r8)\n"
		"jmp 3f\n"
		"2:\n"
		"movl $0,(%%r8)\n"
		"3:\n"
		"add $4,%%r8\n"
		"add $1024,%%r10\n"
		"add $1,%%rdx\n"
		"cmp $" zsx_max_str(zsx_max_ctx) ",%%rdx\n"
		"jl 1b\n"
		: : "c"(h) : zsx_max_used);
}
//moves what each state is worth towards the bit, then the state itself
static void zsx_max_tell(zsx_max_hot_t *h) {
	__asm__ __volatile__(
		"mov 40(%%rcx),%%r8\n"
		"mov 48(%%rcx),%%r9\n"
		"xor %%edx,%%edx\n"
		"1:\n"
		"mov " zsx_max_hit_at ",%%r11\n"
		"mov (%%r11),%%r11d\n"
		"mov %%r11d,%%r10d\n"
		"and $1023,%%r10d\n"
		"mov %%r11d,%%eax\n"
		"shr $10,%%eax\n"
		"neg %%eax\n"
		"add (%%rcx),%%eax\n"
		"sar $3,%%eax\n"
		"imul (%%r8,%%r10,4),%%eax\n"
		"and $-1024,%%eax\n"
		"add %%r11d,%%eax\n"
		"cmp $" zsx_max_str(zsx_max_limit) ",%%r10d\n"
		"adc $0,%%eax\n"
		"mov " zsx_max_hit_at ",%%r11\n"
		"mov %%eax,(%%r11)\n"
		"mov " zsx_max_row_at ",%%r11\n"
		"add 8(%%rcx),%%r11\n"
		"movzbl (%%r11),%%eax\n"
		"movzbl (%%r9,%%rax,2),%%eax\n"
		"mov %%al,(%%r11)\n"
		"add $1,%%rdx\n"
		"cmp $" zsx_max_str(zsx_max_ctx) ",%%rdx\n"
		"jl 1b\n"
		: : "c"(h) : zsx_max_used);
}
#else
static void zsx_max_ask(zsx_max_hot_t *h) {
	short *in = h->in;
	for(int i=0;i<zsx_max_ctx;i++, in+=2) {
		int s = h->row[i][h->low];
		uint32_t *t = h->hit[i] = h->map+i*256+s;
		int p = *t>>20;
		in[0] = s ? h->stretch[p] : 0;
		in[1] = s ? (p-2048)>>1 : 0;
	}
}
static void zsx_max_tell(zsx_max_hot_t *h) {
	for(int i=0;i<zsx_max_ctx;i++) {
		uint32_t v = *h->hit[i];
		int n = v&1023;
		*h->hit[i] = v+(n<zsx_max_limit)
			+((uint32_t)((((int)h->goal-(int)(v>>10))>>3)*h->speed[n])&0xFFFFFC00u);
		byte *s = h->row[i]+h->low;
		*s = h->next[*s*2];
	}
}
#endif

static void zsx_max_del(zsx_max_t *m) {
	if(!m) return;
	zsx_del(m->room);
	zsx_lstm_del(m->lstm);
	zsx_del(m->map); zsx_del(m->after2);
	for(int i=0;i<zsx_max_set;i++) zsx_del(m->weight[i]);
	zsx_del(m->weight2); zsx_del(m->weight3); zsx_del(m->worth);
	for(int i=0;i<zsx_max_runs;i++) zsx_del(m->run[i]);
	for(int i=0;i<3;i++) zsx_del(m->apm[i]);
	for(int i=0;i<2;i++) zsx_del(m->match[i].seen);
	zsx_del(m);
}

//a row holds a check and the 15 states of half a byte. Four rows share a cache
//line, three of them are tried and the poorest one is given up
static byte *zsx_max_row(zsx_max_t *m, byte *table, uint32_t at, int check) {
	byte *a = table+((size_t)at<<4), *b, *c;
	if(a[0] == check) return a;
	b = table+((size_t)(at^1)<<4);
	if(b[0] == check) return b;
	c = table+((size_t)(at^2)<<4);
	if(c[0] == check) return c;
	if(m->rich[b[1]] < m->rich[a[1]]) a = b;
	if(m->rich[c[1]] < m->rich[a[1]]) a = c;
	((uint64_t*)a)[0] = 0;
	((uint64_t*)a)[1] = 0;
	a[0] = (byte)check;
	return a;
}

//moves every context to its next row, the second half of a byte has its own
static void zsx_max_rows(zsx_max_t *m, uint32_t salt) {
	uint32_t *at = m->at, *hash = m->hash;
	int slots = m->slots;
	for(int i=0;i<zsx_max_ctx;i++) {
		uint32_t h = (hash[i]+salt)*0x9E3779B1u;
		h ^= h>>15;
		h *= 0x85EBCA6Bu;
		at[i] = h;
		byte *p = m->table[i]+((size_t)((h^(h>>13))&slots)<<4);
		zsx_fetch(p);
	}
	for(int i=0;i<zsx_max_ctx;i++) {
		uint32_t h = at[i];
		m->hot.row[i] = zsx_max_row(m, m->table[i], (h^(h>>13))&slots, h>>24);
	}
}

//follows a match while it is right, or looks the last bytes up for another
static void zsx_max_follow(zsx_max_t *m, zsx_max_match_t *x) {
	byte *buf = m->buf;
	int pos = m->pos, min = x->min;
	if(x->len && buf[x->from] == buf[pos-1]) {
		x->from++;
		if(x->len < 0xFFFF) x->len++;
	} else x->len = 0;
	if(pos < min) return;
	uint32_t h = 0;
	for(int i=1;i<=min;i++) h = (h+buf[pos-i]+1)*0x2F0B4C47u;
	h ^= h>>15;
	h = (h*0x9E3779B1u)>>(32-x->bits);
	if(!x->len && x->seen[h]) {
		int from = x->seen[h], len = 0;
		while(len < 400 && len < from && buf[from-1-len] == buf[pos-1-len]) len++;
		if(len >= min) x->from = from, x->len = len;
	}
	x->seen[h] = pos;
}

//a new byte is complete : work every context out again
static void zsx_max_byte(zsx_max_t *m) {
	uint32_t a = m->c4, b = m->c8, *h = m->hash;
	int c = a&0xFF, pos = m->pos;
	int low = c>='A' && c<='Z' ? c+32 : c;
	if((low>='a' && low<='z') || low>=0x80) {
		m->word = (m->word+low+1)*0x2F0B4C47u;
		m->word ^= m->word>>14;
	} else if(m->word) {
		m->word3 = m->word2; m->word2 = m->word1; m->word1 = m->word;
		m->word = 0;
	}
	if(pos) {
		uint32_t p = (a>>8)&0xFFFF;
		m->after[p&0xFF] = (m->after[p&0xFF]<<8)|c;
		m->after2[p] = (m->after2[p]<<8)|c;
	}
	if(c=='\n') { m->above = m->line; m->line = pos; m->first = 0; m->open = 0; m->link = 0; }
	else if(pos-m->line == 1) m->first = c;
	if(c=='[' || c=='{' || c=='<' || c=='(' || c=='=' || c=='&') m->open = c, m->link = 0;
	else if(c==']' || c=='}' || c=='>' || c==')' || c==';') m->open = c, m->link = 0;
	else if(m->open && !m->link && m->word==0) m->link = m->word1;
	int over = m->above+(pos-m->line);
	int up = over < m->line && over < pos ? m->buf[over] : 0;
	uint32_t w = m->word;
	if(pos) for(int i=0;i<zsx_max_runs;i++) {
		uint32_t v = *m->last[i], n = (v>>8)&0xFF;
		if((v&0xFF)==(uint32_t)c && n) { if(n<31) v += 256; }
		else v = (v&0xFFFF0000u)|0x100|c;
		*m->last[i] = v;
	}

	h[0] = c;
	h[1] = a&0xFFFF;
	h[2] = (a&0xFFFFFF)*0x1B873593u;
	h[3] = a*0x2545F491u;
	h[4] = (a*0x2C1B3C6Du)^((b&0xFF)*0x297A2D39u);
	h[5] = (a*0x3D4D51CBu)^((b&0xFFFF)*0x36D2C5A7u);
	h[6] = (a*0x1F351F35u)^(b*0x2F0B4C47u);
	h[7] = w*0x36D2C5A7u + c;
	h[8] = w*0x2545F491u + m->word1*0x3D4D51CBu + c;
	h[9] = (w*0x297A2D39u + m->word1*0x1B873593u + c)^(m->word2*0x2C1B3C6Du);
	h[10] = w*0x3D4D51CBu + m->word2*0x36D2C5A7u + c;
	h[11] = (a&0xFFFF00)*0x2F0B4C47u;
	h[12] = (a&0xFF00FF00)*0x1F351F35u;
	h[13] = w*0x2C1B3C6Du + m->open*0x9E3779u + m->first*0x35A7BDu + c*0x101u;
	h[14] = c + (m->after[c]&0xFFFFFF)*0x2545F491u;
	h[15] = m->after2[a&0xFFFF]*0x1B873593u + c*0x3D4D51u;
	h[16] = up*0x9E3779u + c*0x35A7u + (pos-m->line<255 ? pos-m->line : 255)*0x1F35B7u;
	h[17] = w*0x1F351F35u + m->link*0x2C1B3C6Du + m->open;
	for(int i=0;i<zsx_max_ctx;i++) h[i] = (h[i]^(h[i]>>16))+i*0x6F4F2A35u;

	static const byte who[zsx_max_runs] = {1,2,3,4,5,7,8,9,10,17};
	for(int i=0;i<zsx_max_runs;i++) {
		uint32_t x = h[who[i]]*0x9E3779B1u; x ^= x>>15; x *= 0x85EBCA6Bu;
		uint32_t *q = m->run[i]+(x&m->slots);
		if((*q>>16) != (x>>16)) *q = x&0xFFFF0000u;
		m->last[i] = q;
	}
	zsx_max_follow(m, m->match);
	zsx_max_follow(m, m->match+1);

	//weights move fast at first, then settle
	m->rate = pos < 0x40000 ? zsx_max_rate*3 : pos < 0x200000 ? zsx_max_rate*2 : zsx_max_late;
	int close = m->match[1].len, deep = m->match[0].len;
	int len = deep ? deep : close;
	int q = !len ? 0 : len<8 ? 1 : len<12 ? 2 : len<16 ? 3 : len<24 ? 4 : len<32 ? 5 : len<64 ? 6 : 7;
	m->reach = q;
}

//gathers every opinion on the next bit, returns the chance of a one on 16 bits
static int zsx_max_p(zsx_max_t *m) {
	int node = m->node, bits = m->bits;
	if(node == 1) zsx_max_rows(m, 0);
	else if(bits == 4) zsx_max_rows(m, node*0x3C6EF372u);
	int low = bits<4 ? node : (node&((1<<(bits-4))-1))|(1<<(bits-4));
	int *st = m->stretch, known = 0;
	short *in = m->in;
	m->hot.low = low;
	zsx_max_ask(&m->hot);
	for(int i=3;i<7;i++) if(in[i*2] || in[i*2+1]) known++;
	in += zsx_max_ctx*2;
	for(int i=0;i<2;i++) {
		zsx_max_match_t *x = m->match+i;
		x->t = 0;
		in[0] = in[1] = 0;
		if(x->len) {
			int c = m->buf[x->from]|0x100;
			if((c>>(8-bits)) == node) {
				int l = x->len, g = (c>>(7-bits))&1;
				l = l<32 ? l : l<512 ? 32+((l-32)>>4) : 62;
				x->guess = g;
				x->t = x->trust+l;
				int p = *x->t>>20;
				int s = st[p], d = (p-2048)>>1;
				in[0] = g ? s : -s;
				in[1] = g ? d : -d;
			} else x->len = 0;
		}
		in += 2;
	}
	in[0] = 256; in += 2;
	for(int i=0;i<zsx_max_runs;i++) {
		uint32_t v = *m->last[i];
		m->hope[i] = 0;
		int c = (v&0xFF)|0x100, n = (v>>8)&0xFF;
		if(n && (c>>(8-bits))==node) {
			int g = (c>>(7-bits))&1;
			uint32_t *t = m->worth+((i*32+n)*8+bits);
			m->hope[i] = t; m->bet[i] = g;
			int x = st[*t>>20];
			in[i] = g ? x : -x;
		} else in[i] = 0;
	}
	//and what the network expects
	if(m->lstm) {
		int p = zsx_lstm_p(m->lstm, node);
		in[zsx_max_runs] = st[p];
		in[zsx_max_runs+1] = (p-2048)>>1;
	}

	int c1 = m->c4&0xFF, c2 = (m->c4>>8)&0xFF, q = m->reach;
	int guess = m->match[0].t ? m->match[0].guess+1 : m->match[1].t ? m->match[1].guess+1 : 0;
	if(!guess) q = 0;
	short **w = m->w, **weight = m->weight;
	w[0] = weight[0]+node*zsx_max_in;
	w[1] = weight[1]+c1*zsx_max_in;
	w[2] = weight[2]+(q*8+bits)*zsx_max_in;
	w[3] = weight[3]+c2*zsx_max_in;
	w[4] = weight[4]+((known*8+bits)*3+guess)*zsx_max_in;
	w[5] = weight[5]+((m->open&0x7F)*2+(m->word!=0))*zsx_max_in;
	w[6] = weight[6]+((c1>>5)*256+node)*zsx_max_in;
	short *in2 = m->in2;
	int *said = m->said;
	ushort *squash = m->squash;
	for(int i=0;i<zsx_max_set;i++) {
		int d = zsx_max_dot(m->in, w[i], zsx_max_in)>>8;
		if(d>2047) d = 2047; else if(d<-2047) d = -2047;
		in2[i] = d;
		said[i] = squash[d+2048];
	}
	in2[7] = 256;
	m->w2 = m->weight2+node*8;
	int d = zsx_max_dot(in2, m->w2, 8)>>6;
	if(d>2047) d = 2047; else if(d<-2047) d = -2047;
	int p = squash[d+2048];
	m->p = p;
	m->w3 = m->weight3+c1*8;
	int d3 = zsx_max_dot(in2, m->w3, 8)>>6;
	if(d3>2047) d3 = 2047; else if(d3<-2047) d3 = -2047;
	m->p2 = squash[d3+2048];
	d = (d+d3)>>1;
	p = squash[d+2048];

	//then correct the verdict by how such verdicts turned out
	int x = d+2048, f = x&127;
	x >>= 7;
	ushort *e = m->apm[0]+(c1*256+node)*33+x;
	m->a[0] = e+(f>=64);
	int p0 = (e[0]*(128-f)+e[1]*f)>>7;
	uint32_t h = ((m->c4&0xFFFFFF)*0x9E3779B1u)>>16;
	h = ((h*256+node*0x3D4D51u)^h)&((1<<zsx_max_apm)-1);
	e = m->apm[1]+h*33+x;
	m->a[1] = e+(f>=64);
	int p1 = (e[0]*(128-f)+e[1]*f)>>7;
	h = ((m->hash[7]*0x9E3779B1u)>>12)+node*0x3D4D51u;
	e = m->apm[2]+(h&((1<<zsx_max_apm)-1))*33+x;
	m->a[2] = e+(f>=64);
	int p2 = (e[0]*(128-f)+e[1]*f)>>7;
	p = (p+p0+p1+p2)>>2;
	return p<16 ? 16 : p>65520 ? 65520 : p;
}

//tells every part of the model what the bit really was
static void zsx_max_update(zsx_max_t *m, int bit) {
	int bits = m->bits, node = m->node, *speed = m->speed;
	short *k = m->k;
	int full = bit ? 65535 : 0, rate = m->rate;
	for(int i=0;i<zsx_max_set;i++) {
		int e = ((full-m->said[i])*rate)>>4;
		if(e>32767) e = 32767; else if(e<-32767) e = -32767;
		k[0]=k[1]=k[2]=k[3]=k[4]=k[5]=k[6]=k[7]=e;
		zsx_max_train(m->in, m->w[i], zsx_max_in, k);
	}
	int e = ((full-m->p)*zsx_max_rate2)>>4;
	k[0]=k[1]=k[2]=k[3]=k[4]=k[5]=k[6]=k[7]=e;
	zsx_max_train(m->in2, m->w2, 8, k);
	e = ((full-m->p2)*zsx_max_rate2)>>4;
	k[0]=k[1]=k[2]=k[3]=k[4]=k[5]=k[6]=k[7]=e;
	zsx_max_train(m->in2, m->w3, 8, k);
	for(int i=0;i<zsx_max_runs;i++) {
		uint32_t *t = m->hope[i];
		if(!t) continue;
		uint32_t v = *t;
		int n = v&1023, g = (bit==m->bet[i])<<22;
		*t = v+(n<1022)+((uint32_t)(((g-(int)(v>>10))>>3)*speed[n])&0xFFFFFC00u);
	}
	for(int i=0;i<3;i++) {
		ushort *a = m->a[i];
		*a += (full-*a)>>zsx_max_drift;
	}

	m->hot.goal = bit<<22;
	m->hot.next = m->next[0]+bit;
	zsx_max_tell(&m->hot);
	for(int i=0;i<2;i++) {
		zsx_max_match_t *x = m->match+i;
		if(!x->t) continue;
		uint32_t v = *x->t;
		int n = v&1023, g = (bit==x->guess)<<22;
		*x->t = v+(n<1022)+((uint32_t)(((g-(int)(v>>10))>>3)*speed[n])&0xFFFFFC00u);
	}

	m->bits++;
	m->node = node = (node<<1)+bit;
	if(node < 0x100) return;
	node &= 0xFF;
	m->buf[m->pos++] = (byte)node;
	if(m->lstm) zsx_lstm_byte(m->lstm, node);
	m->c8 = (m->c8<<8)|(m->c4>>24);
	m->c4 = (m->c4<<8)|node;
	m->node = 1;
	m->bits = 0;
	zsx_max_byte(m);
}

//buf is the plain data : complete for the coder, being filled for the decoder.
//The tables follow the length, so that small data does not pay for large ones
static zsx_max_t *zsx_max(byte *buf, int len, int cells) {
	static const int sets[zsx_max_set] = {256, 256, 64, 256, 5*8*3, 256, 2048};
	zsx_max_t *m = zsx_new(zsx_max_t, 1);
	if(!m) return 0;
	int bits = 12, ok = 1;
	while(bits < zsx_max_top && (1<<bits) < len/2) bits++;
	size_t size = (size_t)16<<bits;
	m->slots = (1<<bits)-1;
	m->room = zsx_new(byte, size*zsx_max_ctx+64);
	m->map = zsx_new(uint32_t, 256*zsx_max_ctx);
	m->after2 = zsx_new(uint32_t, 0x10000);
	for(int i=0;i<zsx_max_set;i++)
		if(!(m->weight[i] = zsx_new(short, sets[i]*zsx_max_in))) ok = 0;
	m->weight2 = zsx_new(short, 256*8);
	m->weight3 = zsx_new(short, 256*8);
	m->worth = zsx_new(uint32_t, zsx_max_runs*256);
	for(int i=0;i<zsx_max_runs;i++)
		if(!(m->run[i] = zsx_new(uint32_t, (size_t)m->slots+1))) ok = 0;
	if(!(m->apm[0] = zsx_new(ushort, 0x10000*33))) ok = 0;
	if(!(m->apm[1] = zsx_new(ushort, (1<<zsx_max_apm)*33))) ok = 0;
	if(!(m->apm[2] = zsx_new(ushort, (1<<zsx_max_apm)*33))) ok = 0;
	for(int i=0;i<2;i++) {
		zsx_max_match_t *x = m->match+i;
		x->bits = bits<20 ? bits : 20+(bits>21)*2;
		x->min = i ? zsx_max_short : zsx_max_long;
		if(!(x->seen = zsx_new(int, 1<<x->bits))) ok = 0;
		for(int j=0;j<128;j++) x->trust[j] = 3u<<30;
	}
	if(!ok || !m->room || !m->map || !m->after2 || !m->weight2 || !m->weight3 || !m->worth) {
		zsx_max_del(m);
		return 0;
	}
	for(int i=0;i<zsx_max_runs*256;i++) m->worth[i] = 3u<<30;
	byte *at = (byte*)(((size_t)m->room+63)&~(size_t)63);
	for(int i=0;i<zsx_max_ctx;i++) m->table[i] = at+size*i;
	zsx_curves(m->squash, m->stretch, m->speed);
	zsx_max_states(m);
	for(int i=0;i<zsx_max_set;i++)
		for(int j=0;j<sets[i]*zsx_max_in;j++) m->weight[i][j] = 0x1400;
	for(int i=0;i<256*8;i++) m->weight2[i] = m->weight3[i] = 16384/7;
	for(int j=0;j<3;j++) {
		ushort *a = m->apm[j];
		int n = j ? 1<<zsx_max_apm : 0x10000;
		for(int i=0;i<n;i++, a+=33)
			for(int x=0;x<33;x++) a[x] = zsx_curve[x];
	}
	for(int i=8;i<16;i++) m->k[i] = 1;
	m->buf = buf;
	m->hot.in = m->in;
	m->hot.stretch = m->stretch;
	m->hot.map = m->map;
	m->hot.speed = m->speed;
	if(cells && !(m->lstm = zsx_lstm(cells, 1))) { zsx_max_del(m); return 0; }
	m->node = 1;
	zsx_max_byte(m);
	return m;
}

static void zsx_code_max(zsx_coder_t *c, zsx_max_t *m, int bit) {
	unsigned int bound = (c->range>>16)*zsx_max_p(m);
	if(bit) c->range = bound;
	else c->low += bound, c->range -= bound;
	zsx_max_update(m, bit);
	while(c->range < zsx_top)
		c->range <<= 8, zsx_carry(c);
}

static int zsx_decode_max(zsx_decoder_t *d, zsx_max_t *m) {
	unsigned int bound = (d->range>>16)*zsx_max_p(m);
	int bit = d->code < bound;
	if(bit) d->range = bound;
	else d->code -= bound, d->range -= bound;
	zsx_max_update(m, bit);
	while(d->range < zsx_top)
		d->range <<= 8, d->code = (d->code<<8)|zsx_next(d);
	return bit;
}

// .::/ zsx_words /::.
// Turns the frequent words of a text into short codes before zsx_max sees them.
// The words are taken from the data itself and travel in front of the text.
// Case is moved out of the words, so that The and the share one code.
//   0x80-0xFF  a code of one, two or three bytes, for a word in lower case
//   zsx_w_cap  the next word starts with a capital
//   zsx_w_up   the next word is all capitals
//   zsx_w_raw  a byte that stands for itself, or a run of them over 0x7F
// .................................

#define zsx_w_cap 1
#define zsx_w_up 2
#define zsx_w_raw 3
//how many first bytes are left to the codes of each size
#define zsx_w_one 64
#define zsx_w_two 48
#define zsx_w_three (128-zsx_w_one-zsx_w_two)
#define zsx_w_max (zsx_w_one+zsx_w_two*128+zsx_w_three*0x4000)
#define zsx_w_len 31
//words seen less than this are left as they are
#define zsx_w_least 6

typedef struct {
	const byte *at;		//lower case or not, compared without case
	int len, count, code;
} zsx_word_t;

typedef struct {
	zsx_word_t *item;
	int *slot;
	int bits, count, room;
} zsx_words_t;

static void zsx_words_del(zsx_words_t *w) {
	zsx_del(w->item); zsx_del(w->slot);
	memset(w, 0, sizeof(*w));
}

static int zsx_words_init(zsx_words_t *w, int room) {
	memset(w, 0, sizeof(*w));
	w->room = room;
	w->bits = 1;
	while((1<<w->bits) < room*2) w->bits++;
	w->item = zsx_new(zsx_word_t, room);
	w->slot = zsx_new(int, (size_t)1<<w->bits);
	if(w->item && w->slot) return 1;
	zsx_words_del(w);
	return 0;
}

//finds a word whatever its case, adds it when asked to. Returns 0 if absent
static zsx_word_t *zsx_words_find(zsx_words_t *w, const byte *at, int len, int add) {
	uint32_t h = len;
	for(int i=0;i<len;i++) h = (h+(at[i]|32))*0x2F0B4C47u, h ^= h>>15;
	int mask = (1<<w->bits)-1;
	for(h&=mask; w->slot[h]; h=(h+1)&mask) {
		zsx_word_t *x = w->item+w->slot[h]-1;
		if(x->len != len) continue;
		int i = 0;
		while(i<len && (x->at[i]|32)==(at[i]|32)) i++;
		if(i == len) return x;
	}
	if(!add || w->count >= w->room) return 0;
	zsx_word_t *x = w->item+w->count++;
	x->at = at; x->len = len; x->count = 0; x->code = -1;
	w->slot[h] = w->count;
	return x;
}

static int zsx_upper(int c) { return c>='A' && c<='Z'; }
static int zsx_lower(int c) { return c>='a' && c<='z'; }

//length of the word at s and its case : 0 lower, 1 capital first, 2 all capitals
static int zsx_word_at(const byte *s, const byte *end, int *kind) {
	const byte *p = s;
	*kind = 0;
	if(zsx_upper(*p)) {
		p++;
		if(p<end && zsx_upper(*p)) {
			while(p<end && zsx_upper(*p)) p++;
			*kind = 2;
			return p-s;
		}
		*kind = 1;
	}
	while(p<end && zsx_lower(*p)) p++;
	return p-s;
}

static int zsx_word_order(const zsx_word_t *a, const zsx_word_t *b) {
	int n = a->len<b->len ? a->len : b->len;
	for(int i=0;i<n;i++) {
		int d = (a->at[i]|32)-(b->at[i]|32);
		if(d) return d;
	}
	return a->len-b->len;
}
static int zsx_by_count(const void *a, const void *b) {
	const zsx_word_t *x = a, *y = b;
	if(x->count != y->count) return x->count<y->count ? 1 : -1;
	return zsx_word_order(x, y);
}
static int zsx_by_name(const void *a, const void *b) {
	return zsx_word_order(a, b);
}

//writes a code, returns its size
static int zsx_word_code(byte *out, int code) {
	if(code < zsx_w_one) { out[0] = 0x80+code; return 1; }
	code -= zsx_w_one;
	if(code < zsx_w_two*128) {
		out[0] = 0x80+zsx_w_one+(code>>7);
		out[1] = 0x80+(code&127);
		return 2;
	}
	code -= zsx_w_two*128;
	out[0] = 0x80+zsx_w_one+zsx_w_two+(code>>14);
	out[1] = 0x80+((code>>7)&127);
	out[2] = 0x80+(code&127);
	return 3;
}

// .::/ zsx_words_write /::.
// Returns the text once its words are coded, 0 if it is not worth it or if
// memory ran out. The dictionary comes first :
//   int32 words, then for each a shared length + 32 and the letters that differ
byte *zsx_words_write(const byte *data, int len) {
	zsx_words_t all;
	const byte *end = data+len;
	int letters = 0, high = 0, kind;
	for(int i=0;i<len;i++) {
		int c = data[i]|32;
		if(c>='a' && c<='z') letters++;
		if(data[i]>=0x80 || data[i]<4) high++;
	}
	//this only pays on text
	if(len < 0x1000 || letters < len/2 || high > len/8) return 0;
	if(!zsx_words_init(&all, len/8 < 0x1000000 ? len/8 : 0x1000000)) return 0;
	for(const byte *s=data;s<end;) {
		int n = zsx_word_at(s, end, &kind);
		if(!n) { s++; continue; }
		if(n>1 && n<=zsx_w_len) {
			zsx_word_t *x = zsx_words_find(&all, s, n, 1);
			if(x) x->count++;
		}
		s += n;
	}
	//the best words get the shortest codes, each size is then sorted by name
	int kept = 0;
	for(int i=0;i<all.count;i++)
		if(all.item[i].count >= zsx_w_least) all.item[kept++] = all.item[i];
	qsort(all.item, kept, sizeof(zsx_word_t), zsx_by_count);
	int edge = zsx_w_one+zsx_w_two*128, n = 0;
	for(int i=0;i<kept && n<zsx_w_max;i++)
		if(all.item[i].len > (n<zsx_w_one ? 1 : n<edge ? 2 : 3)) all.item[n++] = all.item[i];
	kept = n;
	all.count = kept;
	int a = kept<zsx_w_one ? kept : zsx_w_one, b = kept<edge ? kept : edge;
	qsort(all.item, a, sizeof(zsx_word_t), zsx_by_name);
	qsort(all.item+a, b-a, sizeof(zsx_word_t), zsx_by_name);
	qsort(all.item+b, kept-b, sizeof(zsx_word_t), zsx_by_name);

	//the text is only kept if it ends shorter than the data, so there is no
	//need for room past that : the writing stops as soon as it gets there
	size_t room = (size_t)len+(size_t)kept*(zsx_w_len+1)+64;
	byte *out = zsx_new(byte, room), *o = out;
	if(!out) { zsx_words_del(&all); return 0; }
	memset(all.slot, 0, sizeof(int)<<all.bits);
	zsx_put32(o, kept); o += 4;
	zsx_word_t *items = all.item, *last = 0;
	all.count = 0;
	for(int i=0;i<kept;i++) {
		zsx_word_t w = items[i], *x = zsx_words_find(&all, w.at, w.len, 1);
		x->code = i;
		int same = 0;
		if(last) while(same<w.len && same<last->len && (w.at[same]|32)==(last->at[same]|32)) same++;
		*o++ = 32+same;
		for(int j=same;j<w.len;j++) *o++ = w.at[j]|32;
		last = x;
	}
	*o++ = '\n';

	int raw = 0;		//the last byte written belongs to a run over 0x7F
	for(const byte *s=data;s<end;) {
		int c = *s, size = zsx_word_at(s, end, &kind);
		if((size_t)(o-out)+size+8 > room) { zsx_words_del(&all); zsx_del(out); return 0; }
		if(!size) {
			if(c>=0x80) {
				if(!raw) *o++ = zsx_w_raw;
				raw = 1;
			} else {
				if(c>=zsx_w_cap && c<=zsx_w_raw) *o++ = zsx_w_raw;
				raw = 0;
			}
			*o++ = c;
			s++;
			continue;
		}
		zsx_word_t *x = size>1 && size<=zsx_w_len ? zsx_words_find(&all, s, size, 0) : 0;
		//a code would be taken for more of the run in front of it
		if(raw && !kind) x = 0;
		raw = 0;
		if(kind == 2 && !x && s+size<end && zsx_lower(s[size])) {
			//the capitals would not know where to stop
			while(size--) *o++ = *s++;
			continue;
		}
		if(kind) *o++ = kind==1 ? zsx_w_cap : zsx_w_up;
		if(x) { o += zsx_word_code(o, x->code); s += size; }
		else while(size--) *o++ = *s++|32;
	}
	zsx_words_del(&all);
	if(o-out >= len) { zsx_del(out); return 0; }
	zsx_len(out) = o-out;
	return out;
}

// .::/ zsx_words_read /::.
// The way back from zsx_words_write. Fills result, returns 0 if failed
int zsx_words_read(const byte *in, int in_len, byte *result, int len) {
	const byte *end = in+in_len;
	if(in_len < 5) return 0;
	uint32_t count = zsx_get32(in);
	in += 4;
	if(count > zsx_w_max) return 0;
	byte *word = zsx_new(byte, (size_t)count*32+32);
	if(!word) return 0;
	//one word every 32 bytes : its length then its letters
	int ok = 1;
	for(uint32_t i=0;i<count && ok;i++) {
		byte *w = word+(size_t)i*32;
		int same = in<end ? *in++-32 : -1;
		if(same<0 || same>zsx_w_len || same>(i ? w[-32] : 0)) { ok = 0; break; }
		if(same) memcpy(w+1, w-31, same);
		while(in<end && zsx_lower(*in)) {
			if(same >= zsx_w_len) { ok = 0; break; }
			w[++same] = *in++;
		}
		w[0] = same;
		if(!same) ok = 0;
	}
	if(in>=end || *in++ != '\n') ok = 0;

	int at = 0, cap = 0, up = 0;
	while(ok && in<end) {
		int c = *in++;
		if(c >= 0x80) {
			int code = c-0x80;
			if(code >= zsx_w_one) {
				int more = code<zsx_w_one+zsx_w_two ? 1 : 2;
				if(end-in < more || in[0]<0x80 || in[more-1]<0x80) { ok = 0; break; }
				if(more == 1) code = zsx_w_one+((code-zsx_w_one)<<7)+(in[0]&127);
				else code = zsx_w_one+zsx_w_two*128
					+((code-zsx_w_one-zsx_w_two)<<14)+((in[0]&127)<<7)+(in[1]&127);
				in += more;
			}
			if((uint32_t)code >= count) { ok = 0; break; }
			byte *w = word+(size_t)code*32;
			int n = w[0];
			if(n > len-at) { ok = 0; break; }
			for(int i=0;i<n;i++) result[at+i] = up || (cap && !i) ? w[i+1]-32 : w[i+1];
			at += n;
			cap = up = 0;
			continue;
		}
		if(c == zsx_w_cap) { cap = 1; continue; }
		if(c == zsx_w_up) { up = 1; continue; }
		if(at >= len) { ok = 0; break; }
		if(c == zsx_w_raw) {
			if(in >= end) { ok = 0; break; }
			c = *in++;
			result[at++] = c;
			if(c >= 0x80)
				while(in<end && *in>=0x80 && at<len) result[at++] = *in++;
			cap = up = 0;
			continue;
		}
		if(zsx_lower(c)) {
			result[at++] = cap || up ? c-32 : c;
			cap = 0;
			continue;
		}
		cap = up = 0;
		result[at++] = c;
	}
	zsx_del(word);
	return ok && at==len;
}

// .::/ zsx_encode_max /::.
// Compress a block with zsx_max, after zsx_words when it is text.
// stream : int32 crc of the data, int32 length once its words are coded, the bits
// The header is the one of zsx_encode with its own mark. The low byte of the
// spare says if the words were coded, the rest how many cells the network has :
// none at all for the files made before it.
// .................................

#define zsx_mark_max 0x3458535A
//how much is read as one piece. More would only help files larger than this
#define zsx_max_block 0x40000000

static uint32_t zsx_crc(const byte *data, int len) {
	uint32_t table[256], crc = 0xFFFFFFFFu;
	for(uint32_t i=0;i<256;i++) {
		uint32_t c = i;
		for(int j=0;j<8;j++) c = c&1 ? (c>>1)^0xEDB88320u : c>>1;
		table[i] = c;
	}
	for(int i=0;i<len;i++) crc = table[(crc^data[i])&0xFF]^(crc>>8);
	return ~crc;
}

typedef void (*zsx_told_t)(int done, int all);

//returns the compressed byte* buffer, 0 if out of memory. With own set, data
//is given away : it is freed as soon as it is no longer needed, else only read
byte *zsx_encode_max(byte *data, int len, zsx_told_t told, int own, int cells) {
	if(cells && !zsx_lstm_fits(cells)) cells = 0;
	if(!data || len < 1 || len > zsx_max_block) {
		if(own) zsx_del(data);
		return 0;
	}
	uint32_t crc = zsx_crc(data, len);
	byte *words = zsx_words_write(data, len), *text = words ? words : data;
	//the text with its words coded is all the model needs
	if(own && words) { zsx_del(data); data = 0; }
	int n = words ? (int)zsx_len(words) : len;
	size_t room = (size_t)n/2+0x10000;
	byte *out = zsx_new(byte, room), *res = 0;
	zsx_coder_t *rc = out ? zsx_coder(out+header_sizes+8) : 0;
	zsx_max_t *m = rc ? zsx_max(text, n, cells) : 0;
	int ok = m != 0;
	for(int i=0;i<n && ok;i++) {
		//data that does not shrink needs more room than what was planned
		if((size_t)(rc->start+rc->pending)+header_sizes+0x100 > room) {
			size_t more = room+room/2;
			byte *x = zsx_new(byte, more);
			if(!x) { ok = 0; break; }
			memcpy(x, out, room);
			zsx_del(out);
			out = x;
			room = more;
			rc->data = out+header_sizes+8;
		}
		//read first : the model writes the byte back once it is complete
		int c = text[i];
		for(int z=7;z>=0;z--) zsx_code_max(rc, m, (c>>z)&1);
		if(told && !(i&0xFFFFF)) told(i, n);
	}
	if(ok) {
		zsx_flush(rc);
		zsx_put32(out, (uint32_t)len);
		zsx_put32(out+4, (uint32_t)rc->start+8);
		zsx_put32(out+8, zsx_mark_max);
		zsx_put32(out+12, (words != 0)|(uint32_t)cells<<8);
		zsx_put32(out+16, crc);
		zsx_put32(out+20, (uint32_t)n);
		zsx_len(out) = (size_t)rc->start+header_sizes+8;
		res = out;
	} else zsx_del(out);
	zsx_max_del(m);
	zsx_del(rc);
	zsx_del(words);
	if(own) zsx_del(data);
	return res;
}

//returns the plain data of one block, 0 if damaged or out of memory
byte *zsx_decode_max_read(byte *data, zsx_told_t told) {
	if(!data || zsx_len(data) < header_sizes+8+5) return 0;
	size_t size = zsx_len(data)-header_sizes;
	uint32_t len = zsx_get32(data), words = zsx_get32(data+12), n = zsx_get32(data+20);
	int cells = words>>8;
	words &= 0xFF;
	if(zsx_get32(data+8) != zsx_mark_max || zsx_get32(data+4) != size || size > INT32_MAX
		|| len < 1 || len > zsx_max_block || words > 1 || (cells && !zsx_lstm_fits(cells))) return 0;
	//zsx_words only keeps what is shorter than the data
	if(words ? n < 1 || n >= len : n != len) return 0;
	byte *text = zsx_new(byte, (size_t)n+1), *res = 0;
	zsx_decoder_t *rd = text ? zsx_decoder(data+header_sizes+8, (int)size-8) : 0;
	zsx_max_t *m = rd ? zsx_max(text, n, cells) : 0;
	int ok = m != 0;
	for(uint32_t i=0;i<n && ok;i++) {
		for(int z=0;z<8;z++) zsx_decode_max(rd, m);
		if(rd->bad) ok = 0;
		if(told && !(i&0xFFFFF)) told(i, n);
	}
	zsx_max_del(m);
	zsx_del(rd);
	if(ok && words) {
		res = zsx_new(byte, (size_t)len+1);
		if(!res || !zsx_words_read(text, n, res, len)) ok = 0;
	} else if(ok) res = text, text = 0;
	zsx_del(text);
	if(ok && zsx_crc(res, len) != zsx_get32(data+16)) ok = 0;
	if(!ok) { zsx_del(res); return 0; }
	zsx_len(res) = len;
	return res;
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
volatile LONG zsx_unpack_error = 0;

//compressing cannot go on without memory : stop rather than write a bad file
static byte *zsx_encode_or_quit(byte *data) {
	byte *x = zsx_encode(data);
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
	if(zsx_len(x) >= header_sizes && zsx_get32(x+8) == zsx_mark) return 0;
	return layers;
}

DWORD WINAPI ThreadFunc(LPVOID data)
{
	byte * buffer = (byte*)data;
	size_t initial = zsx_len(data);

	buffer = zsx_encode_or_quit(buffer);

	size_t len_zsx = zsx_len(buffer);

	double ratio = (double) len_zsx / (double) initial;
	printf("\r%.2f%% ", 100.0 - ratio*100.0);
	return 0;
}


static void zsx_told(int done, int all) {
	printf("\r%6.2f%% ", all ? 100.0*done/all : 0.0);
	fflush(stdout);
}

// .::/ zsx_max_file /::.
// The -z option and its way back : every block is read whole and goes through
// zsx_max on a single thread, since it learns from all that came before.
// file : for each block, uint64 length then what zsx_encode_max returned
// .......................
// returns 1 when the whole file was written
int zsx_max_file(const char *filename, int back, int cells) {
	FILE *in = fopen(filename, "rb");
	if(!in) {
		printf("Can't read file!\n");
		return 0;
	}
	char *outname = zsx_new(char, strlen(filename)+16);
	if(!outname) { fclose(in); return 0; }
	sprintf(outname, back ? "%s.decoded" : "%s.zsx", filename);
	FILE *out = fopen(outname, "wb");
	if(!out) {
		printf("Can't create file!\n");
		fclose(in);
		zsx_del(outname);
		return 0;
	}

	int start = GetTickCount(), fail = 0;
	uint64_t from = 0, to = 0;
	while(!fail)
	{
		uint64_t size = zsx_max_block;
		long long at = zsx_tell64(in), end = -1;
		if(at >= 0 && !_fseeki64(in, 0, SEEK_END)) end = zsx_tell64(in);
		if(end < at || !zsx_seek64(in, at)) { fail = 1; break; }
		//only what is left of the file is asked for
		if(!back && (uint64_t)(end-at) < size) size = end-at;
		if(!back && !size) break;
		if(back) {
			size_t got = fread(&size, 1, 8, in);
			if(!got) break;
			if(got != 8 || size < header_sizes || size > INT32_MAX) { fail = 1; break; }
			//the length is not trusted before the file is known to hold it
			if((uint64_t)(end-at-8) < size) { fail = 1; break; }
		}
		byte *data = zsx_new(byte, size);
		if(!data) { fail = 2; break; }
		size_t got = fread(data, 1, size, in);
		if(ferror(in) || (back && got != size)) fail = 1;
		if(fail || !got) { zsx_del(data); break; }
		zsx_len(data) = got;
		byte *res;
		if(back) {
			res = zsx_decode_max_read(data, zsx_told);
			zsx_del(data);
		} else res = zsx_encode_max(data, (int)got, zsx_told, 1, cells);
		if(!res) { fail = back ? 1 : 2; break; }
		uint64_t len = zsx_len(res);
		if(!back && fwrite(&len, 1, 8, out) != 8) fail = 3;
		if(!fail && fwrite(res, 1, len, out) != len) fail = 3;
		zsx_del(res);
		from += got+(back ? 8 : 0);
		to += len+(back ? 0 : 8);
	}
	fclose(in);
	if(fclose(out) && !fail) fail = 3;
	if(fail) {
		printf("\nFailed, %s is incomplete : %s.\n", outname,
			fail==1 ? "the input is damaged, unreadable or there is no memory left"
			: fail==2 ? "no memory left, -z needs about 1.5 Gb more than the file (read 1 Gb at a time) and a 64-bit build"
			: "it can't be written");
	} else {
		printf("\r%s to %s (%llu -> %llu bytes", back ? "Decompressed" : "Compressed",
			outname, (unsigned long long)from, (unsigned long long)to);
		if(!back && from) printf(", %.3f%%", 100.0*to/from);
		printf("). Took %d seconds.\n", (int)(GetTickCount()-start)/1000);
	}
	zsx_del(outname);
	return !fail;
}

//tells from its first block if a file was made by -z
static int zsx_max_made(const char *filename) {
	byte head[24];
	FILE *in = fopen(filename, "rb");
	if(!in) return 0;
	int made = fread(head, 1, 24, in)==24 && zsx_get32(head+16)==zsx_mark_max;
	fclose(in);
	return made;
}


int test(char *filename) {
	if(decode)
	{
		if(zsx_max_made(filename)) return zsx_max_file(filename, 1, 0);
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
// zsx only reads these archives now, it no longer makes them : one file is
// compressed at a time. Archive entries follow any existing file content. A
// fixed footer at EOF records the archive body's offset and size, ending in
// the ZSX3 magic.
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

//a name inside an archive is relative and forward slashed. One that came out of
//an archive somebody else made is only trusted if it can not land outside the
//folder it was asked to land in : no drive, no leading separator, no step up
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

DWORD WINAPI zsx_unpack_thread(LPVOID data) {
	return zsx_decode((byte*)data) ? 1 : 0;
}

//waits on a batch of chunks and writes what they turned into. They are written
//in the order they were read whatever order they finished in
uint64_t zsx_batch(FILE *f, HANDLE *threads, byte **chunk, int live) {
	uint64_t written = 0;
	for(int s=0;s<live;s++)
	{
		int valid = 1;
		if(threads[s]) {
			WaitForSingleObject(threads[s], INFINITE);
			DWORD status = 0;
			valid = GetExitCodeThread(threads[s], &status) && status == 1;
			CloseHandle(threads[s]);
		}
		if(!valid) InterlockedExchange(&zsx_unpack_error, 1);
		size_t len = zsx_len(chunk[s]);
		if(valid) {
			if(!f || fwrite(chunk[s], 1, len, f) == len)
				written += len;
			else
				InterlockedExchange(&zsx_unpack_error, 1);
		}
		zsx_del(chunk[s]);
	}
	return written;
}

// .::/ zsx_unpack /::.
// Reads a ZSX3 archive back out.
// .......................
// returns 1 when the whole archive was read
int zsx_unpack(const char *inname, const char *root) {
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

	printf("\nUnpacking %s...\n", inname);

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

		//a name that could land outside root is not followed
		int keep = zsx_safe(name);
		if(!keep) printf("Refusing %s\n", name);

		char *full = zsx_join(root, name);
		FILE *out = 0;
		if(keep)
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
			if(!keep || (!kind && !out))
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
				total_out += zsx_batch(out, threads, chunk, live);
				live = 0;
				if(zsx_unpack_error) { fail = 1; break; }
			}
		}
		if(live) total_out += zsx_batch(out, threads, chunk, live);
		if(zsx_unpack_error) fail = 1;
		if(keep && !kind && !fail && total_out-entry_out_start != size) {
			printf("\nSize mismatch for %s: expected %llu bytes, decoded %llu.\n",
				name, (unsigned long long)size,
				(unsigned long long)(total_out-entry_out_start));
			fail = 1;
		}

		if(out && fclose(out)) fail=1;
		if(keep && !kind)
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
	printf("\rUnpacked %d entries, %llu bytes into %llu.\n", count,
		(unsigned long long)total_in, (unsigned long long)total_out);
	printf("Took %d seconds.\n", (int)(GetTickCount()-start)/1000);
	return 1;
}

void zsx_usage(const char *self) {
	printf("Usage : %s file                compress one file to file.zsx\n", self);
	printf("        %s -d file.zsx         decode a file.zsx\n", self);
	printf("        %s -z file             smallest result, but hours instead of seconds\n", self);
	printf("        %s -zN file            the same with a network of N cells, 0 for none\n", self);
	printf("        %s -x old.zsx [into]   unpack an archive made by an older zsx\n", self);
}

int main(int argc, char **argv) {

	if(argc<2)
	{
		zsx_usage(argv[0]);
	}else if (argv[1][0]=='-' && argv[1][1]=='x')
	{
		if(argc<3) {
			zsx_usage(argv[0]);
			return 1;
		}
		return zsx_unpack(argv[2], argc>3 ? argv[3] : ".") ? 0 : 1;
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
		//-z alone takes the cells zsx was built with, -z0 does without them
		int cells = zsx_lstm_cells;
		if(argv[1][2]) {
			char *end;
			long n = strtol(argv[1]+2, &end, 10);
			if(*end || (n && !zsx_lstm_fits((int)n))) {
				printf("The network takes from %d to %d cells, 16 at a time.\n",
					zsx_lstm_least, zsx_lstm_most);
				return 1;
			}
			cells = (int)n;
		}
		return zsx_max_file(argv[2], 0, cells) ? 0 : 1;
	}else if (argc==2)
	{
		test(argv[1]);
	}else
	{
		//-f and -l are gone with the archives zsx no longer makes
		zsx_usage(argv[0]);
		return 1;
	}
	return 0;

}
#endif
