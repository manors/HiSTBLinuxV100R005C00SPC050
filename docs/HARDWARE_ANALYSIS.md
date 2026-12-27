# Hi3798MV300 Hardware Analysis & Engineering Notes / 硬件能力与研究记录

[English](#english) | [中文说明](#中文说明)

---

<a name="english"></a>
## English

This document summarizes the verified hardware capabilities, driver mechanisms, known limits, and engineering findings obtained during the 32-bit `armhf` migration and full hardware-acceleration bring-up on **Hi3798MV300** (1 GB RAM / 8 GB eMMC).

### 1. Hardware Capabilities Overview

| Subsystem | Hardware Spec / Capability | Verified Behavior & Notes |
| :--- | :--- | :--- |
| **CPU** | Quad-core ARM Cortex-A53 (`armhf` 32-bit + NEON) | Supports `ondemand` cpufreq scaling; running 32-bit `armhf` on 1 GB RAM cuts pointer/code footprint and avoids 64-bit SDK pointer/alignment bugs. |
| **Memory & MMZ** | 1 GB DDR3 + 400 MB `zram` + SMMU IOMMU | `bootargs_1G`: `mem=1G mmz=ddr,0,0,64M vmalloc=500M`. `64 MB` contiguous DDR MMZ; large video frame buffers use **SMMU** (`4094 MB` virtual space, allocated on demand from system RAM). |
| **Storage (eMMC)** | 8 GB eMMC (`BAH38G`, `7.28 GiB`) | Legacy `p7(64M)` + `p8(512M)` + `p9(6.7G)` merged via `initramfs` into a single `mmcblk0p7` (`7.2G`, `ext4`). |
| **2D Accel (TDE2)** | HiSilicon TDE2 2D engine | `hifb_drv.so` uses a `12 MB` uncached MMZ pool for EXA (`x11perf`: `1530/s` rect, `419/s` copy) and `HI_TDE2_QuickCopy` TearFree compositing. |
| **Video Scaling (TDE2 XVideo)** | `HI_TDE2_MbBlit` HW YUV->RGB + scaling | Exposes `32` Xv ports (`port 62..93`). **Key detail**: `TDE2_MB_COLOR_FMT_MP2_YCbCr420MBP` expects **NV21 (CrCb: V first, U second)**. |
| **Video Decode (VDEC/VFMW/VPSS)** | H.264 / HEVC HW decode (`HI_MPI_VDEC`) | `1080p` single-stream benchmark **`114.6 fps`**; default **`16` concurrent channels** (16x `704x576@25fps` RTSP + Xv uses ~`5%` CPU per `mpv`). |
| **Video Encode (VENC)** | H.264 HW encode (`HI_UNF_VENC` + `hi_jpge`/`hi_venc`) | `ffmpeg` `h264_hisi` encoder; full-HW 1080p transcode measured at **`35 fps` (`1.70x` real-time)**. |
| **Display (HDMI / HIFB GP0)** | HDMI 2.0 TX + `GP0` graphic layer | HDMI physical output up to **`3840x2160@60`** (4K); `GP0` graphic layer hardware input limit is **`1920x1080`**, hardware-upscaled to 4K via ZME. |
| **Wireless & BT** | RTL8822BS (SDIO Wi-Fi + UART/HCI BT) | Requires BT firmware/init coordination; SDIO Wi-Fi handles 16 concurrent RTSP TCP streams reliably. |

---

### 2. Key Findings & Mechanisms

#### 2.1 Why Migrate from 64-bit to 32-bit `armhf`
1. **Insufficient 64-bit SDK Testing**: Legacy HiSilicon STB SDK user/kernel `ioctl` structs contain 32-bit pointer assumptions, causing `AO_SND_GetAlsaTrackDelayMs` NULL pointer errors and `Unhandled fault: alignment fault` under 64-bit.
2. **1 GB RAM Efficiency**: With only `955.9 MiB` usable RAM, 32-bit `armhf` halves pointer size and lowers resident memory across Xorg/LXDE/FFmpeg/`mpv`.

#### 2.2 VDEC Concurrency Limit & Memory Mechanism
- **Static Driver Cap (`HI_VDEC_MAX_INSTANCE_NEW`)**:
  Defined in [source/msp/drv/include/hi_drv_vdec.h](../source/msp/drv/include/hi_drv_vdec.h#L45-L49):
  - **`16`** channels by default (`vdec00` ~ `vdec15`);
  - **`36`** channels when `HI_NVR_SUPPORT` is enabled.
- **Time-Sliced Hardware Scheduling**: Underneath there is a single VDEC/VFMW decoder core + VPSS post-processor scheduled across active channels by `HI_VDEC_Task` and `HI_VPSS_P+`. Total pixel throughput is the real compute bottleneck (16x `704x576@25fps` < 3x `1080p@30`).
- **SMMU Dynamic Frame Store (DFS)**: Each channel's `4 MB` stream buffer and reference frames are allocated via SMMU from normal Linux RAM (16x `704x576` used `352 MB` SMMU), without consuming the `64 MB` DDR MMZ pool.

#### 2.3 VDEC Concurrent Exit Oops & Printk Flood Fixes (`hi_vdec.ko`)
1. **Concurrent Close/SIGKILL Oops (`Oops: 805` in `BUFMNG_Destroy`)**:
   - In [drv_vdec_buf_mng.c](../source/msp/drv/vdec/vdec_v2.0/drv_vdec_buf_mng.c), `BUFMNG_Destroy` unlocked `s_stBMParam.stSem` after `BUFMNG_FIND_INST`, then later re-acquired it with interruptible `down_interruptible` before `list_del`. Concurrent `mpv` exits or `pkill -9` triggered double `list_del` and NULL pointer dereferences.
   - **Fix**: Use uninterruptible `down(&s_stBMParam.stSem)` and atomically find + `list_del` + decrement `u16InstNum` within that single critical section (keeping `BUFMNG_SetUserAddr` untouched).
2. **SEI/Userdata Printk Flood Lockup**:
   - Streams containing SEI triggered `USRDATA_Put` -> `BUFMNG_GetWriteBuffer(HI_INVALID_HANDLE)` -> `BUFMNG_ASSERT_RETURN` flooding `115200` baud `ttyAMA0` and locking up the CPU.
   - **Fix**: Guard `HI_INVALID_HANDLE` in [drv_vdec_usrdata.c](../source/msp/drv/vdec/vdec_v2.0/drv_vdec_usrdata.c) (`USRDATA_Put`) and return `HI_ERR_BM_INVALID_PARA` silently when `pstInst == HI_NULL` in `BUFMNG_GetWriteBuffer`.

#### 2.4 TDE2 XVideo Chroma Order & Multi-Port Scaling
- **NV21 (CrCb) Order**: `HI_TDE2_MbBlit` with `TDE2_MB_COLOR_FMT_MP2_YCbCr420MBP` expects **V first, U second (NV21)**. Writing UV (NV12) swaps red and blue channels.
- **32 Xv Ports**: `mpv --vo=xv` grabs one Xv port exclusively. Expanding `adapt->nPorts` in [hifb_drv.c](../custom/xf86-video-hifb/hifb_drv.c) from `1` to `32` (reusing the single `hifb_xv` staging buffer) enables all 16 `mpv` windows to use TDE2 hardware scaling simultaneously, leaving ~`23%` idle CPU.

#### 2.5 GP0 1080p Graphic Limit, 4K Adaptation & RandR 1.2
- **GP0 Max Input `1920x1080`**: Per `drv_hifb_adp.c`, `GP0` supports up to `1920x1080`. Calling `FBIOPUT_VSCREENINFO` for `3840x2160` returns `-1 (EPERM)` and corrupts the screen. On 4K displays, `HI_UNF_DISP_SetFormat` sets physical HDMI to `3840x2160@60` (`VIC=97`, `HDMI2.0`) while `/dev/fb0` and Xorg cap at `1920x1080`, upscaled by `GP0` ZME.
- **Preventing Black Screens & Color Swaps in `xrandr`/`lxrandr`**:
  1. Cache HDMI EDID capabilities once in `HIFBPreInit` instead of calling `HI_UNF_HDMI_Open`/`Close`/`DeInit` inside `get_modes` (which resets HDMI PHY and blanks the screen for 1-2s on every `xrandr` query).
  2. Avoid calling `HI_UNF_DISP_SetFormat` at runtime across CEA/VESA timings while `HIFB_Fb0` is active (which caused VDP/HDMI blue-green channel swaps). Keeping physical HDMI timing fixed and scaling via `HI_UNF_DISP_SetVirtualScreen` + `FBIOPUT_VSCREENINFO` avoids both black screens and color corruption.

#### 2.6 TearFree Compositing
- `HIFBBlockHandler` copies damaged regions from offscreen `hifb_shadow` (SMMU) to `fb0` via `HI_TDE2_QuickCopy`, eliminating tearing; blocking on `FBIOGET_VBLANK_HIFB` inside `BlockHandler` must be avoided as it causes severe window-drag stutter.

#### 2.7 Why Private SDK Interfaces Instead of VA-API / VDPAU / V4L2-M2M
- The HiSilicon 4.4 BSP does not implement Linux DRM/KMS, VA-API, VDPAU, or V4L2-M2M. Therefore `custom/` bridges FFmpeg (`h264_hisi`, `hevc_hisi`, `h264_hisi` encoder) and Xorg (`xf86-video-hifb`) directly to `HI_MPI_VDEC`, `HI_UNF_VENC`, `HI_TDE2`, and `HI_FB`.

#### 2.8 Audio (`hi_aiao` / ALSA) 64-bit Bugs & Rationale for `armhf`
- Under `arm64`, `hiaiao_card.c` allocated `platform_device_alloc("hisi-sndcard", -1)` without `of_dma_configure`, and `hiaiao_dma.c` (`hi_dma_mmap`) used `pgprot_noncached` (Device memory on arm64) instead of `pgprot_writecombine` (Normal-NC), causing `Unhandled fault: alignment fault (0x92000061)` in user-space ALSA `memcpy`; `AO_SND_GetAlsaTrackDelayMs` also hit a NULL pointer dereference. Migrating user-space to 32-bit `armhf` eliminated pointer/alignment incompatibilities across the vendor SDK.

#### 2.9 RTL8822BS Wi-Fi/BT & Kernel Config Findings
- **Hung Task Panic**: `CONFIG_BOOTPARAM_HUNG_TASK_PANIC=y` triggered a 120s kernel panic because `rtl8822bs` `RTW_XMIT_THREAD` sleeps in uninterruptible wait when idle; disabled in defconfig.
- **Bluetooth Firmware Regression**: `hi3798-bt.service` uses `rtk_hciattach` (`3.1.390bad8`, `rtk_h5`) with `/lib/firmware/rtlbt/rtl8822b_fw` and `rtl8822b_config`. Installing Debian's `firmware-realtek` overwrote `/lib/firmware/rtl_bt/rtl8822b_fw.bin` (51176 bytes, incompatible with the legacy UART config) and broke Bluetooth init until the matched firmware was restored.
- **Kernel Telemetry & USB**: Enabled `CONFIG_TASKSTATS`, `CONFIG_TASK_DELAY_ACCT`, `CONFIG_TASK_XACCT`, and `CONFIG_TASK_IO_ACCOUNTING` so `/proc/<pid>/io` works in `htop 3.0.5`; `CONFIG_USB_UAS` was omitted as the board only exposes USB 2.0 ports.

#### 2.10 Desktop & Application Notes (LXDE, Onboard, FreeRDP)
- **Memory & Font Fixes**: Installing `fonts-wqy-zenhei` fixed missing Chinese glyphs and "barcode" font corruption during early EXA bring-up; switching from Openbox + `tint2` + `pasystray` to LXDE (`volumealsa`) saved ~55 MB RAM.
- **LXPolkit & Onboard**: Clearing `polkit/command=` in `/root/.config/lxsession/LXDE/desktop.conf` removes the `"No session for pid ..."` error; `onboard` auto-show requires `at-spi2-core`, `libatk-adaptor`, and `python3-pyatspi`.
- **FreeRDP**: `xfreerdp` 2.3.0 is compiled with `WITH_ALSA=ON` and `WITH_PULSE=OFF`, avoiding PulseAudio overhead.

#### 2.11 Bootloader (`fastboot` / BL31) & BootROM TTL Recovery
- **Stock Android Entry**: Brand-new boards ship with **Android** by default; connecting via UART TTL (`115200 8N1`) provides direct **`root` shell** access out of the box to inspect/back up the board before flashing.
- **Boot Chain**: `BootROM` -> `p1(boot)` (HiSilicon `fastboot`, customized U-Boot) -> `p2(bootargs)` -> `p6(kernel)` (FIP containing `BL31` built with `SPD=none DISABLE_TEE=1` + `uImage` + appended DTB; omitting `SPD=none DISABLE_TEE=1` hangs BL31 at `Error initializing runtime service tspd_fast` / `Entry point address = 0x0`).
- **Partition Layout Migration**: Stock Android firmware used 15+ eMMC partitions (`p1`..`p13` + `system`/`userdata`). This project simplifies it in `p2(bootargs)` to 7 partitions: `1M(boot),1M(bootargs),4M(baseparam),4M(pqparam),4M(logo),40M(kernel),-(debian)` (~7.1 GiB rootfs).
- **TTL Brick Recovery**: Based on [`bootstrap.c`](../source/boot/fastboot/common/bootstrap.c) (`CONFIG_BOOTROM_SUPPORT` / `SELF_BOOT_TYPE_UART`) and [`cmd_load.c`](../source/boot/fastboot/common/cmd_load.c) (`loady`), recovery works at two levels:
  1. When `fastboot#` is intact: `loady <addr>` (YMODEM over TTL at `115200 8N1`) + `mmc write` or `bootm`.
  2. When `p1(boot)` is completely erased/bricked: on non-OTP-CA-locked boards, on-chip BootROM accepts `fastboot-burn.bin` directly into DDR over UART0 via HiSilicon `HiTool` (serial mode) or `HiPro-serial.exe`.
  - **CA / Secure Boot Incompatibility**: Commercial boards with OTP **ADVCA / Secure Boot** fused (`CONFIG_BOOTROM_CA_SUPPORT` / `CONFIG_SUPPORT_CA`) enforce signature verification in BootROM and Fastboot. Unsigned `fastboot-burn.bin` and `hi_kernel.bin` from this project will be rejected and are **not applicable** to CA-locked boards (check UART boot logs for `ADVCA` / `CONAX` / `NAGRA` / `VERIMATRIX` / `TEE` indicators before flashing).

---

### 3. Hardware Decode / Encode Exploration & Porting Guide (`Hi3798MV300H` / Similar Boards)

#### 3.1 MMZ & Framebuffer VRAM Evolution
- **Bootargs `mmz` history**:
  - Stock vendor firmware originally allocated `mmz=ddr,0,0,256M`.
  - Early bring-up shrunk it to `mmz=ddr,0,0,32M` to maximize Linux RAM (note: [`hi3798mv200.dts`](../source/kernel/linux-4.4.y/arch/arm64/boot/dts/hisilicon/hi3798mv200.dts#L58) still retains `32M`, overridden by `p2(bootargs)`).
  - For 4K HDMI / TDE2 EXA headroom, **`p2(bootargs)` was expanded to `mmz=ddr,0,0,64M`**.
- **Framebuffer VRAM (`hi_fb`)**:
  - [`debian/overlay/etc/modprobe.d/hi_fb.conf`](../debian/overlay/etc/modprobe.d/hi_fb.conf) sets `options hi_fb video="hifb:vram0_size:17000"` (~`16.6 MB`), which is required for `1920x1080` `32bpp ARGB8888` double-buffering (`1920 * 1080 * 4 * 2 ≈ 16.59 MB`). Without it, `hi3798-hdmi-mode` may fall back to `16bpp` or fail under `32bpp` GFX loads.
- **SMMU separation**: Large video decode/encode frame stores and the `hifb_shadow` offscreen buffer use **SMMU** (`4094 MB` virtual space from normal Linux RAM), not the `64 MB` contiguous DDR MMZ pool.

#### 3.2 Hardware Decode (`HI_MPI_VDEC`) — [`hisi_vdec.c`](../custom/ffmpeg-hisi/hisi_vdec.c)
- **Call Sequence**:
  1. `HI_SYS_Init()` -> `HI_MPI_VDEC_Init()`.
  2. `HI_MPI_VDEC_AllocChan(&hVdec, &openOpt)` with `CAP_LEVEL_4096x2160` (>1080p) or `CAP_LEVEL_FULLHD`.
  3. `HI_MPI_VDEC_SetChanAttr`: `HI_UNF_VCODEC_TYPE_H264` or `HI_UNF_VCODEC_TYPE_HEVC`, `u32ErrCover = 100`, `u32Priority = 15`.
  4. `HI_MPI_VDEC_ChanBufferInit(hVdec, 4 * 1024 * 1024, HI_INVALID_HANDLE)`.
  5. `HI_MPI_VDEC_CreatePort` -> `SetPortType(VDEC_PORT_TYPE_MASTER)` -> `SetPortAttr(eFormat = HI_DRV_PIX_FMT_NV12)` -> `EnablePort`.
  6. Enable `HI_MPI_VDEC_SetLowDelay` when `AV_CODEC_FLAG_LOW_DELAY` is set -> `HI_MPI_VDEC_ChanStart`.
- **Implementation Notes**: Feed ES data in `<= 256 KB` chunks via `ChanGetBuffer`/`ChanPutBuffer`; inject Annex-B `extradata` on init if present. Single-stream 1080p decode benchmark: **`114.6 fps`**.

#### 3.3 Hardware Encode (`HI_UNF_VENC` / `venc_v2.0`) — [`hisi_venc.c`](../custom/ffmpeg-hisi/hisi_venc.c)
- **Hardware Limits**: **H.264 and JPEG only** (no HEVC hardware encode); max input **`1920x1088` (`VEDU_CAP_LEVEL_1080P`)**. 1080p full-HW transcode measured at **`35 fps` (`1.70x` real-time)**.
- **Call Sequence**:
  1. `HI_SYS_Init()` -> `HI_UNF_VENC_Init()` -> `HI_UNF_VENC_GetDefaultAttr`.
  2. Configure `HI_UNF_VCODEC_TYPE_H264`, cap level (`D1`/`720P`/`FULLHD`), profile (`BASELINE`/`MAIN`/`HIGH`), `u32StrmBufSize = max(w*h*2, 1 MB)`, `u32TargetBitRate`, `u32Gop`, `u32MinQp`/`u32MaxQp`, `bQuickEncode` -> `HI_UNF_VENC_Create`.
  3. Allocate `4` cached MMZ input buffers (`HI_MMZ_New` + `HI_MMZ_Map(phys, 1)`); cycle them via `QueueFrame` / `DequeueFrame` with a 16-entry PTS FIFO.
- **Tuning**: Embedded VEDU favors real-time low power; give ~`20–40%` higher bitrate than `libx264` for comparable quality (1080p ≥ 5 Mbps, 720p ≥ 3 Mbps).

#### 3.4 Integration Notes (`mpv`, `FreeRDP`, Linker Quirks)
- **`mpv`**: `/etc/mpv/mpv.conf` defaults to `vo=xv`, `vd=lavc:h264_hisi,lavc:hevc_hisi,`, `ao=alsa`.
- **`FreeRDP` (`h264_ffmpeg.c`)**: Calls `avcodec_find_decoder_by_name("h264_hisi")` + `AV_CODEC_FLAG_LOW_DELAY`. For daily desktop/text work, **`GFX RFX (32 bpp)`** is smoother and sharper than `AVC420` because RFX updates dirty tiles directly in `32bpp` (matching `fb0` `ARGB8888` via TDE2 EXA with zero CPU `YUV->RGB` conversion). Use `AVC420` mainly for full-screen video inside RDP.
- **Linker Flag**: `libhi_msp.so` / `libhi_common.so` omit indirect `DT_NEEDED` libraries (`-lpthread -ldl -lrt -lm`, internal `jpeg_*` symbols). Always link with `-Wl,--allow-shlib-undefined` (including FreeRDP `CMAKE_EXE_LINKER_FLAGS` / `CMAKE_SHARED_LINKER_FLAGS`).

#### 3.5 Porting Checklist for `Hi3798MV300H` & Similar SoCs
1. **Keep stock `p1(boot)` (`fastboot`)**: Do not overwrite MV300H `p1` with MV300 `fastboot-burn.bin` (register/power-domain revisions may differ). Capture full TTL boot log, check CA/Secure Boot status, and back up all stock partitions first.
2. **Test kernel in RAM (`bootm`)**: Boot `hi_kernel.bin` in RAM from `fastboot#` (`loady` / `tftp` / `fatload usb 0`) before flashing `p6`. Verify `/dev/hi_vdec`, `/dev/hi_venc`, `/dev/hi_tde`, and `/dev/fb0`.
3. **Check `MMZ` & `vram0_size`**: Ensure `bootargs` has `mmz=ddr,0,0,64M`, `/etc/modprobe.d/hi_fb.conf` sets `vram0_size:17000`, and `fbset -i` reports `32bpp`.
4. **Adapt Wi-Fi/BT**: Check `lsmod` / `dmesg` for the board's wireless chip (e.g. `MT7668` boards can pull `source/component/wifi/drv/sdio_mt7668bs/` from upstream `HiSTBLinuxV100R005C00SPC060` and enable `CONFIG_WIRELESS_EXT`/`CONFIG_WEXT_PRIV`).
5. **Reuse `armhf` Debian 11 rootfs**: Once the kernel and `/dev/hi_*` nodes are working, the `hi3798mv300-armhf-debian11-rootfs` tarball (LXDE, `hifb_drv.so`, `ffmpeg-hisi`, `freerdp-hisi`, `mpv`) can be reused directly.


#### 3.6 `Hi3798MV300H` / `Hi3798MV310` (chipid `0x0037980300`) Board Notes
Some STBs sold as "Hi3798MV300H" (e.g. Skyworth M301H, board `the06`) actually report chipid `0x0037980300` (`_HI3798MV310`), not `_HI3798MV300` (`0x0037980210`). On such boards:
- **VDEC / VFMW does not work with the SPC050 stack**: the in-tree `hi_vfmw.ko` (vfmw_v5.0 `product/Hi3798MV200`, VDH HAL V5R2C1 + HiSCDV300) fails on this silicon: `vdec_test` logs `SCD[0] ResetSCD ERROR!!!`, `VDMHAL_V5R2C1_GlbResetX VdhId 0 failed!` and an SMMU read error whose address equals the ScdMsg buffer address `<< 2` (the MV310 SCD is word-addressed; the vendor 3.18 `hi3798mv310` kernel shipped `HiVDHFMWV500R001-98MV310-TAG01` with VDH V5R6C1 + SCDV300C01). Making the down-message / up-message / list addresses word addresses stops the SMMU fault but the SCD stays `BUSY` and decodes 0 frames.
- **Ethernet (`hieth`) needs the MV310 driver**: the in-tree SPC050 `hieth` driver does not know `_HI3798MV310` (its internal-FEPHY reset falls into the wrong LDO branch) and the in-tree `hisilicon` PHY driver has no entry for the MV310 internal FEPHY (`s28v113`, PHY ID `0x20669903`), so `eth0` never appears (`hieth: connect to port[0] PHY failed!`). [`custom/hieth-mv310`](../custom/hieth-mv310/README.md) packages the MV310 SDK `hi_eth` driver as an out-of-tree module (`hi_eth_mv310.ko`); loading it attaches PHY 2 (`HiSilicon Festa s28v113`) and creates `eth0`.

---

<a name="中文说明"></a>
## 中文说明

本文档整理了在 **Hi3798MV300**（1 GB 内存 / 8 GB eMMC）开发板上进行 32 位 `armhf` 迁移与全链路硬件加速适配过程中实测验证的硬件规格、驱动机制、已知限制与关键踩坑记录。

### 1. 硬件能力总览

| 子系统 | 硬件规格 / 能力 | 实测表现与说明 |
| :--- | :--- | :--- |
| **CPU** | 四核 ARM Cortex-A53（`armhf` 32 位 + NEON） | 支持 `ondemand` 调频；1 GB 内存下跑 32 位 `armhf` 相比 64 位大幅节省指针与代码段内存，且避开海思 SDK 64 位指针截断/对齐问题。 |
| **内存与 MMZ** | 1 GB DDR3 + 400 MB `zram` + SMMU IOMMU | `bootargs_1G`: `mem=1G mmz=ddr,0,0,64M vmalloc=500M`。连续物理 DDR MMZ 为 `64 MB`；视频解码帧存等大块缓冲走 **SMMU**（`4094 MB` 虚拟空间，按需从系统内存分配）。 |
| **存储 (eMMC)** | 8 GB eMMC（`BAH38G`，`7.28 GiB`） | 原分区 `p7(64M)` + `p8(512M)` + `p9(6.7G)` 已通过 `initramfs` 合并为单一 `mmcblk0p7`（`7.2G`，`ext4`）。 |
| **2D 加速 (TDE2)** | 海思 TDE2 硬件 2D 引擎 | `hifb_drv.so` 使用 `12 MB` uncached MMZ 池做 EXA 离屏加速（`x11perf`: `1530/s` 矩形填充、`419/s` 拷贝）及 `HI_TDE2_QuickCopy` TearFree 合成。 |
| **视频缩放 (TDE2 XVideo)** | `HI_TDE2_MbBlit` 硬件 YUV->RGB + 缩放 | 暴露 `32` 个 Xv 端口（`port 62..93`）。**关键特性**：`TDE2_MB_COLOR_FMT_MP2_YCbCr420MBP` 要求交错色度为 **NV21（CrCb：V 在前、U 在后）**。 |
| **视频硬解 (VDEC/VFMW/VPSS)** | H.264 / HEVC 硬件解码（`HI_MPI_VDEC`） | `1080p` 单路解码实测 **`114.6 fps`**；默认配置支持最多 **`16` 路**并发（实测 16 路 `704x576@25fps` 监控同时硬解 + Xv 渲染，单路 `mpv` CPU 约 `5%`）。 |
| **视频硬编 (VENC)** | H.264 硬件编码（`HI_UNF_VENC` + `hi_jpge`/`hi_venc`） | `ffmpeg` `h264_hisi` 编码器，1080p 全硬件转码实测 **`35 fps`（`1.70x` 实时）**。 |
| **显示输出 (HDMI / HIFB GP0)** | HDMI 2.0 物理输出 + `GP0` 图形层 | HDMI 物理输出最高 **`3840x2160@60`**（4K）；但 `GP0` 图形层硬件输入上限为 **`1920x1080`**，4K 屏下由 `GP0` 硬件 ZME 自动放大至 `3840x2160`。 |
| **无线与蓝牙** | RTL8822BS（SDIO Wi-Fi + UART/HCI BT） | 需先完成蓝牙初始化/固件协调，SDIO Wi-Fi 可稳定工作；支持同时拉取多路 RTSP TCP 流。 |

---

### 2. 关键硬件机制与踩坑记录

#### 2.1 为什么从 64 位迁移到 32 位 `armhf`
1. **SDK 64 位兼容性不足**：海思早期 STB SDK 用户态与内核态 `ioctl` 结构体中存在多处 32 位指针假设，64 位下易出现音频 `AO_SND_GetAlsaTrackDelayMs` 空指针及 `Unhandled fault: alignment fault`。
2. **1 GB 内存性价比**：板子总内存仅 `955.9 MiB`，切换至 32 位 `armhf` Debian 后进程指针减半、常驻内存占用显著下降，实测 16 路 `mpv` 硬解并发时仍可稳定保留可用内存。

#### 2.2 VDEC 硬解并发路数上限与内存机制
- **驱动静态上限（`HI_VDEC_MAX_INSTANCE_NEW`）**：
  在 [source/msp/drv/include/hi_drv_vdec.h](../source/msp/drv/include/hi_drv_vdec.h#L45-L49) 中：
  - 未开启 `HI_NVR_SUPPORT` 时上限为 **`16`** 路（`vdec00` ~ `vdec15`）；
  - 开启 `HI_NVR_SUPPORT` 时为 **`36`** 路。
- **硬件调度机制**：底层为单套 VDEC/VFMW 解码引擎 + VPSS 后处理单元，由内核线程 `HI_VDEC_Task` 和 `HI_VPSS_P+` 对所有活动通道做**时分复用调度**。实际吞吐瓶颈取决于总像素率（16 路 `704x576@25fps` < 3 路 `1080p@30` 的总像素量）。
- **SMMU 动态帧存（DFS）**：VDEC 码流缓冲（每路 `4 MB`）与参考帧通过 SMMU 从 Linux 普通内存按需分配（16 路 `704x576` 实测占用 `352 MB` SMMU），不占用 64 MB 连续 DDR MMZ。

#### 2.3 VDEC 驱动并发崩溃与串口刷屏修复（`hi_vdec.ko`）
1. **多路同时退出内核 Oops（`Oops: 805` at `BUFMNG_Destroy`）**：
   - 原驱动在 [drv_vdec_buf_mng.c](../source/msp/drv/vdec/vdec_v2.0/drv_vdec_buf_mng.c) 中先调用 `BUFMNG_FIND_INST` 查找节点并解锁，直到释放 MMZ 后才重新用 `down_interruptible` 加锁并 `list_del`。多路 `mpv` 同时退出或被 `pkill -9`（`SIGKILL` 打断 `down_interruptible`）时发生重复 `list_del` 导致空指针解引用。
   - **修复**：在 `BUFMNG_Destroy` 中改用不可打断的 `down(&s_stBMParam.stSem)`，在同一个临界区内原子查找并 `list_del` 摘除节点后再释放资源（注意保留 `BUFMNG_SetUserAddr` 原逻辑，不可误摘除）。
2. **SEI / 用户数据导致串口 `printk` 刷屏卡死**：
   - 摄像头流携带 SEI 时，`USRDATA_Put` 在 `hBuf == HI_INVALID_HANDLE` 情况下仍调用 `BUFMNG_GetWriteBuffer`，触发 `BUFMNG_ASSERT_RETURN` 每秒输出上千条串口日志，拖死 115200 波特率 `ttyAMA0` 与 CPU。
   - **修复**：在 [drv_vdec_usrdata.c](../source/msp/drv/vdec/vdec_v2.0/drv_vdec_usrdata.c) 的 `USRDATA_Put` 入口校验有效 `hBuf`，并在 `BUFMNG_GetWriteBuffer` 遇到 `pstInst == HI_NULL` 时静默返回 `HI_ERR_BM_INVALID_PARA`。

#### 2.4 TDE2 XVideo 色彩通道与多端口特性
- **TDE2 YUV 色度排列**：`HI_TDE2_MbBlit` 使用 `TDE2_MB_COLOR_FMT_MP2_YCbCr420MBP` 时，硬件要求交错色度平面为 **NV21（V 在前、U 在后）**；若按 NV12（U 在前、V 在后）写入，会导致红蓝通道对调（纯蓝变纯红）。
- **XVideo 端口数量**：`mpv --vo=xv` 启动时会独占抢占一个 Xv 端口。将 [hifb_drv.c](../custom/xf86-video-hifb/hifb_drv.c) 中 `adapt->nPorts` 从 `1` 扩展到 `32` 后（复用同一块 `hifb_xv` staging buffer，不额外占显存），16 路 `mpv` 可全部走 TDE2 硬件缩放，系统 CPU 从打满降至保留约 `23%` 空闲。

#### 2.5 显示层（GP0）、4K 适配与 RandR 切换限制
- **GP0 图形层硬件上限为 `1920x1080`**：
  - 查阅 `source/msp/drv/hifb/adp/hifb_v2_0/drv_hifb_adp.c` 可知，Hi3798MV300 图形层 `GP0` 最大输入为 `1920x1080`。强行对 `/dev/fb0` 调用 `FBIOPUT_VSCREENINFO` 设置 `3840x2160` 会返回 `-1 (EPERM)` 导致花屏。
  - **正确方案**：接 4K 显示器时，HDMI 物理输出由 `HI_UNF_DISP_SetFormat` 设为 `3840x2160@60`（VIC=97，`HDMI2.0`），`/dev/fb0` 与 Xorg 上限锁定 `1920x1080`，由 `GP0` 硬件 ZME 放大铺满 4K 屏。
- **动态切换分辨率防黑屏与防偏色**：
  1. 在 `xrandr` 查询阶段不能反复调用 `HI_UNF_HDMI_Open`/`Close`/`DeInit`，否则每次打开 `lxrandr` 都会重置 HDMI PHY 导致黑屏 1~2 秒；应在 `HIFBPreInit` 中缓存 EDID 能力。
  2. 在 `HIFB_Fb0` 激活状态下频繁调用 `HI_UNF_DISP_SetFormat` 在 CEA（`640x480`/`720p`）与 VESA（`800x600`/`1024x768`）之间切换，会触发 `VDP`/HDMI 输出通路色彩通道错位（蓝绿对调、紫色背景变橙色）。保持物理 HDMI 时序不变、仅通过 `HI_UNF_DISP_SetVirtualScreen` + `FBIOPUT_VSCREENINFO` 由硬件缩放器切换桌面分辨率即可彻底避免黑屏与偏色。

#### 2.6 TearFree 与拖动流畅度
- 在 `HIFBBlockHandler` 中对整个脏区使用离屏 `hifb_shadow`（SMMU）执行 `HI_TDE2_QuickCopy` 到 `fb0`，可消除窗口拖动撕裂；但**不能**在 `BlockHandler` 里做阻塞式 `FBIOGET_VBLANK_HIFB` 等待，否则会导致拖动窗口严重卡顿。

#### 2.7 为何采用海思私有 SDK 接口而非 VA-API / VDPAU / V4L2-M2M
- 海思 4.4 BSP 未实现标准的 Linux DRM/KMS、VA-API、VDPAU 或 V4L2-M2M 框架，因此 `custom/` 直接桥接 `HI_MPI_VDEC`、`HI_UNF_VENC`、`HI_TDE2` 与 `HI_FB`，为 FFmpeg（`h264_hisi`、`hevc_hisi`、`h264_hisi` 编码器）及 Xorg（`xf86-video-hifb`）提供硬解/硬编/2D 加速。

#### 2.8 音频（`hi_aiao` / ALSA）64 位 Bug 与迁移 `armhf` 的原因
- 在 `arm64` 用户态下，`hiaiao_card.c` 调用 `platform_device_alloc("hisi-sndcard", -1)` 时缺少 `of_dma_configure`，且 `hiaiao_dma.c`（`hi_dma_mmap`）使用 `pgprot_noncached`（在 arm64 上映射为 Device 内存）而非 `pgprot_writecombine`（Normal-NC），导致用户态 ALSA `memcpy` 触发 `Unhandled fault: alignment fault (0x92000061)`；同时 `AO_SND_GetAlsaTrackDelayMs` 存在空指针解引用。统一迁移至 32 位 `armhf` 后彻底规避了海思私有 SDK 的 64 位指针/对齐兼容问题。

#### 2.9 RTL8822BS Wi-Fi/蓝牙与内核配置要点
- **Hung Task Panic 修复**：`CONFIG_BOOTPARAM_HUNG_TASK_PANIC=y` 会因 `rtl8822bs` 的 `RTW_XMIT_THREAD` 在空闲时处于不可中断睡眠超过 120 秒而触发内核 panic，已在 defconfig 中关闭。
- **蓝牙固件冲突**：`hi3798-bt.service` 使用 `rtk_hciattach`（`3.1.390bad8`，`rtk_h5` 协议）加载 `/lib/firmware/rtlbt/rtl8822b_fw` 与 `rtl8822b_config`。Debian 的 `firmware-realtek` 包会覆盖 `/lib/firmware/rtl_bt/rtl8822b_fw.bin`（51176 字节，与旧版 UART config 不兼容）导致蓝牙初始化失败，恢复匹配固件后即可正常工作。
- **内核统计与 USB**：开启了 `CONFIG_TASKSTATS`、`CONFIG_TASK_DELAY_ACCT`、`CONFIG_TASK_XACCT`、`CONFIG_TASK_IO_ACCOUNTING`，使 `htop 3.0.5` 可正常显示 `/proc/<pid>/io`；因板载仅引出 USB 2.0 接口，未启用 `CONFIG_USB_UAS`。

#### 2.10 桌面环境与应用适配记录（LXDE / Onboard / FreeRDP）
- **字体与内存优化**：安装 `fonts-wqy-zenhei` 解决了早期 EXA 调试期间中文缺字及“条形码”花字问题；桌面由 Openbox + `tint2` + `pasystray` 切换至 LXDE（`volumealsa`）后节省约 55 MB 内存。
- **LXPolkit 与 Onboard**：在 `/root/.config/lxsession/LXDE/desktop.conf` 清空 `polkit/command=` 可消除 `"No session for pid ..."` 报错；`onboard` 输入框自动弹出依赖 `at-spi2-core`、`libatk-adaptor` 与 `python3-pyatspi`。
- **FreeRDP**：`xfreerdp` 2.3.0 以 `WITH_ALSA=ON`、`WITH_PULSE=OFF` 编译，无需 PulseAudio 即可支持远程桌面音频。

#### 2.11 Bootloader（`fastboot` / BL31）与 BootROM TTL 救砖机制
- **全新原厂 Android 接入**：全新主板默认预装 **Android 系统**，通过 UART TTL（`115200 8N1`）接入后即可直接获得 **`root` 权限**，便于在刷机前备份原机分区与检查环境。
- **启动链**：`BootROM` -> `p1(boot)`（海思定制 U-Boot `fastboot`）-> `p2(bootargs)` -> `p6(kernel)`（FIP 镜像：以 `SPD=none DISABLE_TEE=1` 编译的 `BL31` + `uImage` + 追加 DTB；若遗漏 `SPD=none DISABLE_TEE=1` 会导致 BL31 卡死在 `Error initializing runtime service tspd_fast` / `Entry point address = 0x0`）。
- **分区表重构**：原厂 Android 固件通常采用 15+ 分区结构（`p1`~`p13` + `system`/`userdata`）；本项目在 `p2(bootargs)` 中精简合并为 7 分区：`1M(boot),1M(bootargs),4M(baseparam),4M(pqparam),4M(logo),40M(kernel),-(debian)`（约 7.1 GiB 根分区）。
- **TTL 串口救砖机制**：基于 [`bootstrap.c`](../source/boot/fastboot/common/bootstrap.c)（`CONFIG_BOOTROM_SUPPORT` / `SELF_BOOT_TYPE_UART`）与 [`cmd_load.c`](../source/boot/fastboot/common/cmd_load.c)（`loady`），支持两级串口恢复：
  1. `fastboot#` 未损坏时：TTL（`115200 8N1`）下使用 `loady <addr>`（YMODEM）配合 `mmc write` / `bootm` 即可恢复内核与系统。
  2. `p1(boot)` 彻底损坏或 eMMC 全空时：在未熔断 OTP 安全启动（`advca`）锁的主板上，片内 BootROM 可直接通过 UART0 握手（`HiTool` 串口模式或 `HiPro-serial.exe`）将 `fastboot-burn.bin` 加载进 DDR 启动并重建全部分区。
  - **CA / 高安固件不适用警告**：若主板已在 OTP 中熔断开启 **ADVCA / 安全启动**（`CONFIG_BOOTROM_CA_SUPPORT` / `CONFIG_SUPPORT_CA`），BootROM 与 Fastboot 会强制校验签名并拒绝所有未签名镜像（包括未签名的 `fastboot-burn.bin` 与 `hi_kernel.bin`），本方案及 TTL 救砖均**不适用**。刷机前请先检查串口启动日志是否包含 `ADVCA` / `CONAX` / `NAGRA` / `VERIMATRIX` / `TEE` 等校验提示。

---

### 3. 硬解 / 硬编探索记录与跨板移植指南（`Hi3798MV300H` 及类似板卡）

#### 3.1 显存与 MMZ 参数演变确认
- **`bootargs` 的 `mmz` 演变**：
  - 原厂固件最初预留了 `mmz=ddr,0,0,256M`。
  - 早期精简适配时为腾出更多 Linux 可用内存缩减至 `mmz=ddr,0,0,32M`（注：仓库内 [`hi3798mv200.dts`](../source/kernel/linux-4.4.y/arch/arm64/boot/dts/hisilicon/hi3798mv200.dts#L58) 仍保留 `32M`，实际启动由 `p2(bootargs)` 覆盖）。
  - 适配 4K HDMI 与 TDE2 EXA 时，已将板端 **`p2(bootargs)` 扩充至 `mmz=ddr,0,0,64M`**。
- **帧缓冲显存 `vram0_size`**：
  - [`debian/overlay/etc/modprobe.d/hi_fb.conf`](../debian/overlay/etc/modprobe.d/hi_fb.conf) 显式配置了 `options hi_fb video="hifb:vram0_size:17000"`（约 `16.6 MB`），刚好满足 `1920x1080` `32bpp ARGB8888` 双缓冲需求（`1920 * 1080 * 4 * 2 ≈ 16.59 MB`）。若缺失该配置，`hi3798-hdmi-mode` 可能回退至 `16bpp` 或在 `32bpp` GFX 场景下黑屏。
- **SMMU 独立分配**：VDEC/VENC 的大块码流/参考帧缓冲及 `hifb_shadow` 离屏缓冲均走 **SMMU**（`4094 MB` 虚拟空间，按需从普通内存分配），不占用 `64 MB` 连续 DDR MMZ。

#### 3.2 硬解实现记录（`HI_MPI_VDEC`）— [`hisi_vdec.c`](../custom/ffmpeg-hisi/hisi_vdec.c)
- **核心调用链**：
  1. `HI_SYS_Init()` -> `HI_MPI_VDEC_Init()`。
  2. `HI_MPI_VDEC_AllocChan(&hVdec, &openOpt)`（超过 1080p 使用 `CAP_LEVEL_4096x2160`，否则 `CAP_LEVEL_FULLHD`）。
  3. `HI_MPI_VDEC_SetChanAttr`：设置 `HI_UNF_VCODEC_TYPE_H264` 或 `HI_UNF_VCODEC_TYPE_HEVC`，`u32ErrCover = 100`，`u32Priority = 15`。
  4. `HI_MPI_VDEC_ChanBufferInit(hVdec, 4 * 1024 * 1024, HI_INVALID_HANDLE)`。
  5. `HI_MPI_VDEC_CreatePort` -> `SetPortType(VDEC_PORT_TYPE_MASTER)` -> `SetPortAttr(eFormat = HI_DRV_PIX_FMT_NV12)` -> `EnablePort`。
  6. 若设置了 `AV_CODEC_FLAG_LOW_DELAY` 则调用 `HI_MPI_VDEC_SetLowDelay`，最后 `HI_MPI_VDEC_ChanStart`。
- **关键细节**：码流按最大 `256 KB` 分片通过 `ChanGetBuffer`/`ChanPutBuffer` 喂入；初始化时若存在 Annex-B `extradata` 需先注入。1080p 单路实测解码吞吐 **`114.6 fps`**。

#### 3.3 硬编实现记录（`HI_UNF_VENC` / `venc_v2.0`）— [`hisi_venc.c`](../custom/ffmpeg-hisi/hisi_venc.c)
- **硬件规格限制**：**仅支持 H.264 与 JPEG 硬编**（不支持 HEVC 硬编）；最大分辨率 **`1920x1088`（`VEDU_CAP_LEVEL_1080P`）**。1080p 全硬件转码实测 **`35 fps`（`1.70x` 实时）**。
- **核心调用链**：
  1. `HI_SYS_Init()` -> `HI_UNF_VENC_Init()` -> `HI_UNF_VENC_GetDefaultAttr`。
  2. 配置 `HI_UNF_VCODEC_TYPE_H264`、档位（`D1`/`720P`/`FULLHD`）、Profile（`BASELINE`/`MAIN`/`HIGH`）、`u32StrmBufSize = max(w*h*2, 1 MB)`、`u32TargetBitRate`、`u32Gop`、`u32MinQp`/`u32MaxQp`、`bQuickEncode`，调用 `HI_UNF_VENC_Create`。
  3. 申请 `4` 块带缓存 MMZ 输入缓冲（`HI_MMZ_New` + `HI_MMZ_Map(phys, 1)`），配合 `QueueFrame` / `DequeueFrame` 循环复用及 16 项 PTS FIFO。
- **码率建议**：嵌入式 VEDU 主打实时低功耗，同主观画质下建议比 `libx264` 多给约 `20%~40%` 码率（1080p ≥ 5 Mbps、720p ≥ 3 Mbps）。

#### 3.4 用户态整合要点（`mpv` / `FreeRDP` / 链接参数）
- **`mpv`**：`/etc/mpv/mpv.conf` 默认 `vo=xv`、`vd=lavc:h264_hisi,lavc:hevc_hisi,`、`ao=alsa`。
- **`FreeRDP`（`h264_ffmpeg.c`）**：优先查找 `h264_hisi` 并启用 `AV_CODEC_FLAG_LOW_DELAY`。日常桌面/文字场景推荐 **`GFX RFX (32 bpp)`**（脏矩形局部更新、与 `fb0` `ARGB8888` 格式一致、零 CPU `YUV->RGB` 转换并直接命中 TDE2 2D 加速）；仅在远程桌面内全屏播放高动态视频时再考虑 `AVC420`。
- **链接坑点**：`libhi_msp.so` / `libhi_common.so` 未在 `DT_NEEDED` 中声明间接依赖（`-lpthread -ldl -lrt -lm` 与内部 `jpeg_*` 符号），编译链接上层程序（含 FreeRDP `CMAKE_EXE_LINKER_FLAGS` / `CMAKE_SHARED_LINKER_FLAGS`）时必须带 `-Wl,--allow-shlib-undefined`。

#### 3.5 移植到 `Hi3798MV300H` 及类似板卡的检查清单
1. **保留原厂 `p1(boot)`（`fastboot`）**：不同芯片修订的电源/总线寄存器可能不同，切勿直接用 MV300 的 `fastboot-burn.bin` 覆盖 MV300H 的 `p1`。先接 TTL 查看启动日志、确认是否高安（CA）并全量备份原机分区。
2. **内存试跑内核（`bootm`）**：在 `fastboot#` 下通过 `loady`/`tftp`/`fatload usb 0` 将 `hi_kernel.bin` 加载至内存试跑，确认 `/dev/hi_vdec`、`/dev/hi_venc`、`/dev/hi_tde`、`/dev/fb0` 正常创建后再刷入 `p6`。
3. **确认显存参数**：检查 `bootargs` 是否为 `mmz=ddr,0,0,64M`，`/etc/modprobe.d/hi_fb.conf` 是否配置 `vram0_size:17000`，以及 `fbset -i` 是否为 `32bpp`。
4. **按需适配无线/蓝牙驱动**：用 `lsmod`/`dmesg` 确认新板卡无线模组（例如 `MT7668` 可从上游 `HiSTBLinuxV100R005C00SPC060` 移植 `source/component/wifi/drv/sdio_mt7668bs/` 并开启 `CONFIG_WIRELESS_EXT`/`CONFIG_WEXT_PRIV`）。
5. **复用 `armhf` Debian 11 根文件系统**：内核与 `/dev/hi_*` 节点就绪后，可直接复用 `hi3798mv300-armhf-debian11-rootfs`（含 LXDE、`hifb_drv.so`、`ffmpeg-hisi`、`freerdp-hisi`、`mpv`）。

#### 3.6 `Hi3798MV300H` / `Hi3798MV310`（chipid `0x0037980300`）板卡补充
部分标称 “Hi3798MV300H” 的盒子（如创维 M301H，板名 `the06`）实际 chipid 为 `0x0037980300`（`_HI3798MV310`），不是 `_HI3798MV300`（`0x0037980210`）。在这类板卡上：
- **硬解不能直接用 SPC050 的 vfmw**：仓库内建的 `hi_vfmw.ko`（vfmw_v5.0 `product/Hi3798MV200`，VDH HAL V5R2C1 + HiSCDV300）在这颗芯片上实测失败：`vdec_test` 报 `SCD[0] ResetSCD ERROR!!!`、`VDMHAL_V5R2C1_GlbResetX VdhId 0 failed!`，SMMU 读错误地址恰为 SCD 下行消息缓冲地址 ×4（MV310 的 SCD 寄存器为字地址；原厂 3.18 `hi3798mv310` 内核用的是 `HiVDHFMWV500R001-98MV310-TAG01`，即 VDH V5R6C1 + SCDV300C01）。把下行消息 / 上行消息 / list 地址按字地址（`>>2`）修补后不再触发 SMMU 报错，但 SCD 一直 `BUSY`，仍解码 0 帧。
- **以太网需要 MV310 版 hieth 驱动**：内建 SPC050 `hieth` 驱动不识别 `_HI3798MV310`（内部 FEPHY 复位落进错误 LDO 分支），且内建 `hisilicon` PHY 驱动缺少 MV310 内部 FEPHY（s28v113，PHY ID `0x20669903`）条目，`eth0` 不会出现（`hieth: connect to port[0] PHY failed!`）。[`custom/hieth-mv310`](../custom/hieth-mv310/README.md) 把 MV310 SDK 的 `hi_eth` 驱动做成外部模块 `hi_eth_mv310.ko`，加载后能识别 PHY 2（`HiSilicon Festa s28v113`）并生成 `eth0`。
