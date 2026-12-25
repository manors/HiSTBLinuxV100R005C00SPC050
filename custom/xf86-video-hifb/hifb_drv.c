/*
 * xf86-video-hifb - X.Org video driver for HiSilicon HiFB + TDE2 (2D EXA + XVideo)
 * Target: Hi3798MV300 (ARMv7 armhf), X.Org Video Driver ABI 24.1 (xserver 1.20)
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "xorg-server.h"
#include "xf86.h"
#include "xf86_OSproc.h"
#include "xf86Modes.h"
#include "xf86Crtc.h"
#include "xf86RandR12.h"
#include "mipointer.h"
#include "micmap.h"
#include "colormapst.h"
#include "fb.h"
#include "exa.h"
#include "damage.h"
#include "xf86xv.h"
#include "fourcc.h"
#include <X11/extensions/Xv.h>

#ifndef FBIOGET_VBLANK_HIFB
#define FBIOGET_VBLANK_HIFB _IO('F', 100)
#endif

#include "hi_type.h"
#include "hi_common.h"
#include "hi_tde_api.h"
#include "hi_tde_type.h"
#include "hi_tde_errcode.h"
#include "hi_unf_disp.h"
#include "hi_unf_hdmi.h"

#define HIFB_VERSION       1000
#define HIFB_NAME          "hifb"
#define HIFB_DRIVER_NAME   "hifb"
#define HIFB_EXA_POOL_SIZE (12 * 1024 * 1024)
#define HIFB_XV_BUF_SIZE   (1920 * 1088 * 3 / 2)

#define FOURCC_YV12 0x32315659
#define FOURCC_I420 0x30323449
#define FOURCC_NV12 0x3231564E

typedef struct _MmzBlock {
    uint32_t offset;
    uint32_t size;
    int free;
    struct _MmzBlock *next;
} MmzBlock;

typedef struct {
    void *virt;
    uint32_t phys;
    uint32_t pitch;
    int width;
    int height;
    int bpp;
    int is_screen;
    int is_mmz;
    int owns_virt;
    MmzBlock *blk;
} HIFBPixmapPrivRec, *HIFBPixmapPrivPtr;

typedef struct {
    int fb_fd;
    char *fb_dev;
    struct fb_fix_screeninfo fix;
    struct fb_var_screeninfo var;
    void *fb_virt;
    uint32_t fb_phys;
    TDE2_COLOR_FMT_E tde_fmt;

    /* TDE2 & MMZ EXA arena */
    int tde_open;
    uint32_t exa_phys;
    uint8_t *exa_virt;
    uint32_t exa_size;
    MmzBlock *arena_head;
    int cache_dirty;

    /* Current EXA op state */
    ExaDriverPtr pExa;
    TDE_HANDLE cur_job;
    TDE2_SURFACE_S src_surf;
    TDE2_SURFACE_S dst_surf;
    TDE2_OPT_S blit_opt;
    uint32_t fill_pixel;
    PixmapPtr pSrcPix;
    PixmapPtr pDstPix;

    /* XVideo state */
    uint32_t xv_phys;
    uint8_t *xv_virt;
    uint32_t xv_size;

    /* TearFree (offscreen shadow + VSync TDE2 QuickCopy) */
    uint32_t shadow_phys;
    void *shadow_virt;
    uint32_t shadow_size;
    int tearfree_active;
    DamagePtr pDamage;
    CreateScreenResourcesProcPtr CreateScreenResources;
    ScreenBlockHandlerProcPtr BlockHandler;

    /* RandR 1.2 / CRTC state */
    xf86CrtcPtr crtc;
    xf86OutputPtr output;
    HI_UNF_EDID_BASE_INFO_S hdmi_cap;
    int has_hdmi_cap;

    CloseScreenProcPtr CloseScreen;
} HIFBRec, *HIFBPtr;

#define HIFBPTR(p) ((HIFBPtr)((p)->driverPrivate))

/* ------------------------------------------------------------------ */
/* Simple first-fit MMZ arena sub-allocator for EXA offscreen pixmaps */
/* ------------------------------------------------------------------ */

static MmzBlock *arena_alloc(HIFBPtr pHifb, uint32_t size)
{
    MmzBlock *b = pHifb->arena_head;
    size = (size + 63u) & ~63u;
    while (b) {
        if (b->free && b->size >= size) {
            if (b->size > size + 64u) {
                MmzBlock *rem = malloc(sizeof(MmzBlock));
                if (rem) {
                    rem->offset = b->offset + size;
                    rem->size = b->size - size;
                    rem->free = 1;
                    rem->next = b->next;
                    b->size = size;
                    b->next = rem;
                }
            }
            b->free = 0;
            return b;
        }
        b = b->next;
    }
    return NULL;
}

static void arena_free(HIFBPtr pHifb, MmzBlock *target)
{
    MmzBlock *b = pHifb->arena_head;
    MmzBlock *prev = NULL;
    while (b) {
        if (b == target) {
            b->free = 1;
            if (b->next && b->next->free) {
                MmzBlock *nx = b->next;
                b->size += nx->size;
                b->next = nx->next;
                free(nx);
            }
            if (prev && prev->free) {
                prev->size += b->size;
                prev->next = b->next;
                free(b);
            }
            return;
        }
        prev = b;
        b = b->next;
    }
}

/* ------------------------------------------------------------------ */
/* TDE2 surface helpers                                               */
/* ------------------------------------------------------------------ */

static Bool get_pixmap_surface(HIFBPtr pHifb, PixmapPtr pPix, TDE2_SURFACE_S *surf)
{
    HIFBPixmapPrivPtr priv;
    ScreenPtr pScreen;

    if (!pPix)
        return FALSE;

    pScreen = pPix->drawable.pScreen;
    if (pPix == pScreen->GetScreenPixmap(pScreen)) {
        surf->u32PhyAddr = pHifb->tearfree_active ? pHifb->shadow_phys : pHifb->fb_phys;
        surf->u32Stride = pHifb->fix.line_length;
        surf->u32Width = pHifb->var.xres;
        surf->u32Height = pHifb->var.yres;
    } else {
        priv = exaGetPixmapDriverPrivate(pPix);
        if (!priv || !priv->is_mmz || !priv->phys)
            return FALSE;
        surf->u32PhyAddr = priv->phys;
        surf->u32Stride = pPix->devKind;
        surf->u32Width = pPix->drawable.width;
        surf->u32Height = pPix->drawable.height;
    }

    switch (pPix->drawable.bitsPerPixel) {
    case 16:
        surf->enColorFmt = pHifb->tde_fmt;
        break;
    case 32:
        surf->enColorFmt = TDE2_COLOR_FMT_ARGB8888;
        break;
    default:
        return FALSE;
    }

    surf->pu8ClutPhyAddr = NULL;
    surf->bYCbCrClut = HI_FALSE;
    surf->bAlphaMax255 = HI_TRUE;
    surf->bAlphaExt1555 = HI_FALSE;
    surf->u8Alpha0 = 0;
    surf->u8Alpha1 = 255;
    surf->u32CbCrPhyAddr = 0;
    surf->u32CbCrStride = 0;
    return TRUE;
}

static void flush_exa_cache_if_dirty(HIFBPtr pHifb)
{
    if (pHifb->cache_dirty && pHifb->exa_phys) {
        HI_MMZ_Flush(pHifb->exa_phys);
        pHifb->cache_dirty = 0;
    }
}

static TDE2_ROP_CODE_E x11_alu_to_tde_rop(int alu)
{
    switch (alu) {
    case GXclear:        return TDE2_ROP_BLACK;
    case GXand:          return TDE2_ROP_MASKPEN;
    case GXandReverse:   return TDE2_ROP_MASKPENNOT;
    case GXcopy:         return TDE2_ROP_COPYPEN;
    case GXandInverted:  return TDE2_ROP_MASKNOTPEN;
    case GXnoop:         return TDE2_ROP_NOP;
    case GXxor:          return TDE2_ROP_XORPEN;
    case GXor:           return TDE2_ROP_MERGEPEN;
    case GXnor:          return TDE2_ROP_NOTMERGEPEN;
    case GXequiv:        return TDE2_ROP_NOTXORPEN;
    case GXinvert:       return TDE2_ROP_NOT;
    case GXorReverse:    return TDE2_ROP_MERGEPENNOT;
    case GXcopyInverted: return TDE2_ROP_NOTCOPYPEN;
    case GXorInverted:   return TDE2_ROP_MERGENOTPEN;
    case GXnand:         return TDE2_ROP_NOTMASKPEN;
    case GXset:          return TDE2_ROP_WHITE;
    default:             return TDE2_ROP_COPYPEN;
    }
}

/* ------------------------------------------------------------------ */
/* EXA callbacks                                                      */
/* ------------------------------------------------------------------ */

static void HIFBWaitMarker(ScreenPtr pScreen, int marker)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);
    if (pHifb->tde_open)
        HI_TDE2_WaitAllDone();
}

