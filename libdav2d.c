/*
 * Copyright (c) 2026 Antigravity / mpv-ac4 project
 * Based on libdav1d.c:
 * Copyright (c) 2018 Ronald S. Bultje <rsbultje gmail com>
 * Copyright (c) 2018 James Almer <jamrial gmail com>
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include <dav2d/dav2d.h>

#include "libavutil/avassert.h"
#include "libavutil/mastering_display_metadata.h"
#include "libavutil/imgutils.h"
#include "libavutil/opt.h"

#include "avcodec.h"
#include "bytestream.h"
#include "codec_internal.h"
#include "decode.h"
#include "dovi_rpu.h"
#include "internal.h"
#include "itut35.h"

#define DAV2D_MAX_THREADS 256

typedef struct Libdav2dContext {
    AVClass *class;
    Dav2dContext *c;
    AVBufferPool *pool;
    DOVIContext dovi;
    int pool_size;

    Dav2dData data;
    int max_frame_delay;
    int apply_grain;
    int operating_point;
    int all_layers;
    int draining_started;
    int64_t last_pts;
    int64_t last_duration;
} Libdav2dContext;

static const enum AVPixelFormat pix_fmt[][3] = {
    [DAV2D_PIXEL_LAYOUT_I400] = { AV_PIX_FMT_GRAY8,   AV_PIX_FMT_GRAY10,    AV_PIX_FMT_GRAY12 },
    [DAV2D_PIXEL_LAYOUT_I420] = { AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUV420P10, AV_PIX_FMT_YUV420P12 },
    [DAV2D_PIXEL_LAYOUT_I422] = { AV_PIX_FMT_YUV422P, AV_PIX_FMT_YUV422P10, AV_PIX_FMT_YUV422P12 },
    [DAV2D_PIXEL_LAYOUT_I444] = { AV_PIX_FMT_YUV444P, AV_PIX_FMT_YUV444P10, AV_PIX_FMT_YUV444P12 },
};

static const enum AVPixelFormat pix_fmt_rgb[3] = {
    AV_PIX_FMT_GBRP, AV_PIX_FMT_GBRP10, AV_PIX_FMT_GBRP12,
};

static const AVRational sar_table[] = {
    [DAV2D_SAR_1_1]    = {   1,  1 },
    [DAV2D_SAR_12_11]  = {  12, 11 },
    [DAV2D_SAR_10_11]  = {  10, 11 },
    [DAV2D_SAR_16_11]  = {  16, 11 },
    [DAV2D_SAR_40_33]  = {  40, 33 },
    [DAV2D_SAR_24_11]  = {  24, 11 },
    [DAV2D_SAR_20_11]  = {  20, 11 },
    [DAV2D_SAR_32_11]  = {  32, 11 },
    [DAV2D_SAR_80_33]  = {  80, 33 },
    [DAV2D_SAR_18_11]  = {  18, 11 },
    [DAV2D_SAR_15_11]  = {  15, 11 },
    [DAV2D_SAR_64_33]  = {  64, 33 },
    [DAV2D_SAR_160_99] = { 160, 99 },
    [DAV2D_SAR_4_3]    = {   4,  3 },
    [DAV2D_SAR_3_2]    = {   3,  2 },
    [DAV2D_SAR_2_1]    = {   2,  1 },
};

static void libdav2d_log_callback(void *opaque, const char *fmt, va_list vl)
{
    AVCodecContext *c = opaque;

    av_vlog(c, AV_LOG_ERROR, fmt, vl);
}

static int libdav2d_picture_allocator(Dav2dPicture *p, void *cookie)
{
    Libdav2dContext *dav2d = cookie;
    enum AVPixelFormat format = pix_fmt[p->p.layout][p->seq_hdr->hbd];
    int ret, linesize[4], h = FFALIGN(p->p.h, 128), w = FFALIGN(p->p.w, 128);
    uint8_t *aligned_ptr, *data[4];
    AVBufferRef *buf;

    ret = av_image_get_buffer_size(format, w, h, DAV2D_PICTURE_ALIGNMENT);
    if (ret < 0)
        return ret;

    if (ret != dav2d->pool_size) {
        av_buffer_pool_uninit(&dav2d->pool);
        dav2d->pool = av_buffer_pool_init(ret + DAV2D_PICTURE_ALIGNMENT * 2, NULL);
        if (!dav2d->pool) {
            dav2d->pool_size = 0;
            return AVERROR(ENOMEM);
        }
        dav2d->pool_size = ret;
    }
    buf = av_buffer_pool_get(dav2d->pool);
    if (!buf)
        return AVERROR(ENOMEM);

    aligned_ptr = (uint8_t *)FFALIGN((uintptr_t)buf->data, DAV2D_PICTURE_ALIGNMENT);
    ret = av_image_fill_arrays(data, linesize, aligned_ptr, format, w, h,
                               DAV2D_PICTURE_ALIGNMENT);
    if (ret < 0) {
        av_buffer_unref(&buf);
        return ret;
    }

    p->data[0] = data[0];
    p->data[1] = data[1];
    p->data[2] = data[2];
    p->stride[0] = linesize[0];
    p->stride[1] = linesize[1];
    p->allocator_data = buf;

    return 0;
}

static void libdav2d_picture_release(Dav2dPicture *p, void *cookie)
{
    AVBufferRef *buf = p->allocator_data;

    av_buffer_unref(&buf);
}

static void libdav2d_init_params(AVCodecContext *c, const Dav2dSequenceHeader *seq,
                                 const Dav2dContentInterpretation *ci)
{
    c->profile = seq->profile;
    c->level = seq->level;

    if (ci) {
        if (ci->chroma_sample_position_present) {
            switch (ci->chr[0]) {
            case DAV2D_CHR_LEFT:
                c->chroma_sample_location = AVCHROMA_LOC_LEFT;
                break;
            case DAV2D_CHR_CENTER:
                c->chroma_sample_location = AVCHROMA_LOC_CENTER;
                break;
            case DAV2D_CHR_TOPLEFT:
                c->chroma_sample_location = AVCHROMA_LOC_TOPLEFT;
                break;
            case DAV2D_CHR_TOP:
                c->chroma_sample_location = AVCHROMA_LOC_TOP;
                break;
            case DAV2D_CHR_BOTTOMLEFT:
                c->chroma_sample_location = AVCHROMA_LOC_BOTTOMLEFT;
                break;
            case DAV2D_CHR_BOTTOM:
                c->chroma_sample_location = AVCHROMA_LOC_BOTTOM;
                break;
            default:
                break;
            }
        }
        if (ci->color_description_present) {
            c->colorspace      = (enum AVColorSpace) ci->color.mtrx;
            c->color_primaries = (enum AVColorPrimaries) ci->color.pri;
            c->color_trc       = (enum AVColorTransferCharacteristic) ci->color.trc;
            c->color_range     = ci->color.range ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
        }
        if (ci->timing_info_present && ci->timing.num_units_in_display_tick && ci->timing.time_scale) {
            int64_t den = ci->timing.num_units_in_display_tick;
            if (ci->timing.equal_elemental_interval && ci->timing.num_ticks_per_elemental_duration)
                den *= ci->timing.num_ticks_per_elemental_duration;
            av_reduce(&c->framerate.num, &c->framerate.den,
                      ci->timing.time_scale, den, INT_MAX);
        }
    }

    if (seq->layout == DAV2D_PIXEL_LAYOUT_I444 && c->colorspace == AVCOL_SPC_RGB)
        c->pix_fmt = pix_fmt_rgb[seq->hbd];
    else
        c->pix_fmt = pix_fmt[seq->layout][seq->hbd];
}

static av_cold int libdav2d_parse_extradata(AVCodecContext *c)
{
    Dav2dSequenceHeader seq;
    size_t offset = 0;
    int res;

    if (!c->extradata || c->extradata_size <= 0)
        return 0;

    if (c->extradata[0] & 0x80) {
        int version = c->extradata[0] & 0x7F;

        if (version != 1 || c->extradata_size < 4) {
            int explode = !!(c->err_recognition & AV_EF_EXPLODE);
            av_log(c, explode ? AV_LOG_ERROR : AV_LOG_WARNING,
                   "Error decoding extradata\n");
            return explode ? AVERROR_INVALIDDATA : 0;
        }

        if (c->extradata_size == 4)
            return 0;

        offset = 4;
    }

    res = dav2d_parse_sequence_header(&seq, c->extradata + offset,
                                      c->extradata_size  - offset);
    if (res < 0)
        return 0;

    libdav2d_init_params(c, &seq, NULL);
    res = ff_set_dimensions(c, seq.max_width, seq.max_height);
    if (res < 0)
        return res;

    return 0;
}

static av_cold int libdav2d_init(AVCodecContext *c)
{
    Libdav2dContext *dav2d = c->priv_data;
    Dav2dSettings s;
    int threads = c->thread_count;
    const AVPacketSideData *sd;
    int res;

    av_log(c, AV_LOG_VERBOSE, "libdav2d %s\n", dav2d_version());

    dav2d_default_settings(&s);
    s.logger.cookie = c;
    s.logger.callback = libdav2d_log_callback;
    s.allocator.cookie = dav2d;
    s.allocator.alloc_picture_callback = libdav2d_picture_allocator;
    s.allocator.release_picture_callback = libdav2d_picture_release;
    s.frame_size_limit = c->max_pixels;
    s.apply_grain = (dav2d->apply_grain >= 0) ? dav2d->apply_grain : 1;

    s.all_layers = dav2d->all_layers;
    if (dav2d->operating_point >= 0)
        s.operating_point = dav2d->operating_point;
    s.strict_std_compliance = c->strict_std_compliance > 0;

    s.n_threads = FFMIN(threads, DAV2D_MAX_THREADS);
    if (dav2d->max_frame_delay > 0 && (c->flags & AV_CODEC_FLAG_LOW_DELAY))
        av_log(c, AV_LOG_WARNING, "Low delay mode requested, forcing max_frame_delay 1\n");
    s.max_frame_delay = (c->flags & AV_CODEC_FLAG_LOW_DELAY) ? 1 : dav2d->max_frame_delay;
    av_log(c, AV_LOG_DEBUG, "Using %d threads, %d max_frame_delay\n",
           s.n_threads, s.max_frame_delay);

    if (c->skip_frame >= AVDISCARD_NONKEY)
        s.decode_frame_type = DAV2D_DECODEFRAMETYPE_KEY;
    else if (c->skip_frame >= AVDISCARD_NONINTRA)
        s.decode_frame_type = DAV2D_DECODEFRAMETYPE_INTRA;
    else if (c->skip_frame >= AVDISCARD_NONREF)
        s.decode_frame_type = DAV2D_DECODEFRAMETYPE_REFERENCE;

    res = libdav2d_parse_extradata(c);
    if (res < 0)
        return res;

    res = dav2d_open(&dav2d->c, &s);
    if (res < 0)
        return AVERROR(ENOMEM);

    res = dav2d_get_frame_delay(&s);
    if (res < 0)
        return AVERROR_EXTERNAL;

    c->delay = res > 1 ? res : 0;

    dav2d->dovi.logctx = c;
    dav2d->last_pts = AV_NOPTS_VALUE;
    dav2d->last_duration = 1;
    dav2d->dovi.cfg.dv_profile = 10;
    sd = ff_get_coded_side_data(c, AV_PKT_DATA_DOVI_CONF);
    if (sd && sd->size >= sizeof(dav2d->dovi.cfg))
        dav2d->dovi.cfg = *(AVDOVIDecoderConfigurationRecord *) sd->data;
    return 0;
}

static void libdav2d_flush(AVCodecContext *c)
{
    Libdav2dContext *dav2d = c->priv_data;

    dav2d_data_unref(&dav2d->data);
    dav2d_flush(dav2d->c);
    dav2d->draining_started = 0;
    dav2d->last_pts = AV_NOPTS_VALUE;
    dav2d->last_duration = 1;
}

static void libdav2d_data_free(const uint8_t *data, void *opaque)
{
    AVBufferRef *buf = opaque;

    av_buffer_unref(&buf);
}

static void libdav2d_user_data_free(const uint8_t *data, void *opaque)
{
    AVPacket *pkt = opaque;
    av_assert0(data == opaque);
    av_packet_free(&pkt);
}

static int libdav2d_receive_frame_internal(AVCodecContext *c, Dav2dPicture *p)
{
    Libdav2dContext *dav2d = c->priv_data;
    Dav2dData *data = &dav2d->data;
    int res;

    if (!data->sz && !dav2d->draining_started) {
        AVPacket *pkt = av_packet_alloc();

        if (!pkt)
            return AVERROR(ENOMEM);

        res = ff_decode_get_packet(c, pkt);
        if (res < 0 && res != AVERROR_EOF) {
            av_packet_free(&pkt);
            return res;
        }

        if (pkt->size) {
            res = dav2d_data_wrap(data, pkt->data, pkt->size,
                                  libdav2d_data_free, pkt->buf);
            if (res < 0) {
                av_packet_free(&pkt);
                return res;
            }

            pkt->buf = NULL;

            res = dav2d_data_wrap_user_data(data, (const uint8_t *)pkt,
                                            libdav2d_user_data_free, pkt);
            if (res < 0) {
                av_packet_free(&pkt);
                dav2d_data_unref(data);
                return res;
            }
            pkt = NULL;
        } else {
            av_packet_free(&pkt);
            if (res >= 0)
                return AVERROR(EAGAIN);
        }
    }

    if (data->sz) {
        res = dav2d_send_data(dav2d->c, data);
        if (res < 0) {
            if (res == AVERROR(EINVAL))
                res = AVERROR_INVALIDDATA;
            if (res != AVERROR(EAGAIN)) {
                dav2d_data_unref(data);
                return res;
            }
        }
    } else if (c->internal->draining && !dav2d->draining_started) {
        res = dav2d_send_data(dav2d->c, NULL);
        if (res == 0 || res == DAV2D_EOF)
            dav2d->draining_started = 1;
        else if (res < 0 && res != AVERROR(EAGAIN))
            return res == AVERROR(EINVAL) ? AVERROR_INVALIDDATA : res;
    }

    res = dav2d_get_picture(dav2d->c, p);
    if (res < 0) {
        if (res == DAV2D_EOF) {
            res = AVERROR_EOF;
        } else if (res == AVERROR(EINVAL)) {
            dav2d_data_unref(data);
            res = AVERROR_INVALIDDATA;
        } else if (res == AVERROR(EAGAIN)) {
            res = c->internal->draining ? AVERROR_EOF : 1;
        }
    }

    return res;
}

static int parse_itut_t35_metadata(Libdav2dContext *dav2d, Dav2dPicture *p,
                                   const Dav2dITUTT35 *itut_t35, AVCodecContext *c,
                                   AVFrame *frame)
{
    FFITUTT35 itut35 = { .country_code = itut_t35->country_code };
    FFITUTT35Aux aux = { .dovi = &dav2d->dovi };
    int res;

    res = ff_itut_t35_parse_buffer(&itut35, itut_t35->payload, itut_t35->payload_size,
                                   FF_ITUT_T35_FLAG_COUNTRY_CODE);
    if (res <= 0)
        return res;

    res = ff_itut_t35_parse_payload_to_frame(&itut35, &aux, c, frame);
    if (res < 0)
        return res;

    return 0;
}

static int libdav2d_receive_frame(AVCodecContext *c, AVFrame *frame)
{
    Libdav2dContext *dav2d = c->priv_data;
    Dav2dPicture pic = { 0 }, *p = &pic;
    const AVPacket *pkt;
    enum Dav2dEventFlags event_flags = 0;
    int res;

    do {
        res = libdav2d_receive_frame_internal(c, p);
    } while (res > 0);

    if (res < 0)
        return res;

    av_assert0(p->data[0] && p->allocator_data);

    frame->buf[0] = av_buffer_ref(p->allocator_data);
    if (!frame->buf[0]) {
        dav2d_picture_unref(p);
        return AVERROR(ENOMEM);
    }

    frame->data[0] = p->data[0];
    frame->data[1] = p->data[1];
    frame->data[2] = p->data[2];
    frame->linesize[0] = p->stride[0];
    frame->linesize[1] = p->stride[1];
    frame->linesize[2] = p->stride[1];

    dav2d_get_event_flags(dav2d->c, &event_flags);
    if (c->pix_fmt == AV_PIX_FMT_NONE || event_flags & DAV2D_EVENT_FLAG_NEW_SEQUENCE)
        libdav2d_init_params(c, p->seq_hdr, p->ci);

    res = ff_decode_frame_props(c, frame);
    if (res < 0)
        goto fail;

    frame->width = p->p.w;
    frame->height = p->p.h;
    if (c->width != p->p.w || c->height != p->p.h) {
        res = ff_set_dimensions(c, p->p.w, p->p.h);
        if (res < 0)
            goto fail;
    }

    if (p->ci && p->ci->aspect_ratio_info_present) {
        if (p->ci->sar.type == DAV2D_SAR_EXPLICIT && p->ci->sar.w && p->ci->sar.h) {
            av_reduce(&frame->sample_aspect_ratio.num,
                      &frame->sample_aspect_ratio.den,
                      p->ci->sar.w, p->ci->sar.h, INT_MAX);
        } else if (p->ci->sar.type > DAV2D_SAR_UNKNOWN &&
                   p->ci->sar.type < FF_ARRAY_ELEMS(sar_table)) {
            frame->sample_aspect_ratio = sar_table[p->ci->sar.type];
        }
        ff_set_sar(c, frame->sample_aspect_ratio);
    }

    pkt = (const AVPacket *)p->m.user_data.data;
    if (pkt) {
        res = ff_decode_frame_props_from_pkt(c, frame, pkt);
        if (res < 0)
            goto fail;
        // Match the timestamp and packet metadata to the input packet. Some
        // AV2 streams carry packet timestamps in coding order, while dav2d
        // returns pictures in display order. Keep timestamps monotonic for
        // the decoded frame stream when the packet timestamp is repeated or
        // missing, instead of returning AV_NOPTS_VALUE to the caller.
        if (frame->pts == AV_NOPTS_VALUE ||
            (dav2d->last_pts != AV_NOPTS_VALUE && frame->pts <= dav2d->last_pts)) {
            int64_t step = frame->duration > 0 ? frame->duration : dav2d->last_duration;
            if (step <= 0)
                step = 1;
            frame->pts = dav2d->last_pts == AV_NOPTS_VALUE ? 0 : dav2d->last_pts + step;
        }
        dav2d->last_pts = frame->pts;
        if (frame->duration > 0)
            dav2d->last_duration = frame->duration;
        frame->pkt_dts = frame->pts;
    }

    if (p->frame_hdr->frame_type == DAV2D_FRAME_TYPE_KEY)
        frame->flags |= AV_FRAME_FLAG_KEY;
    else
        frame->flags &= ~AV_FRAME_FLAG_KEY;

    switch (p->frame_hdr->frame_type) {
    case DAV2D_FRAME_TYPE_KEY:
    case DAV2D_FRAME_TYPE_INTRA:
        frame->pict_type = AV_PICTURE_TYPE_I;
        break;
    case DAV2D_FRAME_TYPE_INTER:
        frame->pict_type = AV_PICTURE_TYPE_P;
        break;
    case DAV2D_FRAME_TYPE_SWITCH:
        frame->pict_type = AV_PICTURE_TYPE_SP;
        break;
    default:
        res = AVERROR_INVALIDDATA;
        goto fail;
    }

    if (p->mastering_display) {
        AVMasteringDisplayMetadata *mastering;

        res = ff_decode_mastering_display_new(c, frame, &mastering);
        if (res < 0)
            goto fail;

        if (mastering) {
            for (int i = 0; i < 3; i++) {
                mastering->display_primaries[i][0] = av_make_q(p->mastering_display->primaries[i][0], 1 << 16);
                mastering->display_primaries[i][1] = av_make_q(p->mastering_display->primaries[i][1], 1 << 16);
            }
            mastering->white_point[0] = av_make_q(p->mastering_display->white_point[0], 1 << 16);
            mastering->white_point[1] = av_make_q(p->mastering_display->white_point[1], 1 << 16);

            mastering->max_luminance = av_make_q(p->mastering_display->max_luminance, 1 << 8);
            mastering->min_luminance = av_make_q(p->mastering_display->min_luminance, 1 << 14);

            mastering->has_primaries = 1;
            mastering->has_luminance = 1;
        }
    }
    if (p->content_light) {
        AVContentLightMetadata *light;

        res = ff_decode_content_light_new(c, frame, &light);
        if (res < 0)
            goto fail;

        if (light) {
            light->MaxCLL = p->content_light->max_content_light_level;
            light->MaxFALL = p->content_light->max_frame_average_light_level;
        }
    }
    if (p->itut_t35) {
        for (size_t i = 0; i < p->n_itut_t35; i++) {
            const Dav2dITUTT35 *itut_t35 = &p->itut_t35[i];
            res = parse_itut_t35_metadata(dav2d, p, itut_t35, c, frame);
            if (res < 0)
                goto fail;
        }
    }

    res = ff_attach_decode_data(c, frame);
    if (res < 0)
        goto fail;

    res = 0;
fail:
    dav2d_picture_unref(p);
    if (res < 0)
        av_frame_unref(frame);
    return res;
}

static av_cold int libdav2d_close(AVCodecContext *c)
{
    Libdav2dContext *dav2d = c->priv_data;

    av_buffer_pool_uninit(&dav2d->pool);
    ff_dovi_ctx_unref(&dav2d->dovi);
    dav2d_data_unref(&dav2d->data);
    dav2d_close(&dav2d->c);

    return 0;
}

#define OFFSET(x) offsetof(Libdav2dContext, x)
#define VD AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_DECODING_PARAM
static const AVOption libdav2d_options[] = {
    { "max_frame_delay", "Max frame delay", OFFSET(max_frame_delay), AV_OPT_TYPE_INT, { .i64 = 0 }, 0, DAV2D_MAX_THREADS, VD },
    { "filmgrain", "Apply Film Grain", OFFSET(apply_grain), AV_OPT_TYPE_BOOL, { .i64 = -1 }, -1, 1, VD | AV_OPT_FLAG_DEPRECATED },
    { "oppoint",  "Select an operating point of the scalable bitstream", OFFSET(operating_point), AV_OPT_TYPE_INT, { .i64 = -1 }, -1, 31, VD },
    { "alllayers", "Output all spatial layers", OFFSET(all_layers), AV_OPT_TYPE_BOOL, { .i64 = 0 }, 0, 1, VD },
    { NULL }
};

static const AVClass libdav2d_class = {
    .class_name = "libdav2d decoder",
    .item_name  = av_default_item_name,
    .option     = libdav2d_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFCodec ff_libdav2d_decoder = {
    .p.name         = "libdav2d",
    CODEC_LONG_NAME("dav2d AV2 decoder by VideoLAN"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_AV2,
    .priv_data_size = sizeof(Libdav2dContext),
    .init           = libdav2d_init,
    .close          = libdav2d_close,
    .flush          = libdav2d_flush,
    FF_CODEC_RECEIVE_FRAME_CB(libdav2d_receive_frame),
    .p.capabilities = AV_CODEC_CAP_DELAY | AV_CODEC_CAP_OTHER_THREADS,
    .caps_internal  = FF_CODEC_CAP_SETS_FRAME_PROPS |
                      FF_CODEC_CAP_AUTO_THREADS |
                      FF_CODEC_CAP_INIT_CLEANUP,
    .p.priv_class   = &libdav2d_class,
    .p.wrapper_name = "libdav2d",
};
