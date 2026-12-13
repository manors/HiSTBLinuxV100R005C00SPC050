#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/fb.h>
#include "hi_type.h"
#include "hi_common.h"
#include "hi_unf_disp.h"
#include "hi_unf_hdmi.h"

static void fmt_to_wh(HI_UNF_ENC_FMT_E fmt, HI_U32 *w, HI_U32 *h)
{
    switch (fmt) {
    case HI_UNF_ENC_FMT_1080P_60:
    case HI_UNF_ENC_FMT_1080P_50:
    case HI_UNF_ENC_FMT_1080P_30:
    case HI_UNF_ENC_FMT_1080P_25:
    case HI_UNF_ENC_FMT_1080P_24:
    case HI_UNF_ENC_FMT_1080i_60:
    case HI_UNF_ENC_FMT_1080i_50:
    case HI_UNF_ENC_FMT_VESA_1920X1080_60:
        *w = 1920; *h = 1080; break;
    case HI_UNF_ENC_FMT_720P_60:
    case HI_UNF_ENC_FMT_720P_50:
    case HI_UNF_ENC_FMT_VESA_1280X720_60:
        *w = 1280; *h = 720; break;
    case HI_UNF_ENC_FMT_576P_50:
        *w = 720; *h = 576; break;
    case HI_UNF_ENC_FMT_480P_60:
        *w = 720; *h = 480; break;
    case HI_UNF_ENC_FMT_861D_640X480_60:
        *w = 640; *h = 480; break;
    case HI_UNF_ENC_FMT_VESA_800X600_60:
        *w = 800; *h = 600; break;
    case HI_UNF_ENC_FMT_VESA_1024X768_60:
        *w = 1024; *h = 768; break;
    case HI_UNF_ENC_FMT_VESA_1280X800_60:
        *w = 1280; *h = 800; break;
    case HI_UNF_ENC_FMT_VESA_1280X1024_60:
        *w = 1280; *h = 1024; break;
    case HI_UNF_ENC_FMT_VESA_1360X768_60:
        *w = 1360; *h = 768; break;
    case HI_UNF_ENC_FMT_VESA_1366X768_60:
        *w = 1366; *h = 768; break;
    case HI_UNF_ENC_FMT_VESA_1400X1050_60:
        *w = 1400; *h = 1050; break;
    case HI_UNF_ENC_FMT_VESA_1440X900_60:
    case HI_UNF_ENC_FMT_VESA_1440X900_60_RB:
        *w = 1440; *h = 900; break;
    case HI_UNF_ENC_FMT_VESA_1600X900_60_RB:
        *w = 1600; *h = 900; break;
    case HI_UNF_ENC_FMT_VESA_1600X1200_60:
        *w = 1600; *h = 1200; break;
    case HI_UNF_ENC_FMT_VESA_1680X1050_60:
    case HI_UNF_ENC_FMT_VESA_1680X1050_60_RB:
        *w = 1680; *h = 1050; break;
    default:
        *w = 1280; *h = 720; break;
    }
}

static HI_UNF_ENC_FMT_E select_preferred_fmt(const HI_UNF_EDID_BASE_INFO_S *cap)
{
    HI_U32 hw = cap->stPerferTiming.u32HACT;
    HI_U32 vw = cap->stPerferTiming.u32VACT;

    if (hw == 1280 && vw == 720) {
        return cap->bSupportFormat[HI_UNF_ENC_FMT_720P_60] ?
               HI_UNF_ENC_FMT_720P_60 : HI_UNF_ENC_FMT_VESA_1280X720_60;
    }
    if ((hw == 1920 && vw == 1080) || (hw >= 3840 && vw >= 2160)) {
        return cap->bSupportFormat[HI_UNF_ENC_FMT_1080P_60] ?
               HI_UNF_ENC_FMT_1080P_60 : HI_UNF_ENC_FMT_VESA_1920X1080_60;
    }
    if (hw == 1366 && vw == 768) return HI_UNF_ENC_FMT_VESA_1366X768_60;
    if (hw == 1360 && vw == 768) return HI_UNF_ENC_FMT_VESA_1360X768_60;
    if (hw == 1440 && vw == 900) return HI_UNF_ENC_FMT_VESA_1440X900_60;
    if (hw == 1600 && vw == 900) return HI_UNF_ENC_FMT_VESA_1600X900_60_RB;
    if (hw == 1680 && vw == 1050) return HI_UNF_ENC_FMT_VESA_1680X1050_60;
    if (hw == 1280 && vw == 1024) return HI_UNF_ENC_FMT_VESA_1280X1024_60;
    if (hw == 1280 && vw == 800) return HI_UNF_ENC_FMT_VESA_1280X800_60;
    if (hw == 1024 && vw == 768) return HI_UNF_ENC_FMT_VESA_1024X768_60;
    if (hw == 800 && vw == 600) return HI_UNF_ENC_FMT_VESA_800X600_60;

    if (cap->enNativeFormat < HI_UNF_ENC_FMT_BUTT &&
        cap->enNativeFormat != HI_UNF_ENC_FMT_861D_640X480_60) {
        return cap->enNativeFormat;
    }

    if (cap->bSupportFormat[HI_UNF_ENC_FMT_1080P_60]) return HI_UNF_ENC_FMT_1080P_60;
    if (cap->bSupportFormat[HI_UNF_ENC_FMT_720P_60])  return HI_UNF_ENC_FMT_720P_60;
    if (cap->bSupportFormat[HI_UNF_ENC_FMT_1080P_50]) return HI_UNF_ENC_FMT_1080P_50;
    if (cap->bSupportFormat[HI_UNF_ENC_FMT_720P_50])  return HI_UNF_ENC_FMT_720P_50;
    return HI_UNF_ENC_FMT_720P_60;
}