static void *HIFBCreatePixmap2(ScreenPtr pScreen, int width, int height,
                              int depth, int usage_hint, int bitsPerPixel,
                              int *new_fb_pitch)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);
    HIFBPixmapPrivPtr priv;
    uint32_t pitch, size;

    priv = calloc(1, sizeof(HIFBPixmapPrivRec));
    if (!priv)
        return NULL;

    priv->width = width;
    priv->height = height;
    priv->bpp = bitsPerPixel;

    if (width == 0 || height == 0) {
        *new_fb_pitch = 0;
        return priv;
    }

    if (pHifb->exa_virt && (bitsPerPixel == 16 || bitsPerPixel == 32) &&
        width >= 16 && height >= 16) {
        pitch = (((uint32_t)width * (uint32_t)bitsPerPixel + 7u) / 8u + 15u) & ~15u;
        size = pitch * (uint32_t)height;
        if (size <= (HIFB_EXA_POOL_SIZE / 2)) {
            MmzBlock *blk = arena_alloc(pHifb, size);
            if (blk) {
                *new_fb_pitch = (int)pitch;
                priv->pitch = pitch;
                priv->is_mmz = 1;
                priv->blk = blk;
                priv->phys = pHifb->exa_phys + blk->offset;
                priv->virt = pHifb->exa_virt + blk->offset;
                return priv;
            }
        }
    }

    pitch = ((((uint32_t)width * (uint32_t)bitsPerPixel) + 31u) >> 5) << 2;
    if (pitch == 0)
        pitch = 4;
    *new_fb_pitch = (int)pitch;
    priv->pitch = pitch;
    size = pitch * (uint32_t)height;

    priv->virt = calloc(1, size ? size : 4);
    if (!priv->virt) {
        free(priv);
        return NULL;
    }
    priv->is_mmz = 0;
    priv->owns_virt = 1;
    return priv;
}

static void HIFBDestroyPixmap(ScreenPtr pScreen, void *driverPriv)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);
    HIFBPixmapPrivPtr priv = (HIFBPixmapPrivPtr)driverPriv;

    if (!priv)
        return;
    if (priv->is_mmz && priv->blk) {
        HI_TDE2_WaitAllDone();
        arena_free(pHifb, priv->blk);
    } else if (priv->owns_virt && priv->virt) {
        free(priv->virt);
    }
    free(priv);
}

static Bool HIFBModifyPixmapHeader(PixmapPtr pPixmap, int width, int height,
                                   int depth, int bitsPerPixel, int devKind,
                                   void *pPixData)
{
    ScreenPtr pScreen = pPixmap->drawable.pScreen;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);
    HIFBPixmapPrivPtr priv = exaGetPixmapDriverPrivate(pPixmap);

    if (!priv)
        return FALSE;

    if (width > 0)  pPixmap->drawable.width = width;
    if (height > 0) pPixmap->drawable.height = height;
    if (depth > 0)  pPixmap->drawable.depth = depth;
    if (bitsPerPixel > 0) pPixmap->drawable.bitsPerPixel = bitsPerPixel;
    if (devKind > 0) pPixmap->devKind = devKind;

    if (pPixData == pHifb->fb_virt ||
        (pHifb->tearfree_active && pPixData == pHifb->shadow_virt)) {
        if (priv->owns_virt && priv->virt)
            free(priv->virt);
        priv->owns_virt = 0;
        priv->is_screen = 1;
        priv->is_mmz = 1;
        priv->virt = pHifb->tearfree_active ? pHifb->shadow_virt : pHifb->fb_virt;
        priv->phys = pHifb->tearfree_active ? pHifb->shadow_phys : pHifb->fb_phys;
        pPixmap->devPrivate.ptr = priv->virt;
        return TRUE;
    }

    if (pPixData) {
        if (priv->is_mmz && priv->blk) {
            arena_free(pHifb, priv->blk);
            priv->blk = NULL;
            priv->is_mmz = 0;
        } else if (priv->owns_virt && priv->virt && priv->virt != pPixData) {
            free(priv->virt);
        }
        priv->owns_virt = 0;
        priv->virt = pPixData;
        priv->phys = 0;
        if (devKind <= 0 && pPixmap->drawable.width > 0 && pPixmap->drawable.bitsPerPixel > 0) {
            pPixmap->devKind = (int)((((uint32_t)pPixmap->drawable.width *
                                       (uint32_t)pPixmap->drawable.bitsPerPixel) + 31u) >> 5) << 2;
        }
        pPixmap->devPrivate.ptr = pPixData;
        return TRUE;
    }

    if (!priv->is_screen && width > 0 && height > 0) {
        int new_bpp = pPixmap->drawable.bitsPerPixel;
        uint32_t new_pitch = (devKind > 0) ? (uint32_t)devKind :
            ((((uint32_t)pPixmap->drawable.width * (uint32_t)new_bpp) + 31u) >> 5) << 2;
        uint32_t new_size = new_pitch * (uint32_t)pPixmap->drawable.height;
        if (priv->is_mmz && priv->blk) {
            HI_TDE2_WaitAllDone();
            arena_free(pHifb, priv->blk);
            priv->blk = NULL;
            priv->is_mmz = 0;
        } else if (priv->owns_virt && priv->virt) {
            free(priv->virt);
        }
        priv->virt = calloc(1, new_size ? new_size : 4);
        priv->owns_virt = priv->virt ? 1 : 0;
        priv->phys = 0;
        pPixmap->devKind = (int)new_pitch;
    }

    if (priv->virt)
        pPixmap->devPrivate.ptr = priv->virt;

    return TRUE;
}

static Bool HIFBPixmapIsOffscreen(PixmapPtr pPixmap)
{
    ScreenPtr pScreen = pPixmap->drawable.pScreen;
    HIFBPixmapPrivPtr priv;

    if (pPixmap == pScreen->GetScreenPixmap(pScreen))
        return TRUE;
    priv = exaGetPixmapDriverPrivate(pPixmap);
    return (priv && priv->is_mmz && priv->phys != 0) ? TRUE : FALSE;
}

static Bool HIFBPrepareAccess(PixmapPtr pPixmap, int index)
{
    ScreenPtr pScreen = pPixmap->drawable.pScreen;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);
    HIFBPixmapPrivPtr priv = exaGetPixmapDriverPrivate(pPixmap);

    if (pPixmap == pScreen->GetScreenPixmap(pScreen)) {
        HI_TDE2_WaitAllDone();
        pPixmap->devPrivate.ptr = pHifb->tearfree_active ? pHifb->shadow_virt : pHifb->fb_virt;
        return TRUE;
    }
    if (!priv || !priv->virt)
        return FALSE;
    if (priv->is_mmz)
        HI_TDE2_WaitAllDone();
    pPixmap->devPrivate.ptr = priv->virt;
    return TRUE;
}

static void HIFBFinishAccess(PixmapPtr pPixmap, int index)
{
    ScreenPtr pScreen = pPixmap->drawable.pScreen;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);
    HIFBPixmapPrivPtr priv = exaGetPixmapDriverPrivate(pPixmap);

    if (priv && priv->is_mmz && !priv->is_screen)
        pHifb->cache_dirty = 1;
}

static Bool HIFBPrepareSolid(PixmapPtr pPixmap, int alu, Pixel planemask, Pixel fg)
{
    ScreenPtr pScreen = pPixmap->drawable.pScreen;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);

    if (!pHifb->tde_open)
        return FALSE;
    if (alu != GXcopy || !EXA_PM_IS_SOLID(&pPixmap->drawable, planemask))
        return FALSE;
    if (!get_pixmap_surface(pHifb, pPixmap, &pHifb->dst_surf))
        return FALSE;

    flush_exa_cache_if_dirty(pHifb);
    pHifb->fill_pixel = (uint32_t)fg;
    pHifb->pDstPix = pPixmap;
    pHifb->cur_job = HI_TDE2_BeginJob();
    if (pHifb->cur_job == HI_ERR_TDE_INVALID_HANDLE)
        return FALSE;
    return TRUE;
}

static void HIFBSolid(PixmapPtr pPixmap, int x1, int y1, int x2, int y2)
{
    ScreenPtr pScreen = pPixmap->drawable.pScreen;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);
    TDE2_RECT_S rect;

    if (x2 <= x1 || y2 <= y1)
        return;
    rect.s32Xpos = x1;
    rect.s32Ypos = y1;
    rect.u32Width = (HI_U32)(x2 - x1);
    rect.u32Height = (HI_U32)(y2 - y1);

    HI_TDE2_QuickFill(pHifb->cur_job, &pHifb->dst_surf, &rect, pHifb->fill_pixel);
}

