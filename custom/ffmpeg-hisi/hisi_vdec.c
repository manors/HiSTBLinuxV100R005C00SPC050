/*
 * HiSilicon Hi3798MV300 VDEC hardware video decoder for FFmpeg 4.3
 * Supports H.264 (h264_hisi) and HEVC/H.265 (hevc_hisi) via HI_MPI_VDEC.
 */

#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include "libavutil/common.h"
#include "libavutil/imgutils.h"
#include "libavutil/internal.h"
#include "libavutil/opt.h"
#include "avcodec.h"
#include "decode.h"
#include "internal.h"

#include "hi_type.h"
#include "hi_common.h"
#include "hi_mpi_vdec.h"

typedef struct HisiVdecContext {
    AVClass *class;
    HI_HANDLE hVdec;
    HI_HANDLE hPort;
    int initialized;
    int eos_sent;
    int low_delay;
    int64_t last_pts;
} HisiVdecContext;

static int hisi_vdec_send_buf(AVCodecContext *avctx, const uint8_t *data,
                              int size, int64_t pts, int end_of_frame)
{
    HisiVdecContext *ctx = avctx->priv_data;
    int offset = 0;

    while (offset < size) {
        VDEC_ES_BUF_S es;
        int chunk = size - offset;
        HI_S32 ret;
        int retries = 0;

        if (chunk > 256 * 1024)
            chunk = 256 * 1024;

        while (retries < 50) {
            ret = HI_MPI_VDEC_ChanGetBuffer(ctx->hVdec, (HI_U32)chunk, &es);
            if (ret == HI_SUCCESS)
                break;
            usleep(2000);
            retries++;
        }
        if (ret != HI_SUCCESS)
            return AVERROR(EAGAIN);

        memcpy(es.pu8Addr, data + offset, (size_t)chunk);
        es.u32BufSize = (HI_U32)chunk;
        es.u64Pts = (pts != AV_NOPTS_VALUE) ? (HI_U64)pts : (HI_U64)-1;
        es.bEndOfFrame = (end_of_frame && (offset + chunk == size)) ? HI_TRUE : HI_FALSE;
        es.bDiscontinuous = HI_FALSE;

        ret = HI_MPI_VDEC_ChanPutBuffer(ctx->hVdec, &es);
        if (ret != HI_SUCCESS)
            return AVERROR_EXTERNAL;

        offset += chunk;
    }
    return 0;
}

