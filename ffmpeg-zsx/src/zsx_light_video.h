/* ZSXD version 4 picture coder : made to be decoded with next to no work.
 * Portable C11, the decoder is integer only : every build rebuilds the very
 * same pixels. */
#ifndef ZSX_LIGHT_VIDEO_H
#define ZSX_LIGHT_VIDEO_H
#include <stddef.h>
#include <stdint.h>

typedef struct ZsxLightVideo ZsxLightVideo;

/* color 0 keeps luma only. Returns NULL if out of memory or bad geometry */
ZsxLightVideo *zsx_light_open(int width, int height, int color, int quality, int encoder);
void zsx_light_close(ZsxLightVideo *);

/* Codes one picture. *key asks for a key picture, and tells what was made.
 * The bytes belong to the coder until its next call. 0 or a negative error */
int zsx_light_encode(ZsxLightVideo *, const uint8_t *const planes[3], const int strides[3],
                     int *key, const uint8_t **out, size_t *size);
/* Decodes one picture. A key picture restarts everything */
int zsx_light_decode(ZsxLightVideo *, const uint8_t *data, size_t size, int key);
/* The picture both sides hold after a successful call */
const uint8_t *zsx_light_plane(const ZsxLightVideo *, int plane, int *stride);
#endif