static void HIFBDoneSolid(PixmapPtr pPixmap)
{
    ScreenPtr pScreen = pPixmap->drawable.pScreen;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);

    if (pHifb->cur_job != HI_ERR_TDE_INVALID_HANDLE) {
        HI_TDE2_EndJob(pHifb->cur_job, HI_FALSE, HI_TRUE, 100);
        pHifb->cur_job = HI_ERR_TDE_INVALID_HANDLE;
    }
}

static Bool HIFBPrepareCopy(PixmapPtr pSrcPixmap, PixmapPtr pDstPixmap,
                            int dx, int dy, int alu, Pixel planemask)
{
    ScreenPtr pScreen = pDstPixmap->drawable.pScreen;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);

    if (!pHifb->tde_open)
        return FALSE;
    if (!EXA_PM_IS_SOLID(&pDstPixmap->drawable, planemask))
        return FALSE;
    if (!get_pixmap_surface(pHifb, pSrcPixmap, &pHifb->src_surf))
        return FALSE;
    if (!get_pixmap_surface(pHifb, pDstPixmap, &pHifb->dst_surf))
        return FALSE;
    if (pHifb->src_surf.enColorFmt != pHifb->dst_surf.enColorFmt)
        return FALSE;

    flush_exa_cache_if_dirty(pHifb);
    memset(&pHifb->blit_opt, 0, sizeof(pHifb->blit_opt));
    if (alu == GXcopy) {
        pHifb->blit_opt.enAluCmd = TDE2_ALUCMD_NONE;
    } else {
        pHifb->blit_opt.enAluCmd = TDE2_ALUCMD_ROP;
        pHifb->blit_opt.enRopCode_Color = x11_alu_to_tde_rop(alu);
        pHifb->blit_opt.enRopCode_Alpha = x11_alu_to_tde_rop(alu);
    }

    pHifb->pSrcPix = pSrcPixmap;
    pHifb->pDstPix = pDstPixmap;
    pHifb->cur_job = HI_TDE2_BeginJob();
    if (pHifb->cur_job == HI_ERR_TDE_INVALID_HANDLE)
        return FALSE;
    return TRUE;
}

static void HIFBCopy(PixmapPtr pDstPixmap, int srcX, int srcY,
                     int dstX, int dstY, int width, int height)
{
    ScreenPtr pScreen = pDstPixmap->drawable.pScreen;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);
    TDE2_RECT_S srect, drect;

    if (width <= 0 || height <= 0)
        return;

    srect.s32Xpos = srcX;
    srect.s32Ypos = srcY;
    srect.u32Width = (HI_U32)width;
    srect.u32Height = (HI_U32)height;

    drect.s32Xpos = dstX;
    drect.s32Ypos = dstY;
    drect.u32Width = (HI_U32)width;
    drect.u32Height = (HI_U32)height;

    if (pHifb->blit_opt.enAluCmd == TDE2_ALUCMD_NONE &&
        pHifb->pSrcPix != pHifb->pDstPix) {
        HI_TDE2_QuickCopy(pHifb->cur_job, &pHifb->src_surf, &srect,
                          &pHifb->dst_surf, &drect);
    } else {
        HI_TDE2_Bitblit(pHifb->cur_job,
                        &pHifb->dst_surf, &drect,
                        &pHifb->src_surf, &srect,
                        &pHifb->dst_surf, &drect,
                        &pHifb->blit_opt);
    }
}

static void HIFBDoneCopy(PixmapPtr pDstPixmap)
{
    ScreenPtr pScreen = pDstPixmap->drawable.pScreen;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);

    if (pHifb->cur_job != HI_ERR_TDE_INVALID_HANDLE) {
        HI_TDE2_EndJob(pHifb->cur_job, HI_FALSE, HI_TRUE, 100);
        pHifb->cur_job = HI_ERR_TDE_INVALID_HANDLE;
    }
}

static Bool HIFBUploadToScreen(PixmapPtr pDst, int x, int y, int w, int h,
                               char *src, int src_pitch)
{
    ScreenPtr pScreen = pDst->drawable.pScreen;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);
    HIFBPixmapPrivPtr priv = exaGetPixmapDriverPrivate(pDst);
    uint8_t *dst_ptr;
    int dst_pitch, bpp_bytes, row;

    if (pDst->drawable.bitsPerPixel < 8)
        return FALSE;

    if (pDst == pScreen->GetScreenPixmap(pScreen)) {
        dst_ptr = (uint8_t *)(pHifb->tearfree_active ? pHifb->shadow_virt : pHifb->fb_virt);
        dst_pitch = (int)pHifb->fix.line_length;
    } else if (priv && priv->virt) {
        dst_ptr = (uint8_t *)priv->virt;
        dst_pitch = pDst->devKind;
    } else {
        return FALSE;
    }

    HI_TDE2_WaitAllDone();
    bpp_bytes = pDst->drawable.bitsPerPixel / 8;
    dst_ptr += y * dst_pitch + x * bpp_bytes;
    for (row = 0; row < h; row++) {
        memcpy(dst_ptr, src, (size_t)w * (size_t)bpp_bytes);
        dst_ptr += dst_pitch;
        src += src_pitch;
    }
    if (priv && priv->is_mmz && !priv->is_screen)
        pHifb->cache_dirty = 1;
    return TRUE;
}

static Bool HIFBExaInit(ScreenPtr pScreen)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);
    ExaDriverPtr pExa;

    pExa = exaDriverAlloc();
    if (!pExa)
        return FALSE;

    pExa->exa_major = EXA_VERSION_MAJOR;
    pExa->exa_minor = EXA_VERSION_MINOR;
    pExa->flags = EXA_OFFSCREEN_PIXMAPS | EXA_HANDLES_PIXMAPS |
                  EXA_SUPPORTS_PREPARE_AUX;
    pExa->pixmapOffsetAlign = 16;
    pExa->pixmapPitchAlign = 16;
    pExa->maxX = 4096;
    pExa->maxY = 4096;

    pExa->WaitMarker = HIFBWaitMarker;
    pExa->CreatePixmap2 = HIFBCreatePixmap2;
    pExa->DestroyPixmap = HIFBDestroyPixmap;
    pExa->ModifyPixmapHeader = HIFBModifyPixmapHeader;
    pExa->PixmapIsOffscreen = HIFBPixmapIsOffscreen;
    pExa->PrepareAccess = HIFBPrepareAccess;
    pExa->FinishAccess = HIFBFinishAccess;

    pExa->PrepareSolid = HIFBPrepareSolid;
    pExa->Solid = HIFBSolid;
    pExa->DoneSolid = HIFBDoneSolid;

    pExa->PrepareCopy = HIFBPrepareCopy;
    pExa->Copy = HIFBCopy;
    pExa->DoneCopy = HIFBDoneCopy;

    pExa->UploadToScreen = HIFBUploadToScreen;

    if (!exaDriverInit(pScreen, pExa)) {
        free(pExa);
        return FALSE;
    }
    pHifb->pExa = pExa;
    xf86DrvMsg(pScrn->scrnIndex, X_INFO,
               "TDE2 EXA 2D acceleration initialized (MMZ pool %u MB)\n",
               pHifb->exa_virt ? (HIFB_EXA_POOL_SIZE / (1024 * 1024)) : 0);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* XVideo (Xv) via TDE2_MbBlit                                        */
/* ------------------------------------------------------------------ */

static void HIFBXvStopVideo(ScrnInfoPtr pScrn, pointer data, Bool cleanup) {}

static int HIFBXvSetPortAttribute(ScrnInfoPtr pScrn, Atom attribute,
                                  INT32 value, pointer data)
{
    return Success;
}

static int HIFBXvGetPortAttribute(ScrnInfoPtr pScrn, Atom attribute,
                                  INT32 *value, pointer data)
{
    return Success;
}

static void HIFBXvQueryBestSize(ScrnInfoPtr pScrn, Bool motion,
                                short vid_w, short vid_h,
                                short drw_w, short drw_h,
                                unsigned int *p_w, unsigned int *p_h,
                                pointer data)
{
    *p_w = drw_w;
    *p_h = drw_h;
}

static int HIFBXvQueryImageAttributes(ScrnInfoPtr pScrn, int id,
                                      unsigned short *w, unsigned short *h,
                                      int *pitches, int *offsets)
{
    int size, tmp;
    *w = (*w + 1) & ~1;
    *h = (*h + 1) & ~1;
    size = *w;
    if (offsets) offsets[0] = 0;
    if (pitches) pitches[0] = size;

    if (id == FOURCC_NV12) {
        if (offsets) offsets[1] = size * (*h);
        if (pitches) pitches[1] = size;
        size = size * (*h) * 3 / 2;
    } else {
        tmp = (*w >> 1);
        size = (*w) * (*h);
        if (offsets) offsets[1] = size;
        if (pitches) pitches[1] = tmp;
        size += tmp * (*h >> 1);
        if (offsets) offsets[2] = size;
        if (pitches) pitches[2] = tmp;
        size += tmp * (*h >> 1);
    }
    return size;
}

