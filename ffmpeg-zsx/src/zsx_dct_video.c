/*
 * ZSXD video, versions 3 and 4, in NUT. This file is the FFmpeg side only:
 * the packet header and its CRC around the picture coders of
 * zsx_fast_video.c (version 3) and zsx_light_video.c (version 4).
 * Stream layout: ffmpeg-zsx/STREAM_PROFILES.md.
 */
#include "config.h"
#include "avcodec.h"
#include "codec_internal.h"
#include "decode.h"
#include "encode.h"
#include "internal.h"
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "libavutil/crc.h"
#include "libavutil/error.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"

#include "zsx_fast_video.h"
#include "zsx_light_video.h"

/* Version 3 : the fast ZSX picture coder. Its packets have a short header :
 * "ZSXD", version, flags, quality, zero, uint32 index, uint32 packet CRC. */
#define ZSXD_FAST             3
/* Version 4 : the same packets around a picture coder made for light decoding */
#define ZSXD_LIGHT            4
#define ZSXD_FAST_HEADER      16
#define ZSXD_EXTRA            16
#define ZSXD_P0               1
#define ZSXD_MAX_DIMENSION    4096

typedef struct ZSXDDCTContext {
    const AVClass *class;
    int quality;
    int width;
    int height;
    uint32_t next_index;
    int have_reference;
    int format;
    int gray;
    ZsxFastVideo *fast;
    ZsxLightVideo *light;
} ZSXDDCTContext;

#define OFFSET(x) offsetof(ZSXDDCTContext, x)
#define VE AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_ENCODING_PARAM
static const AVOption zsxd_options[] = {
    { "zsx_quality", "picture quality", OFFSET(quality),
      AV_OPT_TYPE_INT, { .i64 = 70 }, 1, 100, VE },
    { "zsx_format", "stream version: 4=smallest and lightest to decode, 3=for players without version 4",
      OFFSET(format), AV_OPT_TYPE_INT, { .i64 = ZSXD_LIGHT }, ZSXD_FAST, ZSXD_LIGHT, VE },
    { NULL },
};