static av_cold int hisi_vdec_init(AVCodecContext *avctx)
{
    HisiVdecContext *ctx = avctx->priv_data;
    HI_UNF_AVPLAY_OPEN_OPT_S openOpt;
    HI_UNF_VCODEC_ATTR_S attr;
    HI_DRV_VPSS_PORT_CFG_S portCfg;
    HI_S32 ret;

    ctx->hVdec = HI_INVALID_HANDLE;
    ctx->hPort = HI_INVALID_HANDLE;
    ctx->low_delay = (avctx->flags & AV_CODEC_FLAG_LOW_DELAY) ? 1 : 0;

    HI_SYS_Init();
    ret = HI_MPI_VDEC_Init();
    if (ret != HI_SUCCESS) {
        av_log(avctx, AV_LOG_ERROR, "HI_MPI_VDEC_Init failed: 0x%x\n", ret);
        return AVERROR_EXTERNAL;
    }

    memset(&openOpt, 0, sizeof(openOpt));
    openOpt.enDecType = HI_UNF_VCODEC_DEC_TYPE_NORMAL;
    openOpt.enCapLevel = (avctx->width > 1920 || avctx->height > 1088)
                         ? HI_UNF_VCODEC_CAP_LEVEL_4096x2160
                         : HI_UNF_VCODEC_CAP_LEVEL_FULLHD;
    openOpt.enProtocolLevel = HI_UNF_VCODEC_PRTCL_LEVEL_H264;

    ret = HI_MPI_VDEC_AllocChan(&ctx->hVdec, &openOpt);
    if (ret != HI_SUCCESS) {
        av_log(avctx, AV_LOG_ERROR, "HI_MPI_VDEC_AllocChan failed: 0x%x\n", ret);
        return AVERROR_EXTERNAL;
    }

    memset(&attr, 0, sizeof(attr));
    HI_MPI_VDEC_GetChanAttr(ctx->hVdec, &attr);
    attr.enType = (avctx->codec_id == AV_CODEC_ID_HEVC)
                  ? HI_UNF_VCODEC_TYPE_HEVC
                  : HI_UNF_VCODEC_TYPE_H264;
    attr.enMode = HI_UNF_VCODEC_MODE_NORMAL;
    attr.u32ErrCover = 100;
    attr.u32Priority = 15;
    ret = HI_MPI_VDEC_SetChanAttr(ctx->hVdec, &attr);
    if (ret != HI_SUCCESS) {
        av_log(avctx, AV_LOG_ERROR, "HI_MPI_VDEC_SetChanAttr failed: 0x%x\n", ret);
        goto fail;
    }

    ret = HI_MPI_VDEC_ChanBufferInit(ctx->hVdec, 4 * 1024 * 1024, HI_INVALID_HANDLE);
    if (ret != HI_SUCCESS) {
        av_log(avctx, AV_LOG_ERROR, "HI_MPI_VDEC_ChanBufferInit failed: 0x%x\n", ret);
        goto fail;
    }

    ret = HI_MPI_VDEC_CreatePort(ctx->hVdec, &ctx->hPort, VDEC_PORT_STR);
    if (ret != HI_SUCCESS) {
        av_log(avctx, AV_LOG_ERROR, "HI_MPI_VDEC_CreatePort failed: 0x%x\n", ret);
        goto fail;
    }

    HI_MPI_VDEC_SetPortType(ctx->hVdec, ctx->hPort, VDEC_PORT_TYPE_MASTER);
    HI_MPI_VDEC_GetPortAttr(ctx->hVdec, ctx->hPort, &portCfg);
    portCfg.eFormat = HI_DRV_PIX_FMT_NV12;
    portCfg.s32OutputWidth = 0;
    portCfg.s32OutputHeight = 0;
    portCfg.bInterlaced = HI_FALSE;
    HI_MPI_VDEC_SetPortAttr(ctx->hVdec, ctx->hPort, &portCfg);

    ret = HI_MPI_VDEC_EnablePort(ctx->hVdec, ctx->hPort);
    if (ret != HI_SUCCESS) {
        av_log(avctx, AV_LOG_ERROR, "HI_MPI_VDEC_EnablePort failed: 0x%x\n", ret);
        goto fail;
    }

    if (ctx->low_delay) {
        HI_UNF_AVPLAY_LOW_DELAY_ATTR_S ld = { HI_TRUE };
        HI_MPI_VDEC_SetLowDelay(ctx->hVdec, &ld);
    }

    ret = HI_MPI_VDEC_ChanStart(ctx->hVdec);
    if (ret != HI_SUCCESS) {
        av_log(avctx, AV_LOG_ERROR, "HI_MPI_VDEC_ChanStart failed: 0x%x\n", ret);
        goto fail;
    }

    avctx->pix_fmt = AV_PIX_FMT_NV12;
    ctx->initialized = 1;

    if (avctx->extradata_size >= 4 &&
        avctx->extradata[0] == 0 && avctx->extradata[1] == 0 &&
        (avctx->extradata[2] == 1 ||
         (avctx->extradata[2] == 0 && avctx->extradata[3] == 1))) {
        hisi_vdec_send_buf(avctx, avctx->extradata, avctx->extradata_size,
                           AV_NOPTS_VALUE, 0);
    }

    return 0;

fail:
    if (ctx->hPort != HI_INVALID_HANDLE)
        HI_MPI_VDEC_DestroyPort(ctx->hVdec, ctx->hPort);
    if (ctx->hVdec != HI_INVALID_HANDLE) {
        HI_MPI_VDEC_ChanBufferDeInit(ctx->hVdec);
        HI_MPI_VDEC_FreeChan(ctx->hVdec);
    }
    return AVERROR_EXTERNAL;
}