static int HIFBXvPutImage(ScrnInfoPtr pScrn,
                          short src_x, short src_y,
                          short drw_x, short drw_y,
                          short src_w, short src_h,
                          short drw_w, short drw_h,
                          int id, unsigned char *buf,
                          short width, short height,
                          Bool sync, RegionPtr clipBoxes,
                          pointer data, DrawablePtr pDraw)
{
    HIFBPtr pHifb = HIFBPTR(pScrn);
    uint32_t y_stride, uv_stride, y_size, uv_size, total_size;
    TDE2_MB_S mb;
    TDE2_SURFACE_S dst;
    TDE2_RECT_S srect, drect;
    TDE2_MBOPT_S opt;
    TDE_HANDLE job;
    BoxPtr pbox;
    int nbox, i, row;
    PixmapPtr pDstPix;

    if (!pHifb->tde_open || !pHifb->xv_virt)
        return BadAlloc;

    y_stride = ((uint32_t)width + 15u) & ~15u;
    uv_stride = y_stride;
    y_size = y_stride * (uint32_t)height;
    uv_size = uv_stride * ((uint32_t)height / 2u);
    total_size = y_size + uv_size;
    if (total_size > pHifb->xv_size)
        return BadAlloc;

    /* Determine destination TDE surface (screen or offscreen pixmap) */
    if (pDraw->type == DRAWABLE_WINDOW) {
        pDstPix = pDraw->pScreen->GetWindowPixmap((WindowPtr)pDraw);
    } else {
        pDstPix = (PixmapPtr)pDraw;
    }
    if (!get_pixmap_surface(pHifb, pDstPix, &dst))
        return BadMatch;

    /* Copy YUV into MMZ staging buffer as NV21 (CrCb, expected by TDE2 MP2_YCbCr420MBP) */
    if (id == FOURCC_NV12) {
        const uint8_t *sy = buf;
        const uint8_t *suv = buf + (size_t)width * (size_t)height;
        uint8_t *dy = pHifb->xv_virt;
        uint8_t *duv = pHifb->xv_virt + y_size;
        int col;
        for (row = 0; row < height; row++) {
            memcpy(dy, sy, (size_t)width);
            dy += y_stride;
            sy += width;
        }
        for (row = 0; row < height / 2; row++) {
            for (col = 0; col < width; col += 2) {
                duv[col]     = suv[col + 1];
                duv[col + 1] = suv[col];
            }
            duv += uv_stride;
            suv += width;
        }
    } else {
        const uint8_t *sy = buf;
        const uint8_t *su, *sv;
        uint8_t *dy = pHifb->xv_virt;
        uint8_t *duv = pHifb->xv_virt + y_size;
        int hw = width / 2, hh = height / 2, col;

        if (id == FOURCC_YV12) {
            sv = buf + (size_t)width * (size_t)height;
            su = sv + (size_t)hw * (size_t)hh;
        } else {
            su = buf + (size_t)width * (size_t)height;
            sv = su + (size_t)hw * (size_t)hh;
        }
        for (row = 0; row < height; row++) {
            memcpy(dy, sy, (size_t)width);
            dy += y_stride;
            sy += width;
        }
        for (row = 0; row < hh; row++) {
            for (col = 0; col < hw; col++) {
                duv[col * 2]     = sv[col];
                duv[col * 2 + 1] = su[col];
            }
            duv += uv_stride;
            su += hw;
            sv += hw;
        }
    }

    memset(&mb, 0, sizeof(mb));
    mb.enMbFmt = TDE2_MB_COLOR_FMT_MP2_YCbCr420MBP;
    mb.u32YPhyAddr = pHifb->xv_phys;
    mb.u32YWidth = (HI_U32)width;
    mb.u32YHeight = (HI_U32)height;
    mb.u32YStride = y_stride;
    mb.u32CbCrPhyAddr = pHifb->xv_phys + y_size;
    mb.u32CbCrStride = uv_stride;

    srect.s32Xpos = src_x;
    srect.s32Ypos = src_y;
    srect.u32Width = (HI_U32)src_w;
    srect.u32Height = (HI_U32)src_h;

    drect.s32Xpos = drw_x;
    drect.s32Ypos = drw_y;
    drect.u32Width = (HI_U32)drw_w;
    drect.u32Height = (HI_U32)drw_h;

    memset(&opt, 0, sizeof(opt));
    opt.enResize = (src_w != drw_w || src_h != drw_h) ?
                   TDE2_MBRESIZE_QUALITY_HIGH : TDE2_MBRESIZE_NONE;
    opt.bSetOutAlpha = HI_TRUE;
    opt.u8OutAlpha = 255;

    nbox = RegionNumRects(clipBoxes);
    pbox = RegionRects(clipBoxes);

    flush_exa_cache_if_dirty(pHifb);
    job = HI_TDE2_BeginJob();
    if (job == HI_ERR_TDE_INVALID_HANDLE)
        return BadAlloc;

    for (i = 0; i < nbox; i++, pbox++) {
        opt.enClipMode = TDE2_CLIPMODE_INSIDE;
        opt.stClipRect.s32Xpos = pbox->x1;
        opt.stClipRect.s32Ypos = pbox->y1;
        opt.stClipRect.u32Width = (HI_U32)(pbox->x2 - pbox->x1);
        opt.stClipRect.u32Height = (HI_U32)(pbox->y2 - pbox->y1);
        HI_TDE2_MbBlit(job, &mb, &srect, &dst, &drect, &opt);
    }

    HI_TDE2_EndJob(job, HI_FALSE, HI_TRUE, 100);
    if (pHifb->tearfree_active && pDstPix == pDraw->pScreen->GetScreenPixmap(pDraw->pScreen))
        DamageDamageRegion(&pDstPix->drawable, clipBoxes);
    return Success;
}

static void HIFBXvInit(ScreenPtr pScreen)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);
    XF86VideoAdaptorPtr adapt;

    static XF86VideoEncodingRec DummyEncoding = { 0, "XV_IMAGE", 1920, 1088, {1, 1} };
    static XF86VideoFormatRec Formats[] = { {15, TrueColor}, {16, TrueColor}, {24, TrueColor} };
    static XF86ImageRec Images[] = {
        XVIMAGE_YV12,
        XVIMAGE_I420,
        {
            FOURCC_NV12, XvYUV, LSBFirst,
            {'N','V','1','2', 0x00,0x00,0x00,0x10,0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71},
            12, XvPlanar, 2, 0, 0, 0, 0, 8, 8, 8, 1, 2, 2, 1, 2, 2,
            {'Y','U','V',0}, XvTopToBottom
        }
    };

    if (!pHifb->tde_open || !pHifb->xv_virt)
        return;

    adapt = xf86XVAllocateVideoAdaptorRec(pScrn);
    if (!adapt)
        return;

    adapt->type = XvWindowMask | XvInputMask | XvImageMask;
    adapt->flags = VIDEO_OVERLAID_IMAGES | VIDEO_CLIP_TO_VIEWPORT;
    adapt->name = "HiSilicon TDE2 Video";
    adapt->nEncodings = 1;
    adapt->pEncodings = &DummyEncoding;
    adapt->nFormats = sizeof(Formats) / sizeof(Formats[0]);
    adapt->pFormats = Formats;
    adapt->nPorts = 32;
    adapt->pPortPrivates = calloc(adapt->nPorts, sizeof(DevUnion));
    adapt->nAttributes = 0;
    adapt->pAttributes = NULL;
    adapt->nImages = sizeof(Images) / sizeof(Images[0]);
    adapt->pImages = Images;
    adapt->PutImage = HIFBXvPutImage;
    adapt->StopVideo = HIFBXvStopVideo;
    adapt->SetPortAttribute = HIFBXvSetPortAttribute;
    adapt->GetPortAttribute = HIFBXvGetPortAttribute;
    adapt->QueryBestSize = HIFBXvQueryBestSize;
    adapt->QueryImageAttributes = HIFBXvQueryImageAttributes;

    xf86XVScreenInit(pScreen, &adapt, 1);
    xf86DrvMsg(pScrn->scrnIndex, X_INFO,
               "TDE2 XVideo (NV12/YV12/I420) initialized\n");
}

/* ------------------------------------------------------------------ */
/* Xorg Driver Lifecycle                                              */
/* ------------------------------------------------------------------ */

static const OptionInfoRec HIFBOptions[] = {
    { 0, "fbdev", OPTV_STRING, {0}, FALSE },
    { -1, NULL, OPTV_NONE, {0}, FALSE }
};

static const OptionInfoRec *HIFBAvailableOptions(int chipid, int busid)
{
    return HIFBOptions;
}