static void resize_fb0(HI_U32 w, HI_U32 h)
{
    int fd = open("/dev/fb0", O_RDWR);
    struct fb_var_screeninfo vinfo;
    if (fd < 0) return;
    if (ioctl(fd, FBIOGET_VSCREENINFO, &vinfo) == 0) {
        if (vinfo.xres != w || vinfo.yres != h) {
            vinfo.xres = w;
            vinfo.yres = h;
            vinfo.xres_virtual = w;
            vinfo.yres_virtual = h;
            vinfo.activate = FB_ACTIVATE_NOW;
            ioctl(fd, FBIOPUT_VSCREENINFO, &vinfo);
        }
    }
    close(fd);
}

int main(void)
{
    HI_S32 ret;
    HI_UNF_HDMI_OPEN_PARA_S stOpenPara;
    HI_UNF_EDID_BASE_INFO_S stCap;
    HI_UNF_ENC_FMT_E fmt;
    HI_U32 w = 1280, h = 720;

    if (HI_SYS_Init() != HI_SUCCESS) return 1;
    if (HI_UNF_DISP_Init() != HI_SUCCESS) { HI_SYS_DeInit(); return 1; }
    HI_UNF_DISP_Open(HI_UNF_DISPLAY1);

    if (HI_UNF_HDMI_Init() == HI_SUCCESS) {
        memset(&stOpenPara, 0, sizeof(stOpenPara));
        stOpenPara.enDefaultMode = HI_UNF_HDMI_DEFAULT_ACTION_HDMI;
        if (HI_UNF_HDMI_Open(HI_UNF_HDMI_ID_0, &stOpenPara) == HI_SUCCESS) {
            int retry;
            for (retry = 0; retry < 15; retry++) {
                memset(&stCap, 0, sizeof(stCap));
                ret = HI_UNF_HDMI_GetSinkCapability(HI_UNF_HDMI_ID_0, &stCap);
                if (ret == HI_SUCCESS && (stCap.stPerferTiming.u32HACT > 0 || stCap.bSupportHdmi))
                    break;
                usleep(200000);
            }
            if (ret == HI_SUCCESS) {
                HI_UNF_ENC_FMT_E cur_fmt = HI_UNF_ENC_FMT_BUTT;
                fmt = select_preferred_fmt(&stCap);
                fmt_to_wh(fmt, &w, &h);
                HI_UNF_DISP_GetFormat(HI_UNF_DISPLAY1, &cur_fmt);
                printf("EDID preferred: %ux%u -> fmt=%d (%ux%u), cur=%d\n",
                       stCap.stPerferTiming.u32HACT,
                       stCap.stPerferTiming.u32VACT,
                       fmt, w, h, cur_fmt);
                if (cur_fmt != fmt) {
                    HI_UNF_DISP_SetFormat(HI_UNF_DISPLAY1, fmt);
                    HI_UNF_DISP_SetVirtualScreen(HI_UNF_DISPLAY1, w, h);
                }
                resize_fb0(w, h);
            } else {
                fprintf(stderr, "HI_UNF_HDMI_GetSinkCapability failed: 0x%x\n", ret);
            }
            HI_UNF_HDMI_Close(HI_UNF_HDMI_ID_0);
        }
        HI_UNF_HDMI_DeInit();
    }

    HI_UNF_DISP_Close(HI_UNF_DISPLAY1);
    HI_UNF_DISP_DeInit();
    HI_SYS_DeInit();
    return 0;
}
