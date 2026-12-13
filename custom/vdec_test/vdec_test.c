#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "hi_type.h"
#include "hi_common.h"
#include "hi_mpi_vdec.h"

int main(int argc, char **argv)
{
    HI_S32 ret;
    HI_HANDLE hVdec = HI_INVALID_HANDLE;
    HI_HANDLE hPort = HI_INVALID_HANDLE;
    HI_UNF_AVPLAY_OPEN_OPT_S openOpt;
    HI_UNF_VCODEC_ATTR_S attr;
    HI_DRV_VPSS_PORT_CFG_S portCfg;
    HI_DRV_VIDEO_FRAME_PACKAGE_S frmPack;
    FILE *fp;
    uint8_t *buf;
    size_t fsize, pos = 0;
    int frames = 0, tries = 0;

    if (argc < 2) {
        fprintf(stderr, "Usage: %s <stream.h264|stream.hevc> [hevc]\n", argv[0]);
        return 1;
    }

    fp = fopen(argv[1], "rb");
    if (!fp) { perror("fopen"); return 1; }
    fseek(fp, 0, SEEK_END);
    fsize = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    buf = malloc(fsize);
    fread(buf, 1, fsize, fp);
    fclose(fp);

    HI_SYS_Init();
    ret = HI_MPI_VDEC_Init();
    printf("HI_MPI_VDEC_Init = 0x%x\n", ret);

    memset(&openOpt, 0, sizeof(openOpt));
    openOpt.enDecType = HI_UNF_VCODEC_DEC_TYPE_NORMAL;
    openOpt.enCapLevel = HI_UNF_VCODEC_CAP_LEVEL_FULLHD;
    openOpt.enProtocolLevel = HI_UNF_VCODEC_PRTCL_LEVEL_H264;
    ret = HI_MPI_VDEC_AllocChan(&hVdec, &openOpt);
    printf("AllocChan = 0x%x (hVdec=0x%x)\n", ret, hVdec);
    if (ret != HI_SUCCESS) return 1;

    memset(&attr, 0, sizeof(attr));
    ret = HI_MPI_VDEC_GetChanAttr(hVdec, &attr);
    attr.enType = (argc > 2 && strcmp(argv[2], "hevc") == 0)
                  ? HI_UNF_VCODEC_TYPE_HEVC : HI_UNF_VCODEC_TYPE_H264;
    attr.enMode = HI_UNF_VCODEC_MODE_NORMAL;
    attr.u32ErrCover = 100;
    attr.u32Priority = 15;
    ret = HI_MPI_VDEC_SetChanAttr(hVdec, &attr);
    printf("SetChanAttr = 0x%x\n", ret);

    ret = HI_MPI_VDEC_ChanBufferInit(hVdec, 4 * 1024 * 1024, HI_INVALID_HANDLE);
    printf("ChanBufferInit = 0x%x\n", ret);

    ret = HI_MPI_VDEC_CreatePort(hVdec, &hPort, VDEC_PORT_STR);
    printf("CreatePort = 0x%x (hPort=0x%x)\n", ret, hPort);
    HI_MPI_VDEC_SetPortType(hVdec, hPort, VDEC_PORT_TYPE_MASTER);
    HI_MPI_VDEC_GetPortAttr(hVdec, hPort, &portCfg);
    portCfg.eFormat = HI_DRV_PIX_FMT_NV12;
    portCfg.s32OutputWidth = 0;
    portCfg.s32OutputHeight = 0;
    HI_MPI_VDEC_SetPortAttr(hVdec, hPort, &portCfg);
    ret = HI_MPI_VDEC_EnablePort(hVdec, hPort);
    printf("EnablePort = 0x%x\n", ret);

    ret = HI_MPI_VDEC_ChanStart(hVdec);
    printf("ChanStart = 0x%x\n", ret);

    while (pos < fsize) {
        VDEC_ES_BUF_S es;
        size_t chunk = fsize - pos;
        if (chunk > 65536) chunk = 65536;
        ret = HI_MPI_VDEC_ChanGetBuffer(hVdec, (HI_U32)chunk, &es);
        if (ret == HI_SUCCESS) {
            memcpy(es.pu8Addr, buf + pos, chunk);
            es.u32BufSize = (HI_U32)chunk;
            es.u64Pts = pos;
            es.bEndOfFrame = HI_FALSE;
            es.bDiscontinuous = HI_FALSE;
            HI_MPI_VDEC_ChanPutBuffer(hVdec, &es);
            pos += chunk;
        } else {
            usleep(2000);
        }

        memset(&frmPack, 0, sizeof(frmPack));
        if (HI_MPI_VDEC_ReceiveFrame(hVdec, &frmPack, 0) == HI_SUCCESS && frmPack.u32FrmNum > 0) {
            HI_DRV_VIDEO_FRAME_S *f = &frmPack.stFrame[0].stFrameVideo;
            if (frames < 3) {
                uint8_t *yptr = (uint8_t *)HI_MMZ_Map(f->stBufAddr[0].u32PhyAddr_Y, 1);
                printf("Decoded frame %d: %ux%u fmt=%d prog=%d phyY=0x%x yptr=%p Y[0..3]=%02x %02x %02x %02x\n",
                       frames, f->u32Width, f->u32Height, f->ePixFormat, f->bProgressive,
                       f->stBufAddr[0].u32PhyAddr_Y, yptr,
                       yptr ? yptr[0] : 0, yptr ? yptr[1] : 0, yptr ? yptr[2] : 0, yptr ? yptr[3] : 0);
                if (yptr) HI_MMZ_Unmap(f->stBufAddr[0].u32PhyAddr_Y);
            }
            frames++;
            HI_MPI_VDEC_ReleaseFrame(hPort, f);
        }
    }

    HI_MPI_VDEC_SetEosFlag(hVdec);
    while (tries < 50) {
        memset(&frmPack, 0, sizeof(frmPack));
        if (HI_MPI_VDEC_ReceiveFrame(hVdec, &frmPack, 10) == HI_SUCCESS && frmPack.u32FrmNum > 0) {
            HI_DRV_VIDEO_FRAME_S *f = &frmPack.stFrame[0].stFrameVideo;
            if (frames < 3) {
                uint8_t *yptr = (uint8_t *)HI_MMZ_Map(f->stBufAddr[0].u32PhyAddr_Y, 1);
                printf("Decoded frame %d: %ux%u fmt=%d prog=%d phyY=0x%x yptr=%p Y[0..3]=%02x %02x %02x %02x\n",
                       frames, f->u32Width, f->u32Height, f->ePixFormat, f->bProgressive,
                       f->stBufAddr[0].u32PhyAddr_Y, yptr,
                       yptr ? yptr[0] : 0, yptr ? yptr[1] : 0, yptr ? yptr[2] : 0, yptr ? yptr[3] : 0);
                if (yptr) HI_MMZ_Unmap(f->stBufAddr[0].u32PhyAddr_Y);
            }
            frames++;
            HI_MPI_VDEC_ReleaseFrame(hPort, f);
            tries = 0;
        } else {
            usleep(10000);
            tries++;
        }
    }

    printf("Total decoded frames: %d\n", frames);
    HI_MPI_VDEC_ChanStop(hVdec);
    HI_MPI_VDEC_DisablePort(hVdec, hPort);
    HI_MPI_VDEC_DestroyPort(hVdec, hPort);
    HI_MPI_VDEC_ChanBufferDeInit(hVdec);
    HI_MPI_VDEC_FreeChan(hVdec);
    HI_MPI_VDEC_DeInit();
    free(buf);
    return 0;
}