static Bool HIFBPreInit(ScrnInfoPtr pScrn, int flags);
static Bool HIFBScreenInit(ScreenPtr pScreen, int argc, char **argv);
static Bool HIFBSwitchMode(ScrnInfoPtr pScrn, DisplayModePtr mode);
static void HIFBAdjustFrame(ScrnInfoPtr pScrn, int x, int y);
static Bool HIFBEnterVT(ScrnInfoPtr pScrn);
static void HIFBLeaveVT(ScrnInfoPtr pScrn);
static ModeStatus HIFBValidMode(ScrnInfoPtr pScrn, DisplayModePtr mode, Bool verbose, int flags);
static void HIFBFreeScreen(ScrnInfoPtr pScrn);

static SymTabRec HIFBChipsets[] = {
    { 0, "Hi3798MV300 HiFB" },
    { -1, NULL }
};

static void HIFBIdentify(int flags)
{
    xf86PrintChipsets(HIFB_NAME, "driver for HiSilicon HiFB + TDE2", HIFBChipsets);
}

static Bool HIFBProbe(DriverPtr drv, int flags)
{
    int i, numDevSections;
    GDevPtr *devSections;
    Bool foundScreen = FALSE;

    if (flags & PROBE_DETECT)
        return FALSE;

    numDevSections = xf86MatchDevice(HIFB_DRIVER_NAME, &devSections);
    if (numDevSections <= 0)
        return FALSE;

    for (i = 0; i < numDevSections; i++) {
        const char *dev = xf86FindOptionValue(devSections[i]->options, "fbdev");
        int fd = open(dev ? dev : "/dev/fb0", O_RDWR);
        if (fd >= 0) {
            int entity;
            ScrnInfoPtr pScrn = NULL;
            close(fd);
            entity = xf86ClaimFbSlot(drv, 0, devSections[i], TRUE);
            pScrn = xf86ConfigFbEntity(pScrn, 0, entity, NULL, NULL, NULL, NULL);
            if (pScrn) {
                foundScreen = TRUE;
                pScrn->driverVersion = HIFB_VERSION;
                pScrn->driverName = HIFB_DRIVER_NAME;
                pScrn->name = HIFB_NAME;
                pScrn->Probe = HIFBProbe;
                pScrn->PreInit = HIFBPreInit;
                pScrn->ScreenInit = HIFBScreenInit;
                pScrn->SwitchMode = HIFBSwitchMode;
                pScrn->AdjustFrame = HIFBAdjustFrame;
                pScrn->EnterVT = HIFBEnterVT;
                pScrn->LeaveVT = HIFBLeaveVT;
                pScrn->ValidMode = HIFBValidMode;
                pScrn->FreeScreen = HIFBFreeScreen;
            }
        }
    }
    free(devSections);
    return foundScreen;
}

/* ------------------------------------------------------------------ */
/* RandR 1.2 CRTC / Output (HDMI EDID + HI_UNF_DISP + FBIOPUT)        */
/* ------------------------------------------------------------------ */

typedef struct {
    int w;
    int h;
    int refresh;
    HI_UNF_ENC_FMT_E cea_fmt;
    HI_UNF_ENC_FMT_E vesa_fmt;
} HifbModeEntry;

static const HifbModeEntry g_hifb_modes[] = {
    { 1920, 1080, 60, HI_UNF_ENC_FMT_1080P_60,             HI_UNF_ENC_FMT_VESA_1920X1080_60 },
    { 1920, 1080, 50, HI_UNF_ENC_FMT_1080P_50,           HI_UNF_ENC_FMT_1080P_50 },
    { 1680, 1050, 60, HI_UNF_ENC_FMT_VESA_1680X1050_60,  HI_UNF_ENC_FMT_VESA_1680X1050_60 },
    { 1600,  900, 60, HI_UNF_ENC_FMT_VESA_1600X900_60_RB,HI_UNF_ENC_FMT_VESA_1600X900_60_RB },
    { 1440,  900, 60, HI_UNF_ENC_FMT_VESA_1440X900_60,   HI_UNF_ENC_FMT_VESA_1440X900_60 },
    { 1366,  768, 60, HI_UNF_ENC_FMT_VESA_1366X768_60,   HI_UNF_ENC_FMT_VESA_1366X768_60 },
    { 1360,  768, 60, HI_UNF_ENC_FMT_VESA_1360X768_60,   HI_UNF_ENC_FMT_VESA_1360X768_60 },
    { 1280, 1024, 60, HI_UNF_ENC_FMT_VESA_1280X1024_60,  HI_UNF_ENC_FMT_VESA_1280X1024_60 },
    { 1280,  800, 60, HI_UNF_ENC_FMT_VESA_1280X800_60,   HI_UNF_ENC_FMT_VESA_1280X800_60 },
    { 1280,  720, 60, HI_UNF_ENC_FMT_720P_60,            HI_UNF_ENC_FMT_VESA_1280X720_60 },
    { 1280,  720, 50, HI_UNF_ENC_FMT_720P_50,            HI_UNF_ENC_FMT_720P_50 },
    { 1024,  768, 60, HI_UNF_ENC_FMT_VESA_1024X768_60,   HI_UNF_ENC_FMT_VESA_1024X768_60 },
    {  800,  600, 60, HI_UNF_ENC_FMT_VESA_800X600_60,    HI_UNF_ENC_FMT_VESA_800X600_60 },
    {  640,  480, 60, HI_UNF_ENC_FMT_861D_640X480_60,    HI_UNF_ENC_FMT_861D_640X480_60 },
};

static int hifb_query_hdmi_cap(HI_UNF_EDID_BASE_INFO_S *cap)
{
    HI_UNF_HDMI_OPEN_PARA_S open_para;
    HI_S32 ret = HI_FAILURE;
    int retry;

    if (HI_UNF_HDMI_Init() != HI_SUCCESS)
        return 0;
    memset(&open_para, 0, sizeof(open_para));
    open_para.enDefaultMode = HI_UNF_HDMI_DEFAULT_ACTION_HDMI;
    if (HI_UNF_HDMI_Open(HI_UNF_HDMI_ID_0, &open_para) == HI_SUCCESS) {
        for (retry = 0; retry < 5; retry++) {
            memset(cap, 0, sizeof(*cap));
            ret = HI_UNF_HDMI_GetSinkCapability(HI_UNF_HDMI_ID_0, cap);
            if (ret == HI_SUCCESS && (cap->stPerferTiming.u32HACT > 0 || cap->bSupportHdmi))
                break;
            usleep(50000);
        }
        HI_UNF_HDMI_Close(HI_UNF_HDMI_ID_0);
    }
    HI_UNF_HDMI_DeInit();
    return (ret == HI_SUCCESS) ? 1 : 0;
}

static HI_UNF_ENC_FMT_E hifb_pick_disp_fmt(int w, int h, int refresh,
                                          const HI_UNF_EDID_BASE_INFO_S *cap,
                                          int has_cap)
{
    size_t i;
    for (i = 0; i < sizeof(g_hifb_modes) / sizeof(g_hifb_modes[0]); i++) {
        int dr = g_hifb_modes[i].refresh - refresh;
        if (dr < 0) dr = -dr;
        if (g_hifb_modes[i].w == w && g_hifb_modes[i].h == h &&
            (dr <= 2 || refresh <= 0)) {
            if (has_cap && !cap->bSupportFormat[g_hifb_modes[i].cea_fmt] &&
                cap->bSupportFormat[g_hifb_modes[i].vesa_fmt])
                return g_hifb_modes[i].vesa_fmt;
            return g_hifb_modes[i].cea_fmt;
        }
    }
    return HI_UNF_ENC_FMT_720P_60;
}

static void hifb_crtc_dpms(xf86CrtcPtr crtc, int mode) {}
static Bool hifb_crtc_lock(xf86CrtcPtr crtc) { return FALSE; }
static void hifb_crtc_unlock(xf86CrtcPtr crtc) {}
static Bool hifb_crtc_mode_fixup(xf86CrtcPtr crtc, DisplayModePtr mode,
                                 DisplayModePtr adjusted_mode)
{
    return TRUE;
}
static void hifb_crtc_prepare(xf86CrtcPtr crtc) {}
static void hifb_crtc_commit(xf86CrtcPtr crtc) {}