static av_cold int hisi_vdec_close(AVCodecContext *avctx)
{
    HisiVdecContext *ctx = avctx->priv_data;

    if (ctx->initialized) {
        HI_MPI_VDEC_ChanStop(ctx->hVdec);
        if (ctx->hPort != HI_INVALID_HANDLE) {
            HI_MPI_VDEC_DisablePort(ctx->hVdec, ctx->hPort);
            HI_MPI_VDEC_DestroyPort(ctx->hVdec, ctx->hPort);
        }
        HI_MPI_VDEC_ChanBufferDeInit(ctx->hVdec);
        HI_MPI_VDEC_FreeChan(ctx->hVdec);
        ctx->initialized = 0;
    }
    return 0;
}

static void hisi_vdec_flush(AVCodecContext *avctx)
{
    HisiVdecContext *ctx = avctx->priv_data;
    if (ctx->initialized) {
        HI_MPI_VDEC_ChanStop(ctx->hVdec);
        HI_MPI_VDEC_ResetChan(ctx->hVdec);
        HI_MPI_VDEC_ChanStart(ctx->hVdec);
        ctx->eos_sent = 0;
    }
}

static int copy_vdec_frame_to_avframe(AVCodecContext *avctx,
                                      HI_DRV_VIDEO_FRAME_S *f,
                                      AVFrame *frame)
{
    HI_U32 phyY = f->stBufAddr[0].u32PhyAddr_Y;
    HI_U32 phyC = f->stBufAddr[0].u32PhyAddr_C;
    HI_U32 strideY = f->stBufAddr[0].u32Stride_Y;
    HI_U32 strideC = f->stBufAddr[0].u32Stride_C;
    uint8_t *y_map = NULL;
    uint8_t *c_map = NULL;
    uint8_t *c_ptr = NULL;
    int w = (int)f->u32Width;
    int h = (int)f->u32Height;
    int ret, row;

    if (w <= 0 || h <= 0)
        return AVERROR_INVALIDDATA;

    if (avctx->width != w || avctx->height != h || avctx->pix_fmt != AV_PIX_FMT_NV12) {
        ret = ff_set_dimensions(avctx, w, h);
        if (ret < 0)
            return ret;
        avctx->pix_fmt = AV_PIX_FMT_NV12;
    }

    ret = ff_get_buffer(avctx, frame, 0);
    if (ret < 0)
        return ret;

    y_map = (uint8_t *)HI_MMZ_Map(phyY, 1);
    if (!y_map)
        return AVERROR_EXTERNAL;

    if (phyC >= phyY && (phyC - phyY) < (strideY * ((HI_U32)h + 128u))) {
        c_ptr = y_map + (phyC - phyY);
    } else {
        c_map = (uint8_t *)HI_MMZ_Map(phyC, 1);
        if (!c_map) {
            HI_MMZ_Unmap(phyY);
            return AVERROR_EXTERNAL;
        }
        c_ptr = c_map;
    }

    for (row = 0; row < h; row++) {
        memcpy(frame->data[0] + row * frame->linesize[0],
               y_map + (size_t)row * strideY, (size_t)w);
    }
    for (row = 0; row < h / 2; row++) {
        memcpy(frame->data[1] + row * frame->linesize[1],
               c_ptr + (size_t)row * strideC, (size_t)w);
    }

    if (c_map)
        HI_MMZ_Unmap(phyC);
    HI_MMZ_Unmap(phyY);

    if (f->s64OmxPts != -1)
        frame->pts = f->s64OmxPts;
    else if (f->u32Pts != (HI_U32)-1)
        frame->pts = (int64_t)f->u32Pts;
    else
        frame->pts = AV_NOPTS_VALUE;

    frame->format = AV_PIX_FMT_NV12;
    frame->width = w;
    frame->height = h;
    return 0;
}

