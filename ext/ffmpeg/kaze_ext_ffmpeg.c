/* kaze_ext_ffmpeg.c -- optional system libav* bridge (Plan 36 E4b).
 * Never vendored. If KAZE_HAVE_FFMPEG is unset, every call fails closed with
 * E_EXT_FFMPEG_UNAVAILABLE. */
#include "kaze_ext_ffmpeg.h"
#include "kaze_ext_abi.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef KAZE_HAVE_FFMPEG
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#endif

#define KZ_FF_MAX_BYTES (64u * 1024u * 1024u)

static kz_kir_ext_fn g_prev = NULL;

#ifdef KAZE_HAVE_FFMPEG
static int ff_open(const char *path, AVFormatContext **fmt)
{
    if (path == NULL || path[0] == 0) return 0;
    if (avformat_open_input(fmt, path, NULL, NULL) < 0 || *fmt == NULL) return 0;
    if (avformat_find_stream_info(*fmt, NULL) < 0) {
        avformat_close_input(fmt);
        return 0;
    }
    return 1;
}

static int ff_first_stream(AVFormatContext *fmt, enum AVMediaType type)
{
    unsigned i;
    for (i = 0; i < fmt->nb_streams; i++) {
        if (fmt->streams[i]->codecpar && fmt->streams[i]->codecpar->codec_type == type)
            return (int)i;
    }
    return -1;
}
#endif