static void hifb_crtc_mode_set(xf86CrtcPtr crtc, DisplayModePtr mode,
                               DisplayModePtr adjusted_mode, int x, int y)
{
    ScrnInfoPtr pScrn = crtc->scrn;
    HIFBPtr pHifb = HIFBPTR(pScrn);
    int w = adjusted_mode->HDisplay;
    int h = adjusted_mode->VDisplay;
    int refresh = (int)(xf86ModeVRefresh(adjusted_mode) + 0.5);
    HI_UNF_ENC_FMT_E target_fmt = hifb_pick_disp_fmt(w, h, refresh, &pHifb->hdmi_cap, pHifb->has_hdmi_cap);
    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
    uint32_t bytes_pp = (uint32_t)(pScrn->bitsPerPixel / 8);

    if (pHifb->tde_open)
        HI_TDE2_WaitAllDone();

    if (HI_UNF_DISP_Init() == HI_SUCCESS) {
        if (HI_UNF_DISP_Open(HI_UNF_DISPLAY1) == HI_SUCCESS) {
            HI_UNF_DISP_SetVirtualScreen(HI_UNF_DISPLAY1, (HI_U32)w, (HI_U32)h);
            HI_UNF_DISP_Close(HI_UNF_DISPLAY1);
        }
        HI_UNF_DISP_DeInit();
    }

    if (ioctl(pHifb->fb_fd, FBIOGET_VSCREENINFO, &vinfo) == 0) {
        if ((int)vinfo.xres != w || (int)vinfo.yres != h ||
            (int)vinfo.xres_virtual != w || (int)vinfo.yres_virtual != h) {
            vinfo.xres = (uint32_t)w;
            vinfo.yres = (uint32_t)h;
            vinfo.xres_virtual = (uint32_t)w;
            vinfo.yres_virtual = (uint32_t)h;
            if (vinfo.bits_per_pixel == 32) {
                vinfo.red.offset = 16;    vinfo.red.length = 8;    vinfo.red.msb_right = 0;
                vinfo.green.offset = 8;   vinfo.green.length = 8;  vinfo.green.msb_right = 0;
                vinfo.blue.offset = 0;    vinfo.blue.length = 8;   vinfo.blue.msb_right = 0;
                vinfo.transp.offset = 24; vinfo.transp.length = 8; vinfo.transp.msb_right = 0;
            }
            vinfo.activate = FB_ACTIVATE_NOW;
            if (ioctl(pHifb->fb_fd, FBIOPUT_VSCREENINFO, &vinfo) < 0) {
                xf86DrvMsg(pScrn->scrnIndex, X_WARNING,
                           "FBIOPUT_VSCREENINFO %dx%d failed: %s\n",
                           w, h, strerror(errno));
            }
        }
    }

    if (ioctl(pHifb->fb_fd, FBIOGET_FSCREENINFO, &finfo) == 0)
        pHifb->fix = finfo;
    if (ioctl(pHifb->fb_fd, FBIOGET_VSCREENINFO, &vinfo) == 0)
        pHifb->var = vinfo;
    if (pHifb->fix.line_length == 0)
        pHifb->fix.line_length = (uint32_t)w * bytes_pp;
    pHifb->fb_phys = (uint32_t)pHifb->fix.smem_start;

    xf86DrvMsg(pScrn->scrnIndex, X_INFO,
               "RandR mode_set: %dx%d@%dHz fmt=%d stride=%u\n",
               w, h, refresh, target_fmt, pHifb->fix.line_length);
}

static void hifb_crtc_gamma_set(xf86CrtcPtr crtc, CARD16 *red,
                                CARD16 *green, CARD16 *blue, int size) {}
static void hifb_crtc_destroy(xf86CrtcPtr crtc) {}

static const xf86CrtcFuncsRec hifb_crtc_funcs = {
    .dpms = hifb_crtc_dpms,
    .lock = hifb_crtc_lock,
    .unlock = hifb_crtc_unlock,
    .mode_fixup = hifb_crtc_mode_fixup,
    .prepare = hifb_crtc_prepare,
    .mode_set = hifb_crtc_mode_set,
    .commit = hifb_crtc_commit,
    .gamma_set = hifb_crtc_gamma_set,
    .destroy = hifb_crtc_destroy,
};

static void hifb_output_dpms(xf86OutputPtr output, int mode) {}
static void hifb_output_save(xf86OutputPtr output) {}
static void hifb_output_restore(xf86OutputPtr output) {}
static int hifb_output_mode_valid(xf86OutputPtr output, DisplayModePtr mode)
{
    if (mode->HDisplay > 1920 || mode->VDisplay > 1080)
        return MODE_VIRTUAL_X;
    return MODE_OK;
}
static Bool hifb_output_mode_fixup(xf86OutputPtr output, DisplayModePtr mode,
                                   DisplayModePtr adjusted_mode)
{
    return TRUE;
}
static void hifb_output_prepare(xf86OutputPtr output) {}
static void hifb_output_commit(xf86OutputPtr output) {}
static void hifb_output_mode_set(xf86OutputPtr output, DisplayModePtr mode,
                                 DisplayModePtr adjusted_mode) {}
static xf86OutputStatus hifb_output_detect(xf86OutputPtr output)
{
    return XF86OutputStatusConnected;
}

static DisplayModePtr hifb_output_get_modes(xf86OutputPtr output)
{
    ScrnInfoPtr pScrn = output->scrn;
    HIFBPtr pHifb = HIFBPTR(pScrn);
    DisplayModePtr modes = NULL;
    HI_UNF_EDID_BASE_INFO_S *cap = &pHifb->hdmi_cap;
    int has_cap = pHifb->has_hdmi_cap;
    int cur_w = (int)pHifb->var.xres;
    int cur_h = (int)pHifb->var.yres;
    int have_cur = 0;
    size_t i;

    for (i = 0; i < sizeof(g_hifb_modes) / sizeof(g_hifb_modes[0]); i++) {
        int w = g_hifb_modes[i].w;
        int h = g_hifb_modes[i].h;
        int hz = g_hifb_modes[i].refresh;
        DisplayModePtr m;

        if (w > 1920 || h > 1080)
            continue;
        if (has_cap &&
            !cap->bSupportFormat[g_hifb_modes[i].cea_fmt] &&
            !cap->bSupportFormat[g_hifb_modes[i].vesa_fmt])
            continue;

        m = xf86CVTMode(w, h, (float)hz, FALSE, FALSE);
        if (!m)
            continue;
        xf86SetModeDefaultName(m);
        m->type = M_T_DRIVER;
        if (w == cur_w && h == cur_h && hz == 60) {
            m->type |= M_T_PREFERRED;
            have_cur = 1;
        }
        modes = xf86ModesAdd(modes, m);
    }

    if (!have_cur) {
        DisplayModePtr m = xf86CVTMode(cur_w, cur_h, 60.0f, FALSE, FALSE);
        if (m) {
            xf86SetModeDefaultName(m);
            m->type = M_T_DRIVER | M_T_PREFERRED;
            modes = xf86ModesAdd(modes, m);
        }
    }

    return modes;
}

static void hifb_output_destroy(xf86OutputPtr output) {}

static const xf86OutputFuncsRec hifb_output_funcs = {
    .dpms = hifb_output_dpms,
    .save = hifb_output_save,
    .restore = hifb_output_restore,
    .mode_valid = hifb_output_mode_valid,
    .mode_fixup = hifb_output_mode_fixup,
    .prepare = hifb_output_prepare,
    .commit = hifb_output_commit,
    .mode_set = hifb_output_mode_set,
    .detect = hifb_output_detect,
    .get_modes = hifb_output_get_modes,
    .destroy = hifb_output_destroy,
};

static Bool hifb_xf86crtc_resize(ScrnInfoPtr pScrn, int width, int height)
{
    HIFBPtr pHifb = HIFBPTR(pScrn);
    ScreenPtr pScreen = xf86ScrnToScreen(pScrn);
    uint32_t bytes_pp = (uint32_t)(pScrn->bitsPerPixel / 8);
    uint32_t pitch = (uint32_t)width * bytes_pp;

    if (width > 1920 || height > 1080)
        return FALSE;

    if (pHifb->tde_open)
        HI_TDE2_WaitAllDone();

    pScrn->virtualX = width;
    pScrn->virtualY = height;
    pScrn->displayWidth = width;
    pHifb->var.xres = (uint32_t)width;
    pHifb->var.yres = (uint32_t)height;
    pHifb->fix.line_length = pitch;

    if (pScreen) {
        PixmapPtr pRoot = pScreen->GetScreenPixmap(pScreen);
        if (pRoot) {
            pScreen->ModifyPixmapHeader(pRoot, width, height, -1, -1, (int)pitch,
                                        pHifb->tearfree_active ? pHifb->shadow_virt : pHifb->fb_virt);
        }
        if (pHifb->pDamage)
            DamageEmpty(pHifb->pDamage);
    }

    return TRUE;
}

static const xf86CrtcConfigFuncsRec hifb_crtc_config_funcs = {
    .resize = hifb_xf86crtc_resize,
};