static int hisi_vdec_receive_frame(AVCodecContext *avctx, AVFrame *frame)
{
    HisiVdecContext *ctx = avctx->priv_data;
    HI_DRV_VIDEO_FRAME_PACKAGE_S frmPack;
    AVPacket pkt = { 0 };
    int drain_tries = 0;

    while (1) {
        memset(&frmPack, 0, sizeof(frmPack));
        if (HI_MPI_VDEC_ReceiveFrame(ctx->hVdec, &frmPack, 0) == HI_SUCCESS &&
            frmPack.u32FrmNum > 0) {
            HI_DRV_VIDEO_FRAME_S *f = &frmPack.stFrame[0].stFrameVideo;
            int ret = copy_vdec_frame_to_avframe(avctx, f, frame);
            HI_MPI_VDEC_ReleaseFrame(ctx->hPort, f);
            return ret;
        }

        if (!ctx->eos_sent) {
            int ret = ff_decode_get_packet(avctx, &pkt);
            if (ret == AVERROR_EOF) {
                ctx->eos_sent = 1;
                HI_MPI_VDEC_SetEosFlag(ctx->hVdec);
                continue;
            }
            if (ret == AVERROR(EAGAIN)) {
                if (ctx->low_delay) {
                    usleep(1000);
                    memset(&frmPack, 0, sizeof(frmPack));
                    if (HI_MPI_VDEC_ReceiveFrame(ctx->hVdec, &frmPack, 0) == HI_SUCCESS &&
                        frmPack.u32FrmNum > 0) {
                        HI_DRV_VIDEO_FRAME_S *f = &frmPack.stFrame[0].stFrameVideo;
                        int r2 = copy_vdec_frame_to_avframe(avctx, f, frame);
                        HI_MPI_VDEC_ReleaseFrame(ctx->hPort, f);
                        return r2;
                    }
                }
                return AVERROR(EAGAIN);
            }
            if (ret < 0)
                return ret;

            ret = hisi_vdec_send_buf(avctx, pkt.data, pkt.size, pkt.pts, 1);
            av_packet_unref(&pkt);
            if (ret < 0)
                return ret;
        } else {
            if (++drain_tries > 30)
                return AVERROR_EOF;
            usleep(2000);
        }
    }
}

#if CONFIG_H264_HISI_DECODER
static const AVClass h264_hisi_class = {
    .class_name = "h264_hisi",
    .item_name  = av_default_item_name,
    .version    = LIBAVUTIL_VERSION_INT,
};

AVCodec ff_h264_hisi_decoder = {
    .name           = "h264_hisi",
    .long_name      = NULL_IF_CONFIG_SMALL("HiSilicon VDEC H.264 hardware decoder"),
    .type           = AVMEDIA_TYPE_VIDEO,
    .id             = AV_CODEC_ID_H264,
    .priv_data_size = sizeof(HisiVdecContext),
    .init           = hisi_vdec_init,
    .close          = hisi_vdec_close,
    .receive_frame  = hisi_vdec_receive_frame,
    .flush          = hisi_vdec_flush,
    .capabilities   = AV_CODEC_CAP_DELAY | AV_CODEC_CAP_AVOID_PROBING,
    .caps_internal  = FF_CODEC_CAP_SETS_PKT_DTS,
    .bsfs           = "h264_mp4toannexb",
    .priv_class     = &h264_hisi_class,
    .pix_fmts       = (const enum AVPixelFormat[]) { AV_PIX_FMT_NV12, AV_PIX_FMT_NONE },
};
#endif

#if CONFIG_HEVC_HISI_DECODER
static const AVClass hevc_hisi_class = {
    .class_name = "hevc_hisi",
    .item_name  = av_default_item_name,
    .version    = LIBAVUTIL_VERSION_INT,
};

AVCodec ff_hevc_hisi_decoder = {
    .name           = "hevc_hisi",
    .long_name      = NULL_IF_CONFIG_SMALL("HiSilicon VDEC HEVC hardware decoder"),
    .type           = AVMEDIA_TYPE_VIDEO,
    .id             = AV_CODEC_ID_HEVC,
    .priv_data_size = sizeof(HisiVdecContext),
    .init           = hisi_vdec_init,
    .close          = hisi_vdec_close,
    .receive_frame  = hisi_vdec_receive_frame,
    .flush          = hisi_vdec_flush,
    .capabilities   = AV_CODEC_CAP_DELAY | AV_CODEC_CAP_AVOID_PROBING,
    .caps_internal  = FF_CODEC_CAP_SETS_PKT_DTS,
    .bsfs           = "hevc_mp4toannexb",
    .priv_class     = &hevc_hisi_class,
    .pix_fmts       = (const enum AVPixelFormat[]) { AV_PIX_FMT_NV12, AV_PIX_FMT_NONE },
};
#endif
