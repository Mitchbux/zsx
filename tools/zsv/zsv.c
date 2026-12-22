/* ZSV black and white portrait converter. Uses FFmpeg libraries directly, not ffmpeg.exe.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <errno.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersrc.h>
#include <libavfilter/buffersink.h>
#include <libavutil/display.h>
#include <libavutil/opt.h>
#ifdef _WIN32
#include <windows.h>
#include <wchar.h>
#endif

typedef struct Track {
    AVCodecContext *dec, *enc;
    AVStream *in, *out;
    AVFilterGraph *graph;
    AVFilterContext *source, *sink;
    int video;
} Track;
static AVFormatContext *input, *output;
static Track video, audio;
static int64_t origin, silent_pts;
static char temporary[4096];
enum { MODE_GRAY, MODE_RED, MODE_COLOR };
static int mode = MODE_GRAY, quality = 60, box_w = 480, box_h = 854, keep_landscape;
static int out_w, out_h, quarter; /* quarter : turned to fill a portrait phone */
static char rotate_filter[64];
static int64_t last_pts = AV_NOPTS_VALUE, last_key = AV_NOPTS_VALUE;
#define KEY_SECONDS 2
#ifdef _WIN32
static wchar_t *wide_path(const char *path) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    wchar_t *value = n > 0 ? malloc(n * sizeof(wchar_t)) : NULL;
    if (value) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, value, n);
    return value;
}
#endif