static int ffmpeg_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (name == NULL || strncmp(name, "ffmpeg_", 7) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("media");
    if (!kz_ext_cap_granted("memory") && !kz_ext_cap_granted("fs"))
        kz_ext_require_cap("memory");

    if (strcmp(name, "ffmpeg_available") == 0) {
#ifdef KAZE_HAVE_FFMPEG
        *out = kz_kir_bool(1);
#else
        *out = kz_kir_bool(0);
#endif
        return 1;
    }
#ifdef KAZE_HAVE_FFMPEG
    if (strcmp(name, "ffmpeg_probe") == 0 && nargs >= 1) {
        const char *path = kz_kir_as_cstr(args[0]);
        AVFormatContext *fmt = NULL;
        const char *keys[3] = { "ok", "streams", "duration_ms" };
        KzKirVal vals[3];
        if (!ff_open(path, &fmt)) {
            kz_ext_recover(path && path[0] ? "E_EXT_FFMPEG_OPEN" : "E_EXT_FFMPEG_PATH");
            *out = KZ_KIR_TAG_UNIT;
            return 1;
        }
        vals[0] = kz_kir_bool(1);
        vals[1] = kz_kir_i64((int64_t)fmt->nb_streams);
        vals[2] = kz_kir_i64(fmt->duration > 0 ? (int64_t)(fmt->duration / 1000) : 0);
        avformat_close_input(&fmt);
        *out = kz_kir_record_new("FfmpegProbe", 3, keys, vals);
        return 1;
    }
    if (strcmp(name, "ffmpeg_extract_frame") == 0 && nargs >= 1) {
        const char *path = kz_kir_as_cstr(args[0]);
        AVFormatContext *fmt = NULL;
        AVCodecContext *ctx = NULL;
        const AVCodec *codec;
        AVPacket *pkt = NULL;
        AVFrame *frame = NULL, *rgb = NULL;
        struct SwsContext *sws = NULL;
        int idx, w, h;
        unsigned char *pix = NULL;
        size_t bytes;
        const char *keys[4] = { "width", "height", "channels", "pixels" };
        KzKirVal vals[4];
        if (!ff_open(path, &fmt)) {
            kz_ext_recover("E_EXT_FFMPEG_OPEN");
            *out = KZ_KIR_TAG_UNIT;
            return 1;
        }
        idx = ff_first_stream(fmt, AVMEDIA_TYPE_VIDEO);
        if (idx < 0) {
            avformat_close_input(&fmt);
            kz_ext_recover("E_EXT_FFMPEG_STREAM");
            *out = KZ_KIR_TAG_UNIT;
            return 1;
        }
        codec = avcodec_find_decoder(fmt->streams[idx]->codecpar->codec_id);
        ctx = codec ? avcodec_alloc_context3(codec) : NULL;
        if (!ctx || avcodec_parameters_to_context(ctx, fmt->streams[idx]->codecpar) < 0 ||
            avcodec_open2(ctx, codec, NULL) < 0) {
            if (ctx) avcodec_free_context(&ctx);
            avformat_close_input(&fmt);
            kz_ext_recover("E_EXT_FFMPEG_DECODE");
            *out = KZ_KIR_TAG_UNIT;
            return 1;
        }
        w = ctx->width;
        h = ctx->height;
        if (w <= 0 || h <= 0 || w > 8192 || h > 8192 ||
            (size_t)w * (size_t)h > KZ_FF_MAX_BYTES / 3u) {
            avcodec_free_context(&ctx);
            avformat_close_input(&fmt);
            kz_ext_recover("E_EXT_MEDIA_LIMIT");
            *out = KZ_KIR_TAG_UNIT;
            return 1;
        }
        pkt = av_packet_alloc();
        frame = av_frame_alloc();
        rgb = av_frame_alloc();
        bytes = (size_t)w * (size_t)h * 3u;
        pix = (unsigned char *)malloc(bytes);
        if (!pkt || !frame || !rgb || !pix) {
            free(pix); av_frame_free(&rgb); av_frame_free(&frame); av_packet_free(&pkt);
            avcodec_free_context(&ctx); avformat_close_input(&fmt);
            kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
            *out = KZ_KIR_TAG_UNIT;
            return 1;
        }
        rgb->format = AV_PIX_FMT_RGB24;
        rgb->width = w;
        rgb->height = h;
        av_image_fill_arrays(rgb->data, rgb->linesize, pix, AV_PIX_FMT_RGB24, w, h, 1);
        while (av_read_frame(fmt, pkt) >= 0) {
            if (pkt->stream_index == idx && avcodec_send_packet(ctx, pkt) == 0 &&
                avcodec_receive_frame(ctx, frame) == 0) {
                sws = sws_getContext(w, h, ctx->pix_fmt, w, h, AV_PIX_FMT_RGB24,
                                     SWS_BILINEAR, NULL, NULL, NULL);
                if (sws) sws_scale(sws, (const uint8_t *const *)frame->data, frame->linesize,
                                   0, h, rgb->data, rgb->linesize);
                av_packet_unref(pkt);
                break;
            }
            av_packet_unref(pkt);
        }
        vals[0] = kz_kir_i64(w);
        vals[1] = kz_kir_i64(h);
        vals[2] = kz_kir_i64(3);
        {
            KzKirVal vec = kz_kir_vec_new((int64_t)bytes);
            size_t i;
            for (i = 0; i < bytes; i++) kz_kir_vec_push(vec, kz_kir_i64(pix[i]));
            vals[3] = vec;
        }
        *out = kz_kir_record_new("MediaImage", 4, keys, vals);
        if (sws) sws_freeContext(sws);
        free(pix);
        av_frame_free(&rgb);
        av_frame_free(&frame);
        av_packet_free(&pkt);
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
        return 1;
    }
    if (strcmp(name, "ffmpeg_extract_audio") == 0 && nargs >= 2) {
        const char *path = kz_kir_as_cstr(args[0]);
        int64_t max_bytes = kz_kir_as_i64(args[1]);
        AVFormatContext *fmt = NULL;
        AVCodecContext *ctx = NULL;
        const AVCodec *codec;
        AVPacket *pkt = NULL;
        AVFrame *frame = NULL;
        int idx;
        KzKirVal vec;
        int64_t got = 0;
        if (max_bytes <= 0 || (uint64_t)max_bytes > KZ_FF_MAX_BYTES) {
            kz_ext_recover("E_EXT_MEDIA_LIMIT");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        if (!ff_open(path, &fmt)) {
            kz_ext_recover("E_EXT_FFMPEG_OPEN");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        idx = ff_first_stream(fmt, AVMEDIA_TYPE_AUDIO);
        if (idx < 0) {
            avformat_close_input(&fmt);
            kz_ext_recover("E_EXT_FFMPEG_STREAM");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        codec = avcodec_find_decoder(fmt->streams[idx]->codecpar->codec_id);
        ctx = codec ? avcodec_alloc_context3(codec) : NULL;
        if (!ctx || avcodec_parameters_to_context(ctx, fmt->streams[idx]->codecpar) < 0 ||
            avcodec_open2(ctx, codec, NULL) < 0) {
            if (ctx) avcodec_free_context(&ctx);
            avformat_close_input(&fmt);
            kz_ext_recover("E_EXT_FFMPEG_DECODE");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        pkt = av_packet_alloc();
        frame = av_frame_alloc();
        vec = kz_kir_vec_new(0);
        while (pkt && frame && av_read_frame(fmt, pkt) >= 0) {
            if (pkt->stream_index == idx && avcodec_send_packet(ctx, pkt) == 0) {
                while (avcodec_receive_frame(ctx, frame) == 0) {
                    int ch = frame->ch_layout.nb_channels > 0 ? frame->ch_layout.nb_channels : 1;
                    int s, c;
                    for (s = 0; s < frame->nb_samples; s++) {
                        for (c = 0; c < ch; c++) {
                            int16_t sample = 0;
                            if (frame->format == AV_SAMPLE_FMT_S16 || frame->format == AV_SAMPLE_FMT_S16P) {
                                const int16_t *p = (const int16_t *)frame->data[frame->format == AV_SAMPLE_FMT_S16P ? c : 0];
                                sample = frame->format == AV_SAMPLE_FMT_S16P ? p[s] : p[s * ch + c];
                            } else if (frame->format == AV_SAMPLE_FMT_FLT || frame->format == AV_SAMPLE_FMT_FLTP) {
                                const float *p = (const float *)frame->data[frame->format == AV_SAMPLE_FMT_FLTP ? c : 0];
                                float f = frame->format == AV_SAMPLE_FMT_FLTP ? p[s] : p[s * ch + c];
                                if (f > 1.f) f = 1.f;
                                if (f < -1.f) f = -1.f;
                                sample = (int16_t)(f * 32767.f);
                            }
                            if (got + 2 > max_bytes) {
                                av_packet_unref(pkt);
                                av_frame_free(&frame); av_packet_free(&pkt);
                                avcodec_free_context(&ctx); avformat_close_input(&fmt);
                                kz_ext_recover("E_EXT_MEDIA_LIMIT");
                                *out = vec;
                                return 1;
                            }
                            kz_kir_vec_push(vec, kz_kir_i64(sample & 255));
                            kz_kir_vec_push(vec, kz_kir_i64((sample >> 8) & 255));
                            got += 2;
                        }
                    }
                }
            }
            av_packet_unref(pkt);
        }
        *out = vec;
        av_frame_free(&frame);
        av_packet_free(&pkt);
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
        return 1;
    }
#else
    (void)nargs; (void)args;
#endif
    kz_ext_recover("E_EXT_FFMPEG_UNAVAILABLE");
    *out = KZ_KIR_TAG_UNIT;
    return 1;
}

void kz_ext_register_ffmpeg(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "ffmpeg";
    d.required_cap = "media";
    d.dispatch = ffmpeg_dispatch;
    d.shutdown = NULL;
    kz_ext_register(&d);
}