static const AVClass zsxd_class = {
    .class_name = "zsx_dct_video",
    .item_name  = av_default_item_name,
    .option     = zsxd_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

static const enum AVPixelFormat zsxd_formats[] = {
    AV_PIX_FMT_YUV420P, AV_PIX_FMT_GRAY8, AV_PIX_FMT_NONE,
};

static int zsxd_open_coder(ZSXDDCTContext *s, int encoder)
{
    if (s->format == ZSXD_FAST)
        s->fast = zsx_fast_open(s->width, s->height, !s->gray, s->quality, encoder);
    else
        s->light = zsx_light_open(s->width, s->height, !s->gray, s->quality, encoder);
    return s->fast || s->light ? 0 : AVERROR(ENOMEM);
}

static int zsxd_init(AVCodecContext *avctx)
{
    ZSXDDCTContext *s = avctx->priv_data;
    if (avctx->width <= 0 || avctx->height <= 0 ||
        avctx->width > ZSXD_MAX_DIMENSION || avctx->height > ZSXD_MAX_DIMENSION ||
        (avctx->width & 1) || (avctx->height & 1))
        return AVERROR(EINVAL);
    s->width = avctx->width;
    s->height = avctx->height;
    if (av_codec_is_encoder(avctx->codec)) {
        s->gray = avctx->pix_fmt == AV_PIX_FMT_GRAY8;
        if (avctx->pix_fmt != AV_PIX_FMT_YUV420P && !s->gray)
            return AVERROR(EINVAL);
        avctx->extradata = av_mallocz(ZSXD_EXTRA + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!avctx->extradata)
            return AVERROR(ENOMEM);
        memcpy(avctx->extradata, "ZSXD", 4);
        avctx->extradata[4] = s->format;
        avctx->extradata[5] = AV_PIX_FMT_YUV420P;
        avctx->extradata[6] = s->quality;
        avctx->extradata[7] = s->gray; /* 1 : no chroma at all */
        AV_WL32(avctx->extradata + 8, avctx->width);
        AV_WL32(avctx->extradata + 12, avctx->height);
        avctx->extradata_size = ZSXD_EXTRA;
        return zsxd_open_coder(s, 1);
    } else {
        const uint8_t *extra = avctx->extradata;
        if (!extra || avctx->extradata_size != ZSXD_EXTRA ||
            memcmp(extra, "ZSXD", 4) ||
            (extra[4] != ZSXD_FAST && extra[4] != ZSXD_LIGHT) ||
            extra[5] != AV_PIX_FMT_YUV420P || !extra[6] || extra[6] > 100 ||
            extra[7] > 1 || AV_RL32(extra + 8) != (uint32_t)avctx->width ||
            AV_RL32(extra + 12) != (uint32_t)avctx->height)
            return AVERROR_INVALIDDATA;
        s->quality = extra[6];
        s->format = extra[4];
        s->gray = extra[7];
        avctx->pix_fmt = s->gray ? AV_PIX_FMT_GRAY8 : AV_PIX_FMT_YUV420P;
        return zsxd_open_coder(s, 0);
    }
}

static int zsxd_close(AVCodecContext *avctx)
{
    ZSXDDCTContext *s = avctx->priv_data;
    s->have_reference = 0;
    zsx_fast_close(s->fast);
    s->fast = NULL;
    zsx_light_close(s->light);
    s->light = NULL;
    return 0;
}

static void zsxd_flush(AVCodecContext *avctx)
{
    ZSXDDCTContext *s = avctx->priv_data;
    s->have_reference = 0;
    s->next_index = 0;
}

static uint32_t zsxd_fast_crc(const uint8_t *packet, size_t size)
{
    const AVCRC *table = av_crc_get_table(AV_CRC_32_IEEE_LE);
    uint32_t crc = av_crc(table, 0, packet, 12);
    return av_crc(table, crc, packet + ZSXD_FAST_HEADER, size - ZSXD_FAST_HEADER);
}

static int zsxd_encode_fast(AVCodecContext *avctx, AVPacket *pkt,
                            const AVFrame *frame, int *got_packet)
{
    ZSXDDCTContext *s = avctx->priv_data;
    const uint8_t *planes[3] = { frame->data[0], frame->data[1], frame->data[2] };
    const uint8_t *coded;
    size_t size;
    int ret, key = !s->have_reference || frame->pict_type == AV_PICTURE_TYPE_I ||
                   (avctx->gop_size > 0 && s->next_index >= (uint32_t)avctx->gop_size);
    if (frame->width != s->width || frame->height != s->height ||
        frame->format != avctx->pix_fmt)
        return AVERROR(EINVAL);
    if ((s->light ? zsx_light_encode(s->light, planes, frame->linesize, &key, &coded, &size)
                  : zsx_fast_encode(s->fast, planes, frame->linesize, &key, &coded, &size)) ||
        size > INT_MAX - ZSXD_FAST_HEADER)
        return AVERROR_EXTERNAL;
    ret = ff_get_encode_buffer(avctx, pkt, size + ZSXD_FAST_HEADER, 0);
    if (ret < 0)
        return ret;
    if (key)
        s->next_index = 0;
    memcpy(pkt->data, "ZSXD", 4);
    pkt->data[4] = s->format;
    pkt->data[5] = key ? 0 : ZSXD_P0;
    pkt->data[6] = s->quality;
    pkt->data[7] = 0;
    /* counted from the last key picture, so any of them can start a decode */
    AV_WL32(pkt->data + 8, s->next_index);
    memcpy(pkt->data + ZSXD_FAST_HEADER, coded, size);
    AV_WL32(pkt->data + 12, zsxd_fast_crc(pkt->data, pkt->size));
    if (key)
        pkt->flags |= AV_PKT_FLAG_KEY;
    s->have_reference = 1;
    s->next_index++;
    *got_packet = 1;
    return 0;
}

static int zsxd_encode(AVCodecContext *avctx, AVPacket *pkt,
                       const AVFrame *frame, int *got_packet)
{
    /* no delayed pictures: nothing to give back when flushed */
    if (!frame)
        return 0;
    return zsxd_encode_fast(avctx, pkt, frame, got_packet);
}

static int zsxd_decode_fast(AVCodecContext *avctx, AVFrame *frame,
                            int *got_frame, AVPacket *avpkt)
{
    ZSXDDCTContext *s = avctx->priv_data;
    const uint8_t *p = avpkt->data;
    int key, plane, ret;
    uint32_t index;
    if (avpkt->size < ZSXD_FAST_HEADER + 4 || !p || memcmp(p, "ZSXD", 4) ||
        p[4] != s->format || (p[5] & ~ZSXD_P0) || p[6] != s->quality || p[7] ||
        zsxd_fast_crc(p, avpkt->size) != AV_RL32(p + 12))
        return AVERROR_INVALIDDATA;
    key = !(p[5] & ZSXD_P0);
    index = AV_RL32(p + 8);
    if (key ? index != 0 : !s->have_reference || index != s->next_index)
        return AVERROR_INVALIDDATA;
    if (s->light ? zsx_light_decode(s->light, p + ZSXD_FAST_HEADER,
                                    avpkt->size - ZSXD_FAST_HEADER, key)
                 : zsx_fast_decode(s->fast, p + ZSXD_FAST_HEADER,
                                   avpkt->size - ZSXD_FAST_HEADER, key)) {
        s->have_reference = 0;
        return AVERROR_INVALIDDATA;
    }
    s->have_reference = 1;
    s->next_index = index + 1;
    ret = ff_get_buffer(avctx, frame, 0);
    if (ret < 0)
        return ret;
    for (plane = 0; plane < (s->gray ? 1 : 3); plane++) {
        int y, stride, width = plane ? s->width / 2 : s->width;
        int height = plane ? s->height / 2 : s->height;
        const uint8_t *source = s->light ? zsx_light_plane(s->light, plane, &stride)
                                         : zsx_fast_plane(s->fast, plane, &stride);
        for (y = 0; y < height; y++)
            memcpy(frame->data[plane] + (ptrdiff_t)y * frame->linesize[plane],
                   source + (ptrdiff_t)y * stride, width);
    }
    frame->pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_P;
    if (key)
        frame->flags |= AV_FRAME_FLAG_KEY;
    *got_frame = 1;
    return avpkt->size;
}

/* a key picture every sixty by default, twelve would waste half of the file */
static const FFCodecDefault zsxd_defaults[] = { { "g", "60" }, { NULL } };

const FFCodec ff_zsx_dct_video_encoder = {
    .p.name         = "zsx_dct_video",
    CODEC_LONG_NAME("ZSXD video, versions 3 and 4"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_ZSX_DCT_VIDEO,
    .p.capabilities = AV_CODEC_CAP_DR1 | AV_CODEC_CAP_ENCODER_REORDERED_OPAQUE,
    .priv_data_size = sizeof(ZSXDDCTContext),
    .p.priv_class   = &zsxd_class,
    .init           = zsxd_init,
    .close          = zsxd_close,
    .flush          = zsxd_flush,
    FF_CODEC_ENCODE_CB(zsxd_encode),
    .defaults       = zsxd_defaults,
    .p.pix_fmts     = zsxd_formats,
};

const FFCodec ff_zsx_dct_video_decoder = {
    .p.name         = "zsx_dct_video",
    CODEC_LONG_NAME("ZSXD video, versions 3 and 4"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_ZSX_DCT_VIDEO,
    .p.capabilities = AV_CODEC_CAP_DR1,
    .priv_data_size = sizeof(ZSXDDCTContext),
    .init           = zsxd_init,
    .close          = zsxd_close,
    .flush          = zsxd_flush,
    FF_CODEC_DECODE_CB(zsxd_decode_fast),
    .p.pix_fmts     = zsxd_formats,
};