static void check(int result, const char *operation) {
    if (result < 0) {
        char text[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(result, text, sizeof(text));
        fprintf(stderr, "zsv: %s: %s\n", operation, text);
        exit(1);
    }
}
static void cleanup(void) {
    Track *tracks[] = { &video, &audio };
    for (int i = 0; i < 2; i++) {
        avcodec_free_context(&tracks[i]->dec);
        avcodec_free_context(&tracks[i]->enc);
        avfilter_graph_free(&tracks[i]->graph);
    }
    avformat_close_input(&input);
    if (output) { avio_closep(&output->pb); avformat_free_context(output); }
    /* Never leave a failed conversion disguised as a valid .zsv. */
    if (temporary[0]) {
#ifdef _WIN32
        wchar_t *path = wide_path(temporary);
        if (path) { DeleteFileW(path); free(path); }
#else
        remove(temporary);
#endif
    }
}
static void encode(Track *t, AVFrame *frame) {
    check(avcodec_send_frame(t->enc, frame), "send encoder frame");
    AVPacket *packet = av_packet_alloc();
    if (!packet) check(AVERROR(ENOMEM), "packet allocation");
    int result;
    while ((result = avcodec_receive_packet(t->enc, packet)) >= 0) {
        av_packet_rescale_ts(packet, t->enc->time_base, t->out->time_base);
        packet->stream_index = t->out->index;
        check(av_interleaved_write_frame(output, packet), "write ZSV packet");
        av_packet_unref(packet);
    }
    if (result != AVERROR(EAGAIN) && result != AVERROR_EOF) check(result, "receive encoder packet");
    av_packet_free(&packet);
}
static float clamp(float value) { return fmaxf(0, fminf(1, value)); }
static void red_only(AVFrame *f) {
    check(av_frame_make_writable(f), "writable RGB frame");
    for (int y = 0; y < f->height; y++) {
        unsigned char *row = f->data[0] + y * f->linesize[0];
        for (int x = 0; x < f->width; x++, row += 3) {
            float r = row[0], g = row[1], b = row[2];
            float hi = fmaxf(r, fmaxf(g, b)), lo = fminf(r, fminf(g, b));
            float delta = hi - lo;
            float hue = delta > 0 ? fabsf(60 * (g - b) / delta) : 360;
            float sat = hi > 0 ? delta / hi : 0;
            float mask = r == hi ? clamp((15 - hue) / 5) * clamp((sat - .35f) / .15f) : 0;
            float gray = .299f * r + .587f * g + .114f * b;
            row[0] = (unsigned char)(gray + mask * (r - gray));
            row[1] = (unsigned char)(gray + mask * (g - gray));
            row[2] = (unsigned char)(gray + mask * (b - gray));
        }
    }
}
/* Explicit BT.601 RGB-to-limited-range YUV420 conversion. This also avoids
 * target-specific swscale RGB chroma fast paths in cross-built binaries. */
static void rgb_to_yuv(const AVFrame *rgb, AVFrame *yuv) {
    for (int y = 0; y < rgb->height; y++) for (int x = 0; x < rgb->width; x++) {
        const uint8_t *p = rgb->data[0] + y * rgb->linesize[0] + x * 3;
        yuv->data[0][y * yuv->linesize[0] + x] =
            (uint8_t)(16 + (.257f * p[0] + .504f * p[1] + .098f * p[2]));
    }
    for (int y = 0; y < rgb->height; y += 2) for (int x = 0; x < rgb->width; x += 2) {
        float r = 0, g = 0, b = 0;
        for (int j = 0; j < 2; j++) for (int i = 0; i < 2; i++) {
            const uint8_t *p = rgb->data[0] + (y + j) * rgb->linesize[0] + (x + i) * 3;
            r += p[0] * .25f; g += p[1] * .25f; b += p[2] * .25f;
        }
        yuv->data[1][y / 2 * yuv->linesize[1] + x / 2] = (uint8_t)(128 - .148f * r - .291f * g + .439f * b + .5f);
        yuv->data[2][y / 2 * yuv->linesize[2] + x / 2] = (uint8_t)(128 + .439f * r - .368f * g - .071f * b + .5f);
    }
}
static void silence_until(int64_t video_pts) {
    if (audio.dec) return;
    while (av_compare_ts(silent_pts, audio.enc->time_base, video_pts, video.enc->time_base) < 0) {
        AVFrame *f = av_frame_alloc();
        if (!f) check(AVERROR(ENOMEM), "silence allocation");
        f->format = audio.enc->sample_fmt; f->sample_rate = audio.enc->sample_rate;
        f->nb_samples = audio.enc->frame_size; f->pts = silent_pts;
        check(av_channel_layout_copy(&f->ch_layout, &audio.enc->ch_layout), "silence layout");
        check(av_frame_get_buffer(f, 0), "silence buffer");
        check(av_samples_set_silence(f->data, 0, f->nb_samples, 2, f->format), "silence samples");
        encode(&audio, f); silent_pts += f->nb_samples; av_frame_free(&f);
    }
}
static void drain_filter(Track *t) {
    AVFrame *f = av_frame_alloc();
    if (!f) check(AVERROR(ENOMEM), "filter frame");
    int result;
    while ((result = av_buffersink_get_frame(t->sink, f)) >= 0) {
        f->pts = av_rescale_q(f->pts, av_buffersink_get_time_base(t->sink), t->enc->time_base);
        if (t->video) {
            /* Every picture keeps its own time. Only an unplayable one, shown
             * at the same instant as the one before, is left out. */
            if (f->pts < 0 || (last_pts != AV_NOPTS_VALUE && f->pts <= last_pts)) { av_frame_unref(f); continue; }
            last_pts = f->pts;
            /* A place to start from every two seconds, for quick seeking. */
            f->pict_type = AV_PICTURE_TYPE_NONE;
            if (last_key == AV_NOPTS_VALUE || av_compare_ts(f->pts - last_key, t->enc->time_base, KEY_SECONDS, (AVRational){1,1}) >= 0) {
                f->pict_type = AV_PICTURE_TYPE_I; last_key = f->pts;
            }
            if (mode == MODE_RED) {
                red_only(f);
                AVFrame *yuv = av_frame_alloc();
                if (!yuv) check(AVERROR(ENOMEM), "YUV frame");
                yuv->width = out_w; yuv->height = out_h; yuv->format = AV_PIX_FMT_YUV420P; yuv->pts = f->pts; yuv->pict_type = f->pict_type;
                check(av_frame_get_buffer(yuv, 32), "YUV buffer");
                rgb_to_yuv(f, yuv);
                encode(t, yuv); av_frame_free(&yuv);
            } else encode(t, f);
            silence_until(last_pts + 1);
        } else encode(t, f);
        av_frame_unref(f);
    }
    if (result != AVERROR(EAGAIN) && result != AVERROR_EOF) check(result, "filter output");
    av_frame_free(&f);
}
/* Decides the turn and the size from the shape the picture is meant to have. */
static void plan_video(const AVStream *s) {
    const AVCodecParameters *par = s->codecpar;
    AVRational sar = av_guess_sample_aspect_ratio(input, (AVStream *)s, NULL);
    double w = par->width, h = par->height, scale, theta = 0;
    const AVPacketSideData *side = av_packet_side_data_get(par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
    int turns;
    if (w <= 0 || h <= 0) check(AVERROR_INVALIDDATA, "video size");
    if (sar.num > 0 && sar.den > 0) w = w * sar.num / sar.den;
    /* Phones film sideways and say so in the file : obey that first. */
    if (side && side->size >= 9 * sizeof(int32_t)) theta = -av_display_rotation_get((const int32_t *)side->data);
    if (isnan(theta)) theta = 0;
    turns = ((int)lrint(theta / 90) % 4 + 4) % 4; /* clockwise quarters */
    if (turns & 1) { double x = w; w = h; h = x; }
    if (w > h && !keep_landscape) { double x = w; w = h; h = x; quarter = 1; turns = (turns + 1) % 4; }
    snprintf(rotate_filter, sizeof(rotate_filter), "%s", turns == 1 ? "transpose=clock," :
        turns == 2 ? "hflip,vflip," : turns == 3 ? "transpose=cclock," : "");
    /* The whole picture fits in the box. It is never cropped nor enlarged. */
    { double bw = w > h ? box_h : box_w, bh = w > h ? box_w : box_h;
      scale = fmin(1, fmin(bw / w, bh / h)); }
    out_w = FFMAX(2, (int)lrint(w * scale / 2) * 2);
    out_h = FFMAX(2, (int)lrint(h * scale / 2) * 2);
}
static void init_filter(Track *t, AVFrame *f) {
    char args[512], description[512], layout[128];
    t->graph = avfilter_graph_alloc();
    if (!t->graph) check(AVERROR(ENOMEM), "filter graph");
    if (t->video) {
        AVRational sar = f->sample_aspect_ratio.num ? f->sample_aspect_ratio : (AVRational){1,1};
        snprintf(args, sizeof(args), "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d",
            f->width, f->height, f->format, t->in->time_base.num, t->in->time_base.den, sar.num, sar.den);
        snprintf(description, sizeof(description), "%sscale=%d:%d:flags=lanczos+accurate_rnd:%s,setsar=1,format=%s",
            rotate_filter, out_w, out_h,
            mode == MODE_COLOR ? "out_color_matrix=bt601:out_range=tv" : "out_range=pc",
            mode == MODE_GRAY ? "gray" : mode == MODE_RED ? "rgb24" : "yuv420p");
    } else {
        check(av_channel_layout_describe(&f->ch_layout, layout, sizeof(layout)), "audio layout");
        snprintf(args, sizeof(args), "time_base=%d/%d:sample_rate=%d:sample_fmt=%s:channel_layout=%s",
            t->in->time_base.num, t->in->time_base.den, f->sample_rate, av_get_sample_fmt_name(f->format), layout);
        snprintf(description, sizeof(description),
            "aresample=44100:async=1:first_pts=0,aformat=sample_fmts=flt:channel_layouts=stereo,asetnsamples=n=%d:p=1",
            t->enc->frame_size);
    }
    check(avfilter_graph_create_filter(&t->source, avfilter_get_by_name(t->video ? "buffer" : "abuffer"),
        "in", args, NULL, t->graph), "input filter");
    check(avfilter_graph_create_filter(&t->sink, avfilter_get_by_name(t->video ? "buffersink" : "abuffersink"),
        "out", NULL, NULL, t->graph), "output filter");
    AVFilterInOut *in = avfilter_inout_alloc(), *out = avfilter_inout_alloc();
    if (!in || !out) check(AVERROR(ENOMEM), "filter endpoints");
    in->name = av_strdup("out"); in->filter_ctx = t->sink; in->pad_idx = 0;
    out->name = av_strdup("in"); out->filter_ctx = t->source; out->pad_idx = 0;
    check(avfilter_graph_parse_ptr(t->graph, description, &in, &out, NULL), "parse conversion filters");
    avfilter_inout_free(&in); avfilter_inout_free(&out);
    check(avfilter_graph_config(t->graph, NULL), "configure filters");
}
static void decode(Track *t, AVPacket *packet) {
    check(avcodec_send_packet(t->dec, packet), "send decoder packet");
    AVFrame *f = av_frame_alloc();
    if (!f) check(AVERROR(ENOMEM), "decoder frame");
    int result;
    while ((result = avcodec_receive_frame(t->dec, f)) >= 0) {
        f->pts = f->best_effort_timestamp;
        if (f->pts == AV_NOPTS_VALUE) check(AVERROR_INVALIDDATA, "input has no frame timestamps");
        f->pts -= av_rescale_q(origin, AV_TIME_BASE_Q, t->in->time_base);
        if (!t->graph) init_filter(t, f);
        check(av_buffersrc_add_frame_flags(t->source, f, AV_BUFFERSRC_FLAG_KEEP_REF), "feed filter");
        drain_filter(t); av_frame_unref(f);
    }
    if (result != AVERROR(EAGAIN) && result != AVERROR_EOF) check(result, "decode input");
    av_frame_free(&f);
}
static void open_track(Track *t, int index, int is_video) {
    t->video = is_video;
    if (index >= 0) {
        t->in = input->streams[index];
        const AVCodec *decoder = avcodec_find_decoder(t->in->codecpar->codec_id);
        if (!decoder) check(AVERROR_DECODER_NOT_FOUND, "unsupported input codec");
        t->dec = avcodec_alloc_context3(decoder);
        if (!t->dec) check(AVERROR(ENOMEM), "decoder allocation");
        check(avcodec_parameters_to_context(t->dec, t->in->codecpar), "input parameters");
        t->dec->pkt_timebase = t->in->time_base;
        t->dec->thread_count = 0;
        check(avcodec_open2(t->dec, decoder, NULL), "open decoder");
    }
    const AVCodec *encoder = avcodec_find_encoder_by_name(is_video ? "zsx_dct_video" : "zsx_mdct_audio");
    if (!encoder) check(AVERROR_ENCODER_NOT_FOUND, "FFmpeg lacks ZSV codecs");
    t->enc = avcodec_alloc_context3(encoder);
    if (!t->enc) check(AVERROR(ENOMEM), "encoder allocation");
    if (is_video) {
        AVRational rate = av_guess_frame_rate(input, t->in, NULL);
        plan_video(t->in);
        if (rate.num <= 0 || rate.den <= 0) rate = (AVRational){25,1};
        t->enc->width = out_w; t->enc->height = out_h;
        t->enc->pix_fmt = mode == MODE_GRAY ? AV_PIX_FMT_GRAY8 : AV_PIX_FMT_YUV420P;
        /* The clock of the source, so that no picture is moved, doubled or lost. */
        t->enc->time_base = t->in->time_base; t->enc->framerate = rate;
        t->enc->gop_size = INT_MAX; /* drain_filter places the key pictures */
        t->enc->sample_aspect_ratio = (AVRational){1,1};
        check(av_opt_set_int(t->enc->priv_data, "zsx_quality", quality, 0), "ZSV quality");
    } else {
        t->enc->sample_fmt = AV_SAMPLE_FMT_FLT; t->enc->sample_rate = 44100;
        t->enc->time_base = (AVRational){1,44100};
        av_channel_layout_default(&t->enc->ch_layout, 2);
        check(av_opt_set_double(t->enc->priv_data, "zsx_step", .016, 0), "ZSV audio quality");
    }
    if (output->oformat->flags & AVFMT_GLOBALHEADER) t->enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    check(avcodec_open2(t->enc, encoder, NULL), "open ZSV encoder");
    t->out = avformat_new_stream(output, NULL);
    if (!t->out) check(AVERROR(ENOMEM), "output stream");
    t->out->time_base = t->enc->time_base;
    check(avcodec_parameters_from_context(t->out->codecpar, t->enc), "output parameters");
}
static int run(int argc, char **argv) {
    char *paths[2] = { NULL, NULL };
    int help = 0, wrong = 0, given = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--help") || !strcmp(a, "-h")) help = 1;
        else if (!strcmp(a, "--red")) mode = MODE_RED;
        else if (!strcmp(a, "--color")) mode = MODE_COLOR;
        else if (!strcmp(a, "--landscape")) keep_landscape = 1;
        else if (!strcmp(a, "--quality") && i+1 < argc) {
            char *end; long v = strtol(argv[++i], &end, 10);
            if (*end || v < 1 || v > 100) wrong = 1; else quality = (int)v;
        } else if (!strcmp(a, "--size") && i+1 < argc) {
            char extra;
            if (sscanf(argv[++i], "%dx%d%c", &box_w, &box_h, &extra) != 2 || box_w < 16 || box_h < 16 ||
                box_w > 4096 || box_h > 4096) wrong = 1;
        } else if (a[0] == '-' && a[1]) wrong = 1;
        else if (given < 2) paths[given++] = argv[i];
        else wrong = 1;
    }
    if (help || wrong || given != 2) {
        fprintf(stderr, "zsv - black and white video converter for phones\n"
            "Usage: zsv.exe [options] INPUT OUTPUT.zsv\n"
            "  --quality N    1 to 100, default 60\n"
            "  --size WxH     portrait box to fit in, default 480x854\n"
            "  --landscape    do not turn wide videos a quarter\n"
            "  --red          keep vivid reds\n"
            "  --color        keep every color\n"
            "Wide videos are turned, never cropped. The frame rate is the one of the source.\n"
            "Existing outputs are never overwritten. FFmpeg libraries are built in.\n");
        return help && !wrong ? 0 : 2;
    }
    argv[1] = paths[0]; argv[2] = paths[1];
    if (avio_check(argv[2], AVIO_FLAG_READ) >= 0) { fprintf(stderr, "Output already exists.\n"); return 2; }
    if (strlen(argv[2]) + 6 >= sizeof(temporary)) return 2;
    snprintf(temporary, sizeof(temporary), "%s.part", argv[2]);
    if (avio_check(temporary, AVIO_FLAG_READ) >= 0) { temporary[0] = 0; fprintf(stderr, "Temporary output already exists.\n"); return 2; }
    atexit(cleanup);
    av_log_set_level(AV_LOG_WARNING);
    check(avformat_open_input(&input, argv[1], NULL, NULL), "open input");
    check(avformat_find_stream_info(input, NULL), "read input streams");
    int vi = av_find_best_stream(input, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    check(vi, "find video");
    int ai = av_find_best_stream(input, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (ai < 0 && ai != AVERROR_STREAM_NOT_FOUND) check(ai, "find audio decoder");
    origin = input->start_time == AV_NOPTS_VALUE ? 0 : input->start_time;
    check(avformat_alloc_output_context2(&output, NULL, "nut", temporary), "create ZSV container");
    open_track(&video, vi, 1); open_track(&audio, ai, 0);
    av_dict_set(&output->metadata, "zsv_profile", "2", 0);
    /* zsv_turn : the player may turn the picture back on a wide screen. */
    av_dict_set(&output->metadata, "zsv_turn", quarter ? "1" : "0", 0);
    av_dict_set_int(&output->metadata, "zsv_key_seconds", KEY_SECONDS, 0);
    if (input->duration > 0) av_dict_set_int(&output->metadata, "zsv_duration_ms", input->duration / 1000, 0);
    check(avio_open(&output->pb, temporary, AVIO_FLAG_WRITE), "open output");
    check(avformat_write_header(output, NULL), "write header");
    AVPacket *packet = av_packet_alloc();
    if (!packet) check(AVERROR(ENOMEM), "input packet");
    int result;
    while ((result = av_read_frame(input, packet)) >= 0) {
        if (packet->stream_index == vi) decode(&video, packet);
        else if (packet->stream_index == ai) decode(&audio, packet);
        av_packet_unref(packet);
    }
    if (result != AVERROR_EOF) check(result, "read input");
    av_packet_free(&packet);
    decode(&video, NULL);
    if (!video.graph) check(AVERROR_INVALIDDATA, "input contains no video frames");
    check(av_buffersrc_add_frame_flags(video.source, NULL, 0), "flush video filter"); drain_filter(&video);
    if (audio.dec) {
        decode(&audio, NULL);
        if (!audio.graph) check(AVERROR_INVALIDDATA, "input contains no audio frames");
        check(av_buffersrc_add_frame_flags(audio.source, NULL, 0), "flush audio filter"); drain_filter(&audio);
    }
    encode(&video, NULL); encode(&audio, NULL);
    check(av_write_trailer(output), "finish ZSV");
    check(avio_closep(&output->pb), "close output");
#ifdef _WIN32
    wchar_t *from = wide_path(temporary), *to = wide_path(argv[2]);
    if (!from || !to || !MoveFileW(from, to)) check(AVERROR(EIO), "rename output");
    free(from); free(to);
#else
    if (rename(temporary, argv[2])) check(AVERROR(errno), "rename output");
#endif
    temporary[0] = 0;
    fprintf(stderr, "Created %s (%dx%d%s)\n", argv[2], out_w, out_h, quarter ? ", turned a quarter" : "");
    return 0;
}
#ifdef _WIN32
int wmain(int argc, wchar_t **wide) {
    char **argv = calloc((size_t)argc + 1, sizeof(*argv));
    if (!argv) return 1;
    for (int i = 0; i < argc; i++) {
        int size = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, NULL, 0, NULL, NULL);
        if (!size || !(argv[i] = malloc(size))) return 1;
        WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, argv[i], size, NULL, NULL);
    }
    int result = run(argc, argv);
    for (int i = 0; i < argc; i++) free(argv[i]);
    free(argv); return result;
}
#else
int main(int argc, char **argv) { return run(argc, argv); }
#endif