static Bool HIFBPreInit(ScrnInfoPtr pScrn, int flags)
{
    HIFBPtr pHifb;
    rgb zeros = {0, 0, 0};
    Gamma gzeros = {0.0, 0.0, 0.0};
    DisplayModePtr mode;
    int default_depth;

    if (flags & PROBE_DETECT)
        return FALSE;

    if (!pScrn->driverPrivate)
        pScrn->driverPrivate = calloc(1, sizeof(HIFBRec));
    pHifb = HIFBPTR(pScrn);
    if (!pHifb)
        return FALSE;

    pHifb->cur_job = HI_ERR_TDE_INVALID_HANDLE;
    pHifb->fb_dev = "/dev/fb0";
    pHifb->fb_fd = open(pHifb->fb_dev, O_RDWR);
    if (pHifb->fb_fd < 0) {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR, "Cannot open %s: %s\n",
                   pHifb->fb_dev, strerror(errno));
        return FALSE;
    }

    if (ioctl(pHifb->fb_fd, FBIOGET_FSCREENINFO, &pHifb->fix) < 0 ||
        ioctl(pHifb->fb_fd, FBIOGET_VSCREENINFO, &pHifb->var) < 0) {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR, "fbdev ioctl failed\n");
        return FALSE;
    }

    pHifb->fb_phys = (uint32_t)pHifb->fix.smem_start;
    default_depth = (pHifb->var.bits_per_pixel == 32) ? 24 :
                    ((pHifb->var.green.length == 5) ? 15 : 16);

    if (pHifb->var.bits_per_pixel == 32) {
        pHifb->tde_fmt = TDE2_COLOR_FMT_ARGB8888;
    } else if (pHifb->var.green.length == 5) {
        pHifb->tde_fmt = TDE2_COLOR_FMT_ARGB1555;
    } else {
        pHifb->tde_fmt = TDE2_COLOR_FMT_RGB565;
    }

    if (!xf86SetDepthBpp(pScrn, default_depth, pHifb->var.bits_per_pixel,
                         pHifb->var.bits_per_pixel, Support32bppFb))
        return FALSE;

    xf86PrintDepthBpp(pScrn);
    if (!xf86SetWeight(pScrn, zeros, zeros))
        return FALSE;
    if (!xf86SetDefaultVisual(pScrn, -1))
        return FALSE;
    pScrn->monitor = pScrn->confScreen->monitor;
    if (!xf86SetGamma(pScrn, gzeros))
        return FALSE;

    pScrn->progClock = TRUE;
    pScrn->rgbBits = 8;
    pScrn->chipset = "hifb";
    pScrn->videoRam = pHifb->fix.smem_len / 1024;
    pScrn->virtualX = pHifb->var.xres;
    pScrn->virtualY = pHifb->var.yres;
    pScrn->displayWidth = pHifb->fix.line_length / (pHifb->var.bits_per_pixel / 8);

    mode = calloc(1, sizeof(DisplayModeRec));
    if (!mode)
        return FALSE;
    mode->status = MODE_OK;
    mode->type = M_T_DRIVER | M_T_PREFERRED;
    mode->HDisplay = pHifb->var.xres;
    mode->HSyncStart = mode->HDisplay + 88;
    mode->HSyncEnd = mode->HSyncStart + 44;
    mode->HTotal = mode->HSyncEnd + 148;
    mode->VDisplay = pHifb->var.yres;
    mode->VSyncStart = mode->VDisplay + 4;
    mode->VSyncEnd = mode->VSyncStart + 5;
    mode->VTotal = mode->VSyncEnd + 36;
    mode->Clock = 148500;
    xf86SetModeDefaultName(mode);
    mode->next = mode;
    mode->prev = mode;

    pScrn->modes = mode;
    pScrn->currentMode = mode;

    {
        int max_w = 1920;
        int max_h = 1080;
        if (max_w < (int)pHifb->var.xres) max_w = (int)pHifb->var.xres;
        if (max_h < (int)pHifb->var.yres) max_h = (int)pHifb->var.yres;

        pHifb->has_hdmi_cap = hifb_query_hdmi_cap(&pHifb->hdmi_cap);

        xf86CrtcConfigInit(pScrn, &hifb_crtc_config_funcs);
        xf86CrtcSetSizeRange(pScrn, 640, 480, max_w, max_h);
        pHifb->crtc = xf86CrtcCreate(pScrn, &hifb_crtc_funcs);
        pHifb->output = xf86OutputCreate(pScrn, &hifb_output_funcs, "HDMI-1");
        if (pHifb->output) {
            pHifb->output->possible_crtcs = 1;
            pHifb->output->possible_clones = 0;
        }
        xf86InitialConfiguration(pScrn, TRUE);
    }

    xf86LoadSubModule(pScrn, "fb");
    xf86LoadSubModule(pScrn, "exa");
    xf86SetDpi(pScrn, 0, 0);

    xf86DrvMsg(pScrn->scrnIndex, X_INFO,
               "HiFB %dx%d %dbpp (phys=0x%x stride=%u tde_fmt=%d)\n",
               pHifb->var.xres, pHifb->var.yres, pHifb->var.bits_per_pixel,
               pHifb->fb_phys, pHifb->fix.line_length, pHifb->tde_fmt);
    return TRUE;
}

static Bool HIFBCloseScreen(ScreenPtr pScreen)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);

    if (pHifb->pDamage) {
        DamageDestroy(pHifb->pDamage);
        pHifb->pDamage = NULL;
    }
    if (pHifb->tde_open) {
        HI_TDE2_WaitAllDone();
        HI_TDE2_Close();
        pHifb->tde_open = 0;
    }
    if (pHifb->shadow_phys) {
        HI_MMZ_Unmap(pHifb->shadow_phys);
        HI_MMZ_Delete(pHifb->shadow_phys);
        pHifb->shadow_phys = 0;
        pHifb->shadow_virt = NULL;
        pHifb->tearfree_active = 0;
    }
    if (pHifb->xv_phys) {
        HI_MMZ_Unmap(pHifb->xv_phys);
        HI_MMZ_Delete(pHifb->xv_phys);
        pHifb->xv_phys = 0;
        pHifb->xv_virt = NULL;
    }
    if (pHifb->exa_phys) {
        HI_MMZ_Unmap(pHifb->exa_phys);
        HI_MMZ_Delete(pHifb->exa_phys);
        pHifb->exa_phys = 0;
        pHifb->exa_virt = NULL;
    }
    if (pHifb->fb_virt && pHifb->fb_virt != MAP_FAILED) {
        munmap(pHifb->fb_virt, pHifb->fix.smem_len);
        pHifb->fb_virt = NULL;
    }
    if (pHifb->fb_fd >= 0) {
        close(pHifb->fb_fd);
        pHifb->fb_fd = -1;
    }
    pScreen->BlockHandler = pHifb->BlockHandler;
    pScreen->CreateScreenResources = pHifb->CreateScreenResources;
    pScreen->CloseScreen = pHifb->CloseScreen;
    return (*pScreen->CloseScreen)(pScreen);
}

static Bool HIFBCreateScreenResources(ScreenPtr pScreen)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);
    Bool ret;

    pScreen->CreateScreenResources = pHifb->CreateScreenResources;
    ret = (*pScreen->CreateScreenResources)(pScreen);
    pHifb->CreateScreenResources = pScreen->CreateScreenResources;
    pScreen->CreateScreenResources = HIFBCreateScreenResources;

    if (ret && pHifb->tearfree_active && !pHifb->pDamage) {
        PixmapPtr pRoot = pScreen->GetScreenPixmap(pScreen);
        pHifb->pDamage = DamageCreate(NULL, NULL, DamageReportNone, TRUE, pScreen, pScreen);
        if (pHifb->pDamage && pRoot)
            DamageRegister(&pRoot->drawable, pHifb->pDamage);
    }
    return ret;
}

static void HIFBBlockHandler(ScreenPtr pScreen, void *pTimeout)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);

    pScreen->BlockHandler = pHifb->BlockHandler;
    (*pScreen->BlockHandler)(pScreen, pTimeout);
    pHifb->BlockHandler = pScreen->BlockHandler;
    pScreen->BlockHandler = HIFBBlockHandler;

    if (pHifb->tearfree_active && pHifb->pDamage) {
        RegionPtr reg = DamageRegion(pHifb->pDamage);
        if (RegionNotEmpty(reg)) {
            BoxPtr ext = RegionExtents(reg);
            int x1 = ext->x1 < 0 ? 0 : ext->x1;
            int y1 = ext->y1 < 0 ? 0 : ext->y1;
            int x2 = ext->x2 > (int)pHifb->var.xres ? (int)pHifb->var.xres : ext->x2;
            int y2 = ext->y2 > (int)pHifb->var.yres ? (int)pHifb->var.yres : ext->y2;
            if (x2 > x1 && y2 > y1) {
                TDE2_SURFACE_S src = {0}, dst = {0};
                TDE2_RECT_S rect;
                TDE_HANDLE job;

                src.u32PhyAddr = pHifb->shadow_phys;
                src.u32Stride = pHifb->fix.line_length;
                src.u32Width = pHifb->var.xres;
                src.u32Height = pHifb->var.yres;
                src.enColorFmt = pHifb->tde_fmt;
                src.bAlphaMax255 = HI_TRUE;

                dst = src;
                dst.u32PhyAddr = pHifb->fb_phys;

                rect.s32Xpos = x1;
                rect.s32Ypos = y1;
                rect.u32Width = (HI_U32)(x2 - x1);
                rect.u32Height = (HI_U32)(y2 - y1);

                HI_TDE2_WaitAllDone();
                job = HI_TDE2_BeginJob();
                if (job != HI_ERR_TDE_INVALID_HANDLE) {
                    HI_TDE2_QuickCopy(job, &src, &rect, &dst, &rect);
                    HI_TDE2_EndJob(job, HI_FALSE, HI_TRUE, 100);
                }
            }
            DamageEmpty(pHifb->pDamage);
        }
    }
}

