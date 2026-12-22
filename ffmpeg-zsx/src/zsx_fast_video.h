/* ZSXD version 3 picture coder : motion compensated 8x8 transform, coded with
 * the range coder and mixing model of the fast ZSX compressor.
 * Portable C11, integer only : every build rebuilds the very same pixels. */
#ifndef ZSX_FAST_VIDEO_H
#define ZSX_FAST_VIDEO_H
#include <stddef.h>
#include <stdint.h>

typedef struct ZsxFastVideo ZsxFastVideo;

/* color 0 keeps luma only. Returns NULL if out of memory or bad geometry */
ZsxFastVideo *zsx_fast_open(int width, int height, int color, int quality, int encoder);
void zsx_fast_close(ZsxFastVideo *);

/* Codes one picture. *key asks for a key picture, and tells what was made.
 * The bytes belong to the coder until its next call. 0 or a negative error */
int zsx_fast_encode(ZsxFastVideo *, const uint8_t *const planes[3], const int strides[3],
                    int *key, const uint8_t **out, size_t *size);
/* Decodes one picture. A key picture restarts everything */
int zsx_fast_decode(ZsxFastVideo *, const uint8_t *data, size_t size, int key);
/* The picture both sides hold after a successful call */
const uint8_t *zsx_fast_plane(const ZsxFastVideo *, int plane, int *stride);

/* The same coder for sound : blocks of frequency levels, one after the other
 * for each channel. Nothing is kept from one call to the next. */
ZsxFastVideo *zsx_fast_open_levels(int encoder);
int zsx_fast_pack_levels(ZsxFastVideo *, const int32_t *levels, int frames, int channels,
                         int bins, const uint8_t **out, size_t *size);
int zsx_fast_unpack_levels(ZsxFastVideo *, const uint8_t *data, size_t size,
                           int32_t *levels, int frames, int channels, int bins);
#endif
