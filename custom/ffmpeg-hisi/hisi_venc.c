/*
 * HiSilicon Hi3798MV300 VENC hardware H.264 encoder for FFmpeg 4.3
 * Uses HI_UNF_VENC_* (venc_v2.0) with cached MMZ input buffers.
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "libavutil/common.h"
#include "libavutil/internal.h"
#include "libavutil/opt.h"
#include "avcodec.h"
#include "internal.h"

#include "hi_type.h"
#include "hi_common.h"
#include "hi_unf_venc.h"

#define HISI_VENC_IN_BUFS 4
#define HISI_VENC_PTS_Q   16

typedef struct VencInBuf {
    HI_U32 phys;
    uint8_t *virt;
    HI_U32 size;
    int in_use;
} VencInBuf;

typedef struct HisiVencContext {
    AVClass *class;
    HI_HANDLE hVenc;
    int initialized;
    VencInBuf bufs[HISI_VENC_IN_BUFS];
    int next_buf;
    uint32_t frame_idx;
    int64_t pts_q[HISI_VENC_PTS_Q];
    int pts_head;
    int pts_tail;
    int quick_encode;
} HisiVencContext;

static void pts_push(HisiVencContext *ctx, int64_t pts)
{
    ctx->pts_q[ctx->pts_tail] = pts;
    ctx->pts_tail = (ctx->pts_tail + 1) % HISI_VENC_PTS_Q;
    if (ctx->pts_tail == ctx->pts_head)
        ctx->pts_head = (ctx->pts_head + 1) % HISI_VENC_PTS_Q;
}

static int64_t pts_pop(HisiVencContext *ctx)
{
    int64_t pts;
    if (ctx->pts_head == ctx->pts_tail)
        return AV_NOPTS_VALUE;
    pts = ctx->pts_q[ctx->pts_head];
    ctx->pts_head = (ctx->pts_head + 1) % HISI_VENC_PTS_Q;
    return pts;
}

static void reclaim_dequeued_frames(HisiVencContext *ctx)
{
    HI_UNF_VIDEO_FRAME_INFO_S frm;
    int i;
    while (HI_UNF_VENC_DequeueFrame(ctx->hVenc, &frm) == HI_SUCCESS) {
        HI_U32 addr = frm.stVideoFrameAddr[0].u32YAddr;
        for (i = 0; i < HISI_VENC_IN_BUFS; i++) {
            if (ctx->bufs[i].phys == addr) {
                ctx->bufs[i].in_use = 0;
                break;
            }
        }
    }
}

static VencInBuf *acquire_in_buf(HisiVencContext *ctx)
{
    int retry, i;
    for (retry = 0; retry < 100; retry++) {
        reclaim_dequeued_frames(ctx);
        for (i = 0; i < HISI_VENC_IN_BUFS; i++) {
            int idx = (ctx->next_buf + i) % HISI_VENC_IN_BUFS;
            if (!ctx->bufs[idx].in_use) {
                ctx->next_buf = (idx + 1) % HISI_VENC_IN_BUFS;
                return &ctx->bufs[idx];
            }
        }
        usleep(2000);
    }
    return NULL;
}

static av_cold int hisi_venc_init(AVCodecContext *avctx)
{
    HisiVencContext *ctx = avctx->priv_data;
    HI_UNF_VENC_CHN_ATTR_S attr;
    HI_S32 ret;
    HI_U32 w = (HI_U32)((avctx->width + 3) & ~3);
    HI_U32 h = (HI_U32)((avctx->height + 3) & ~3);
    HI_U32 y_stride = (w + 15u) & ~15u;
    HI_U32 buf_size = y_stride * h * 3u / 2u;
    int fps = 30, i;

    ctx->hVenc = HI_INVALID_HANDLE;

    if (w > 1920 || h > 1088) {
        av_log(avctx, AV_LOG_ERROR, "Resolution %ux%u exceeds 1080p VENC limit\n", w, h);
        return AVERROR(EINVAL);
    }

    if (avctx->framerate.num > 0 && avctx->framerate.den > 0)
        fps = (int)av_q2d(avctx->framerate);
    else if (avctx->time_base.num > 0 && avctx->time_base.den > 0)
        fps = avctx->time_base.den / avctx->time_base.num;
    if (fps < 1) fps = 1;
    if (fps > 60) fps = 60;

    HI_SYS_Init();
    ret = HI_UNF_VENC_Init();
    if (ret != HI_SUCCESS) {
        av_log(avctx, AV_LOG_ERROR, "HI_UNF_VENC_Init failed: 0x%x\n", ret);
        return AVERROR_EXTERNAL;
    }

    memset(&attr, 0, sizeof(attr));
    HI_UNF_VENC_GetDefaultAttr(&attr);
    attr.enVencType = HI_UNF_VCODEC_TYPE_H264;
    if (w <= 720 && h <= 576)
        attr.enCapLevel = HI_UNF_VCODEC_CAP_LEVEL_D1;
    else if (w <= 1280 && h <= 720)
        attr.enCapLevel = HI_UNF_VCODEC_CAP_LEVEL_720P;
    else
        attr.enCapLevel = HI_UNF_VCODEC_CAP_LEVEL_FULLHD;

    if (avctx->profile == FF_PROFILE_H264_BASELINE ||
        avctx->profile == FF_PROFILE_H264_CONSTRAINED_BASELINE)
        attr.enVencProfile = HI_UNF_H264_PROFILE_BASELINE;
    else if (avctx->profile == FF_PROFILE_H264_MAIN)
        attr.enVencProfile = HI_UNF_H264_PROFILE_MAIN;
    else
        attr.enVencProfile = HI_UNF_H264_PROFILE_HIGH;

    attr.u32Width = w;
    attr.u32Height = h;
    attr.u32StrmBufSize = FFMAX(w * h * 2u, 1024u * 1024u);
    attr.u32TargetBitRate = (avctx->bit_rate > 0) ? (HI_U32)avctx->bit_rate : 4000000u;
    attr.u32InputFrmRate = (HI_U32)fps;
    attr.u32TargetFrmRate = (HI_U32)fps;
    attr.u32Gop = (avctx->gop_size > 0) ? (HI_U32)avctx->gop_size : (HI_U32)fps;
    if (avctx->qmin > 0 && avctx->qmin <= 51)
        attr.u32MinQp = (HI_U32)avctx->qmin;
    if (avctx->qmax > 0 && avctx->qmax <= 51 && avctx->qmax >= (int)attr.u32MinQp)
        attr.u32MaxQp = (HI_U32)avctx->qmax;
    attr.bQuickEncode = ctx->quick_encode ? HI_TRUE : HI_FALSE;

    ret = HI_UNF_VENC_Create(&ctx->hVenc, &attr);
    if (ret != HI_SUCCESS) {
        av_log(avctx, AV_LOG_ERROR, "HI_UNF_VENC_Create failed: 0x%x\n", ret);
        return AVERROR_EXTERNAL;
    }

    for (i = 0; i < HISI_VENC_IN_BUFS; i++) {
        HI_VOID *p = HI_MMZ_New(buf_size, 16, NULL, "hisi_venc_in");
        if (!p)
            goto fail;
        ctx->bufs[i].phys = (HI_U32)(uintptr_t)p;
        ctx->bufs[i].virt = (uint8_t *)HI_MMZ_Map(ctx->bufs[i].phys, 1);
        ctx->bufs[i].size = buf_size;
        ctx->bufs[i].in_use = 0;
        if (!ctx->bufs[i].virt)
            goto fail;
    }

    ret = HI_UNF_VENC_Start(ctx->hVenc);
    if (ret != HI_SUCCESS) {
        av_log(avctx, AV_LOG_ERROR, "HI_UNF_VENC_Start failed: 0x%x\n", ret);
        goto fail;
    }

    ctx->initialized = 1;
    return 0;

fail:
    for (i = 0; i < HISI_VENC_IN_BUFS; i++) {
        if (ctx->bufs[i].virt)
            HI_MMZ_Unmap(ctx->bufs[i].phys);
        if (ctx->bufs[i].phys)
            HI_MMZ_Delete(ctx->bufs[i].phys);
        ctx->bufs[i].phys = 0;
        ctx->bufs[i].virt = NULL;
    }
    if (ctx->hVenc != HI_INVALID_HANDLE) {
        HI_UNF_VENC_Destroy(ctx->hVenc);
        ctx->hVenc = HI_INVALID_HANDLE;
    }
    return AVERROR_EXTERNAL;
}

static av_cold int hisi_venc_close(AVCodecContext *avctx)
{
    HisiVencContext *ctx = avctx->priv_data;
    int i;

    if (ctx->initialized) {
        HI_UNF_VENC_Stop(ctx->hVenc);
        reclaim_dequeued_frames(ctx);
        HI_UNF_VENC_Destroy(ctx->hVenc);
        ctx->hVenc = HI_INVALID_HANDLE;
        ctx->initialized = 0;
    }
    for (i = 0; i < HISI_VENC_IN_BUFS; i++) {
        if (ctx->bufs[i].virt)
            HI_MMZ_Unmap(ctx->bufs[i].phys);
        if (ctx->bufs[i].phys)
            HI_MMZ_Delete(ctx->bufs[i].phys);
        ctx->bufs[i].phys = 0;
        ctx->bufs[i].virt = NULL;
    }
    return 0;
}

static int hisi_venc_encode2(AVCodecContext *avctx, AVPacket *avpkt,
                             const AVFrame *frame, int *got_packet)
{
    HisiVencContext *ctx = avctx->priv_data;
    HI_UNF_VENC_STREAM_S strm;
    uint8_t *out_buf = NULL;
    int out_len = 0, out_cap = 0;
    int is_key = 0;
    int timeout_ms;
    HI_S32 ret;

    *got_packet = 0;

    if (frame) {
        VencInBuf *buf = acquire_in_buf(ctx);
        HI_UNF_VIDEO_FRAME_INFO_S vfrm;
        int w = avctx->width;
        int h = avctx->height;
        int y_stride = (w + 15) & ~15;
        int y_bytes = y_stride * h;
        int row;

        if (!buf)
            return AVERROR(EAGAIN);

        for (row = 0; row < h; row++) {
            memcpy(buf->virt + row * y_stride,
                   frame->data[0] + row * frame->linesize[0], (size_t)w);
        }

        memset(&vfrm, 0, sizeof(vfrm));
        vfrm.u32FrameIndex = ctx->frame_idx++;
        vfrm.u32Width = (HI_U32)w;
        vfrm.u32Height = (HI_U32)h;
        vfrm.u32DisplayWidth = (HI_U32)w;
        vfrm.u32DisplayHeight = (HI_U32)h;
        vfrm.bProgressive = HI_TRUE;
        vfrm.enFieldMode = HI_UNF_VIDEO_FIELD_ALL;
        vfrm.u32Pts = (frame->pts != AV_NOPTS_VALUE) ? (HI_U32)frame->pts : vfrm.u32FrameIndex;
        vfrm.u32SrcPts = vfrm.u32Pts;

        vfrm.stVideoFrameAddr[0].u32YAddr = buf->phys;
        vfrm.stVideoFrameAddr[0].u32YStride = (HI_U32)y_stride;

        if (frame->format == AV_PIX_FMT_NV12 || frame->format == AV_PIX_FMT_NV21) {
            for (row = 0; row < h / 2; row++) {
                memcpy(buf->virt + y_bytes + row * y_stride,
                       frame->data[1] + row * frame->linesize[1], (size_t)w);
            }
            vfrm.stVideoFrameAddr[0].u32CAddr = buf->phys + (HI_U32)y_bytes;
            vfrm.stVideoFrameAddr[0].u32CStride = (HI_U32)y_stride;
            vfrm.enVideoFormat = (frame->format == AV_PIX_FMT_NV12)
                                 ? HI_UNF_FORMAT_YUV_SEMIPLANAR_420_UV
                                 : HI_UNF_FORMAT_YUV_SEMIPLANAR_420;
        } else {
            int uv_stride = ((w / 2) + 15) & ~15;
            int u_bytes = uv_stride * (h / 2);
            for (row = 0; row < h / 2; row++) {
                memcpy(buf->virt + y_bytes + row * uv_stride,
                       frame->data[1] + row * frame->linesize[1], (size_t)(w / 2));
                memcpy(buf->virt + y_bytes + u_bytes + row * uv_stride,
                       frame->data[2] + row * frame->linesize[2], (size_t)(w / 2));
            }
            vfrm.stVideoFrameAddr[0].u32CAddr = buf->phys + (HI_U32)y_bytes;
            vfrm.stVideoFrameAddr[0].u32CStride = (HI_U32)uv_stride;
            vfrm.stVideoFrameAddr[0].u32CrAddr = buf->phys + (HI_U32)(y_bytes + u_bytes);
            vfrm.stVideoFrameAddr[0].u32CrStride = (HI_U32)uv_stride;
            vfrm.enVideoFormat = HI_UNF_FORMAT_YUV_PLANAR_420;
        }

        HI_MMZ_Flush(buf->phys);
        if (frame->pict_type == AV_PICTURE_TYPE_I)
            HI_UNF_VENC_RequestIFrame(ctx->hVenc);

        buf->in_use = 1;
        ret = HI_UNF_VENC_QueueFrame(ctx->hVenc, &vfrm);
        if (ret != HI_SUCCESS) {
            buf->in_use = 0;
            av_log(avctx, AV_LOG_ERROR, "HI_UNF_VENC_QueueFrame failed: 0x%x\n", ret);
            return AVERROR_EXTERNAL;
        }
        pts_push(ctx, frame->pts);
    }

    timeout_ms = frame ? 100 : 10;
    while (1) {
        memset(&strm, 0, sizeof(strm));
        ret = HI_UNF_VENC_AcquireStream(ctx->hVenc, &strm, (HI_U32)timeout_ms);
        if (ret != HI_SUCCESS)
            break;

        if (strm.u32SlcLen > 0 && strm.pu8Addr) {
            if (out_len + (int)strm.u32SlcLen > out_cap) {
                int new_cap = FFMAX(out_cap * 2, out_len + (int)strm.u32SlcLen + 4096);
                uint8_t *nb = av_realloc(out_buf, (size_t)new_cap);
                if (!nb) {
                    HI_UNF_VENC_ReleaseStream(ctx->hVenc, &strm);
                    av_free(out_buf);
                    return AVERROR(ENOMEM);
                }
                out_buf = nb;
                out_cap = new_cap;
            }
            memcpy(out_buf + out_len, strm.pu8Addr, strm.u32SlcLen);
            out_len += (int)strm.u32SlcLen;
        }

        if (strm.enDataType.enH264EType == HI_UNF_H264E_NALU_ISLICE ||
            strm.enDataType.enH264EType == HI_UNF_H264E_NALU_SPS)
            is_key = 1;

        HI_UNF_VENC_ReleaseStream(ctx->hVenc, &strm);
        if (strm.bFrameEnd)
            break;
        timeout_ms = 50;
    }

    reclaim_dequeued_frames(ctx);

    if (out_len > 0) {
        ret = ff_alloc_packet2(avctx, avpkt, out_len, out_len);
        if (ret < 0) {
            av_free(out_buf);
            return ret;
        }
        memcpy(avpkt->data, out_buf, (size_t)out_len);
        av_free(out_buf);
        avpkt->pts = pts_pop(ctx);
        avpkt->dts = avpkt->pts;
        if (is_key)
            avpkt->flags |= AV_PKT_FLAG_KEY;
        *got_packet = 1;
    } else {
        av_free(out_buf);
    }

    return 0;
}

#define OFFSET(x) offsetof(HisiVencContext, x)
#define VE AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_ENCODING_PARAM
static const AVOption hisi_venc_options[] = {
    { "quick_encode", "Enable HiSilicon VENC quick encode mode",
      OFFSET(quick_encode), AV_OPT_TYPE_BOOL, { .i64 = 0 }, 0, 1, VE },
    { NULL }
};

static const AVClass h264_hisi_enc_class = {
    .class_name = "h264_hisi_encoder",
    .item_name  = av_default_item_name,
    .option     = hisi_venc_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

AVCodec ff_h264_hisi_encoder = {
    .name           = "h264_hisi",
    .long_name      = NULL_IF_CONFIG_SMALL("HiSilicon VENC H.264 hardware encoder"),
    .type           = AVMEDIA_TYPE_VIDEO,
    .id             = AV_CODEC_ID_H264,
    .priv_data_size = sizeof(HisiVencContext),
    .init           = hisi_venc_init,
    .close          = hisi_venc_close,
    .encode2        = hisi_venc_encode2,
    .capabilities   = AV_CODEC_CAP_DELAY,
    .priv_class     = &h264_hisi_enc_class,
    .pix_fmts       = (const enum AVPixelFormat[]) {
        AV_PIX_FMT_NV12,
        AV_PIX_FMT_NV21,
        AV_PIX_FMT_YUV420P,
        AV_PIX_FMT_NONE
    },
};