static Bool HIFBSaveScreen(ScreenPtr pScreen, int mode)
{
    return TRUE;
}

static Bool HIFBScreenInit(ScreenPtr pScreen, int argc, char **argv)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    HIFBPtr pHifb = HIFBPTR(pScrn);
    VisualPtr visual;

    pHifb->fb_virt = mmap(NULL, pHifb->fix.smem_len, PROT_READ | PROT_WRITE,
                          MAP_SHARED, pHifb->fb_fd, 0);
    if (pHifb->fb_virt == MAP_FAILED) {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR, "mmap /dev/fb0 failed\n");
        return FALSE;
    }

    HI_SYS_Init();
    if (HI_TDE2_Open() == HI_SUCCESS) {
        pHifb->tde_open = 1;
    } else {
        xf86DrvMsg(pScrn->scrnIndex, X_WARNING, "HI_TDE2_Open failed\n");
    }

    if (pHifb->tde_open) {
        HI_VOID *phys_p = HI_MMZ_New(HIFB_EXA_POOL_SIZE, 4096, NULL, "hifb_exa");
        if (phys_p) {
            pHifb->exa_phys = (uint32_t)(uintptr_t)phys_p;
            pHifb->exa_virt = (uint8_t *)HI_MMZ_Map(pHifb->exa_phys, 0);
            if (pHifb->exa_virt) {
                pHifb->exa_size = HIFB_EXA_POOL_SIZE;
                pHifb->arena_head = malloc(sizeof(MmzBlock));
                pHifb->arena_head->offset = 0;
                pHifb->arena_head->size = HIFB_EXA_POOL_SIZE;
                pHifb->arena_head->free = 1;
                pHifb->arena_head->next = NULL;
            }
        }
        phys_p = HI_MMZ_New(HIFB_XV_BUF_SIZE, 4096, NULL, "hifb_xv");
        if (phys_p) {
            pHifb->xv_phys = (uint32_t)(uintptr_t)phys_p;
            pHifb->xv_virt = (uint8_t *)HI_MMZ_Map(pHifb->xv_phys, 0);
            if (pHifb->xv_virt)
                pHifb->xv_size = HIFB_XV_BUF_SIZE;
        }
        pHifb->shadow_size = 1920u * 1080u * 4u;
        if (pHifb->shadow_size < pHifb->fix.smem_len)
            pHifb->shadow_size = pHifb->fix.smem_len;
        phys_p = HI_MMZ_New(pHifb->shadow_size, 4096, NULL, "hifb_shadow");
        if (!phys_p && pHifb->shadow_size > pHifb->fix.smem_len) {
            pHifb->shadow_size = pHifb->fix.smem_len;
            phys_p = HI_MMZ_New(pHifb->shadow_size, 4096, NULL, "hifb_shadow");
        }
        if (phys_p) {
            pHifb->shadow_phys = (uint32_t)(uintptr_t)phys_p;
            pHifb->shadow_virt = HI_MMZ_Map(pHifb->shadow_phys, 0);
            if (pHifb->shadow_virt) {
                uint32_t init_bytes = pHifb->fix.line_length * pHifb->var.yres;
                if (init_bytes > pHifb->shadow_size)
                    init_bytes = pHifb->shadow_size;
                memcpy(pHifb->shadow_virt, pHifb->fb_virt, init_bytes);
                pHifb->tearfree_active = 1;
            }
        }
    }

    miClearVisualTypes();
    if (!miSetVisualTypes(pScrn->depth, TrueColorMask, pScrn->rgbBits, TrueColor))
        return FALSE;
    if (!miSetPixmapDepths())
        return FALSE;

    if (!fbScreenInit(pScreen,
                      pHifb->tearfree_active ? pHifb->shadow_virt : pHifb->fb_virt,
                      pScrn->virtualX, pScrn->virtualY,
                      pScrn->xDpi, pScrn->yDpi, pScrn->displayWidth,
                      pScrn->bitsPerPixel))
        return FALSE;

    if (pScrn->bitsPerPixel > 8) {
        visual = pScreen->visuals + pScreen->numVisuals;
        while (--visual >= pScreen->visuals) {
            if ((visual->class | DynamicClass) == DirectColor) {
                visual->offsetRed   = pScrn->offset.red;
                visual->offsetGreen = pScrn->offset.green;
                visual->offsetBlue  = pScrn->offset.blue;
                visual->redMask     = pScrn->mask.red;
                visual->greenMask   = pScrn->mask.green;
                visual->blueMask    = pScrn->mask.blue;
            }
        }
    }

    if (!fbPictureInit(pScreen, NULL, 0))
        return FALSE;

    xf86SetBlackWhitePixels(pScreen);

    if (pHifb->tde_open) {
        HIFBExaInit(pScreen);
        HIFBXvInit(pScreen);
    }

    xf86SetBackingStore(pScreen);
    xf86SetSilkenMouse(pScreen);
    miDCInitialize(pScreen, xf86GetPointerScreenFuncs());

    if (!xf86CrtcScreenInit(pScreen))
        return FALSE;
    xf86RandR12SetRotations(pScreen, RR_Rotate_0);
    if (!xf86SetDesiredModes(pScrn))
        return FALSE;

    if (!miCreateDefColormap(pScreen))
        return FALSE;

    pHifb->CreateScreenResources = pScreen->CreateScreenResources;
    pScreen->CreateScreenResources = HIFBCreateScreenResources;
    pHifb->BlockHandler = pScreen->BlockHandler;
    pScreen->BlockHandler = HIFBBlockHandler;
    pHifb->CloseScreen = pScreen->CloseScreen;
    pScreen->CloseScreen = HIFBCloseScreen;
    pScreen->SaveScreen = HIFBSaveScreen;
    pScrn->vtSema = TRUE;
    xf86DrvMsg(pScrn->scrnIndex, X_INFO,
               "TDE2 TearFree double-buffering + VSync %s\n",
               pHifb->tearfree_active ? "enabled" : "disabled");
    return TRUE;
}

static Bool HIFBSwitchMode(ScrnInfoPtr pScrn, DisplayModePtr mode) { return TRUE; }
static void HIFBAdjustFrame(ScrnInfoPtr pScrn, int x, int y) {}
static Bool HIFBEnterVT(ScrnInfoPtr pScrn) { return TRUE; }
static void HIFBLeaveVT(ScrnInfoPtr pScrn) {}
static ModeStatus HIFBValidMode(ScrnInfoPtr pScrn, DisplayModePtr mode, Bool verbose, int flags)
{
    return MODE_OK;
}

static void HIFBFreeScreen(ScrnInfoPtr pScrn)
{
    if (pScrn->driverPrivate) {
        free(pScrn->driverPrivate);
        pScrn->driverPrivate = NULL;
    }
}

static Bool HIFBDriverFunc(ScrnInfoPtr pScrn, xorgDriverFuncOp op, pointer ptr)
{
    xorgHWFlags *flag;
    switch (op) {
    case GET_REQUIRED_HW_INTERFACES:
        flag = (CARD32 *)ptr;
        (*flag) = 0;
        return TRUE;
    default:
        return FALSE;
    }
}

_X_EXPORT DriverRec HIFB = {
    HIFB_VERSION,
    HIFB_DRIVER_NAME,
    HIFBIdentify,
    HIFBProbe,
    HIFBAvailableOptions,
    NULL,
    0,
    HIFBDriverFunc,
    NULL,
    NULL,
    NULL
};

static MODULESETUPPROTO(HIFBSetup);

static XF86ModuleVersionInfo HIFBVersRec = {
    HIFB_DRIVER_NAME,
    MODULEVENDORSTRING,
    MODINFOSTRING1,
    MODINFOSTRING2,
    XORG_VERSION_CURRENT,
    1, 0, 0,
    ABI_CLASS_VIDEODRV,
    ABI_VIDEODRV_VERSION,
    MOD_CLASS_VIDEODRV,
    {0, 0, 0, 0}
};

_X_EXPORT XF86ModuleData hifbModuleData = { &HIFBVersRec, HIFBSetup, NULL };

static pointer HIFBSetup(pointer module, pointer opts, int *errmaj, int *errmin)
{
    static Bool setupDone = FALSE;
    if (!setupDone) {
        setupDone = TRUE;
        xf86AddDriver(&HIFB, module, HaveDriverFuncs);
        return (pointer)1;
    }
    if (errmaj)
        *errmaj = LDR_ONCEONLY;
    return NULL;
}
