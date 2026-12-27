# HiSTBLinuxV100R005C00SPC050 — Hi3798MV300 (`armhf` Full Hardware Acceleration)

[English](#english) | [中文说明](#中文说明)

---

<a name="english"></a>
## English

### 1. Overview
This repository customizes **HiSTBLinuxV100R005C00SPC050** for **Hi3798MV300** (1 GB RAM / 8 GB eMMC) set-top / media boards, providing a unified **32-bit `armhf` Debian 11 (`bullseye`)** userspace (avoiding 64-bit vendor SDK pointer/alignment issues and reducing RAM footprint) with end-to-end hardware acceleration across Xorg, FFmpeg, `mpv`, and `xfreerdp`/Remmina:

- **Xorg 2D / Video / Display Driver (`xf86-video-hifb`)**: TDE2 EXA 2D acceleration (12 MB MMZ pool), 32-port TDE2 XVideo hardware scaling & CSC (`NV21` CrCb), TearFree offscreen shadow + VSync copy, and RandR 1.2 dynamic mode switching (`HDMI-1`).
- **FFmpeg 4.3.7 HW Decode & Encode (`ffmpeg-hisi`)**: Added `h264_hisi` / `hevc_hisi` VDEC hardware decoders and `h264_hisi` VENC hardware encoder.
- **FreeRDP / Remmina HW Acceleration (`freerdp-hisi`)**: Forces `h264_hisi` + `AV_CODEC_FLAG_LOW_DELAY` for low-latency RDP H.264 decoding.
- **HDMI / Display Auto-Adaptation (`hi3798-hdmi-mode`)**: Reads HDMI EDID at boot, supports up to `3840x2160@60` (4K) physical output with `fb0` capped at `1920x1080` (`32bpp` `ARGB8888` preferred).
- **Kernel VDEC Driver Fixes**: Fixed `hi_vdec.ko` `BUFMNG_Destroy` race (`Oops: 805`) on concurrent multi-stream close/kill and guarded invalid SEI/userdata handle `printk` storms.

For deep hardware specs and engineering findings, see [docs/HARDWARE_ANALYSIS.md](docs/HARDWARE_ANALYSIS.md).

---

### 2. Target Hardware & Supported Drivers
- **SoC**: HiSilicon **Hi3798MV300** (Quad-core ARM Cortex-A53, ARMv7 `armhf` + NEON)
- **Memory**: 1 GB DDR3 (`mem=1G mmz=ddr,0,0,64M vmalloc=500M` + SMMU IOMMU)
- **Storage**: 8 GB eMMC (`7.28 GiB`, merged Debian 7-partition layout: `1M(boot),1M(bootargs),4M(baseparam),4M(pqparam),4M(logo),40M(kernel),-(debian)`)
- **Display**: HDMI 2.0 (up to `3840x2160@60` physical output; GP0 graphic layer up to `1920x1080` hardware-upscaled to 4K)
- **Connectivity**: `RTL8822BS` SDIO Wi-Fi + UART/HCI Bluetooth, 100M Ethernet, USB 2.0

> [!WARNING]
> **Not Applicable to CA / Secure Boot (高安) Locked Boards**: Many commercial ISP/operator Hi3798MV300 STBs have **OTP Secure Boot / ADVCA** fused (`CONFIG_BOOTROM_CA_SUPPORT` / `CONFIG_SUPPORT_CA`). On CA-locked boards, BootROM and Fastboot enforce vendor cryptographic signature checks on `p1(boot)` and `p6(kernel)`—flashing unsigned binaries from this project will fail to boot, and **TTL BootROM recovery with unsigned `fastboot-burn.bin` is also rejected**. Always check your UART boot log (`ADVCA` / `CONAX` / `NAGRA` / `VERIMATRIX` / `TEE` indicators) and test in RAM (`bootm`) before overwriting eMMC.

#### Supported Device Drivers
- **HiSilicon Multimedia & Display**: `hi_common`, `hi_mmz` (DDR + SMMU), `hi_pdm`, `hi_pq`, `hi_tde` (TDE2 2D/Xv), `hi_hdmi` (HDMI 2.0), `hi_vou`, `hi_fb` (`fb0`), `hi_vdec` / `hi_vfmw` / `hi_vpss` (H.264/HEVC HW decode), `hi_venc` / `hi_jpge` (H.264 HW encode), `hi_aiao` / `hi_adsp` (audio)
- **Wireless & Bluetooth**: `rtl8822bs` (SDIO Wi-Fi), `hci_uart` (H4/H5) / `btusb` / `rfcomm` / `bnep` / `hidp`
- **USB & Peripherals**: `ehci-platform` / `ohci-platform` / `xhci-plat-hcd`, `usb-storage`, `usbhid`, `uvcvideo` (USB UVC cameras), `snd-usb-audio` (USB audio), USB-to-Serial (`ch341`, `cp210x`, `ftdi_sio`, `pl2303`, `option`), USB Ethernet (`asix`, `ax88179_178a`, `cdc_ether`, `dm9601`, `rndis_host`, `cdc_ncm`)
- **Storage, Board & System**: `himciv200` (eMMC/SD), `ahci_platform` (SATA), `hix5hd2-ir` (IR), `hi3798_thermal`, `sp805-wdt` (watchdog), `hi_gpio`, `hi_otp`, `hi_pmoc`, `zram`

---

### 3. Directory Structure & Custom Additions
```text
.
├── configs/                 # HiSilicon SDK board configs (cfg.mak targets)
├── custom/                  # Custom hardware-acceleration userspace & tools
│   ├── ffmpeg-hisi/         # FFmpeg libavcodec h264_hisi/hevc_hisi VDEC & h264_hisi VENC
│   ├── freerdp-hisi/        # FreeRDP H.264 decoder bridge (h264_ffmpeg.c)
│   ├── rtk_hciattach/       # RTL8822BS UART Bluetooth attach tool (rtk_h5)
│   ├── tools/               # hi3798-hdmi-mode EDID & fb0 initialization tool
│   ├── vdec_test/           # Standalone HI_MPI_VDEC diagnostic binary
│   └── xf86-video-hifb/     # Xorg driver (TDE2 EXA + XVideo + TearFree + RandR 1.2)
├── debian/                  # Reproducible Debian 11 (bullseye) armhf rootfs builder
│   ├── overlay/             # Systemd units, init scripts, Xorg/mpv/LXDE configs & RTL8822BS firmware
│   ├── build-hwaccel.sh     # Builds xf86-video-hifb, rtk_hciattach, FFmpeg & FreeRDP inside chroot
│   ├── mk-rootfs.sh         # Debootstrap + QEMU armhf rootfs generator (outputs p7_rootfs.tar.gz)
│   └── packages.list        # Debian 11 package list (LXDE, Xorg, mpv, Remmina/FreeRDP, SMB, etc.)
├── docs/
│   ├── HARDWARE_ANALYSIS.md     # Hardware capability & research notes
│   └── UPSTREAM_SDK_README.txt  # Original HiSilicon SDK readme (archived)
├── sample/                  # HiSilicon SDK reference samples
├── scripts/                 # SDK build & rootfs helper scripts
├── source/                  # Linux 4.4.y kernel, MSP drivers (hi_vdec, hi_fb, tde, etc.), Wi-Fi
├── third_party/             # Third-party open-source tarballs (includes ffmpeg-4.3.7.tar.xz, freerdp-2.3.0.tar.gz)
├── tools/                   # Cross-toolchains & host utilities
├── backups/                 # (Git-ignored) Board eMMC & rootfs backups + restore.sh
├── out/                     # (Git-ignored) Kernel & SDK build outputs
├── Makefile / base.mak      # Top-level SDK build system
└── env.sh                   # Toolchain PATH setup script
```

#### `custom/` Hardware-Acceleration Components

| Directory | Purpose | Build & Integration |
| :--- | :--- | :--- |
| `custom/xf86-video-hifb/` | Xorg ABI 24.1 (`xserver 1.20`) video driver `hifb_drv.so`: TDE2 EXA 2D, 32-port XVideo (`NV21` CrCb), TearFree shadow, RandR 1.2 (`HDMI-1`). | `make clean all install` -> `/usr/lib/xorg/modules/drivers/hifb_drv.so` (needs `xserver-xorg-dev`, `x11proto-dev`, `libpixman-1-dev`, `/usr/local/include/hisi`). |
| `custom/ffmpeg-hisi/` | `hisi_vdec.c` (`h264_hisi`, `hevc_hisi`), `hisi_venc.c` (`h264_hisi`), `avcodec_bench.c`. | Placed into FFmpeg `4.3.7` `libavcodec/`, registered in `allcodecs.c` & `Makefile`, built with `-I/usr/local/include/hisi` and `-lhi_common -lhi_msp`. |
| `custom/freerdp-hisi/` | `h264_ffmpeg.c` replacement for FreeRDP `2.3.0` (`libfreerdp/codec/h264_ffmpeg.c`) enabling `h264_hisi` + `AV_CODEC_FLAG_LOW_DELAY`. | Built from `third_party/open_source/freerdp-2.3.0.tar.gz` with `-DWITH_FFMPEG=ON -DWITH_ALSA=ON -DWITH_PULSE=OFF -DCMAKE_EXE_LINKER_FLAGS="-Wl,--allow-shlib-undefined"`. |
| `custom/rtk_hciattach/` | Realtek `rtk_h5` UART Bluetooth initialization utility for `RTL8822BS`. | `make -C custom/rtk_hciattach` -> `/usr/local/sbin/rtk_hciattach`. |
| `custom/tools/` | `hi3798-hdmi-mode.c`: queries HDMI EDID at boot, selects `4K@60/30` or `1080p`/`720p`, caps `fb0` at `1920x1080` (`32bpp` `ARGB8888`). `hi3798-led-netmon.c`: GPIO LED status & network activity indicator. | Linked against `-lhi_common -lhi_msp -lpthread -ldl -lrt -lm` (`hi3798-hdmi-mode` -> `/usr/local/sbin/`); `hi3798-led-netmon` -> `/usr/local/bin/`. |
| `custom/vdec_test/` | `vdec_test.c`: minimal standalone `HI_MPI_VDEC` decoder test without FFmpeg. | Linked against `-lhi_common -lhi_msp -lpthread -ldl -lrt -lm`. |

#### `debian/` Runtime Services & Desktop Integration
- **Systemd Services**:
  - `hi3798-display.service` + `hi3798-x11.service`: Initializes HDMI/FB display (`hi_fb` `vram0_size:17000`, `1080p`/`4K` auto-adaptation) and starts LXDE X11.
  - `hi3798-cpufreq.service` & `hi3798-zram.service`: Enables `ondemand` CPUFreq governor and 400 MB `lz4` `zram` swap (`vm.swappiness=100`).
  - `hi3798-wifi.service`, `hi3798-bt.service` & `hi3798-led.service`: Initializes `RTL8822BS` SDIO Wi-Fi (`gpio35`), UART Bluetooth (`rtk_hciattach` `rtk_h5` using `/lib/firmware/rtlbt/rtl8822b_fw` & `rtl8822b_config`), and LED status/network activity monitor (`hi3798-led-netmon`).
- **Desktop, Media & RDP Stack**:
  - **LXDE**: Replaces Openbox + `tint2` + `pasystray` (`volumealsa` saves ~55 MB RAM; clearing `polkit/command=` in `desktop.conf` removes the `lxpolkit` `"No session for pid ..."` popup).
  - **Onboard**: `at-spi2-core`, `libatk-adaptor`, and `python3-pyatspi` (`org.a11y.Bus`) enable auto-show on text entry focus.
  - **`mpv` & PCManFM**: `/etc/mpv/mpv.conf` uses `vo=xv`, `vd=lavc:h264_hisi,lavc:hevc_hisi,`, `ao=alsa`; `gvfs-backends` + `smbclient` enable `smb://` shares.
  - **Remmina / FreeRDP**: `remmina` + `remmina-plugin-rdp` backed by `freerdp-hisi` (`WITH_ALSA=ON`, `WITH_PULSE=OFF`).

---

### 4. Building from Source (Host)
Run on an x86_64 Linux host (`bc bison flex libssl-dev u-boot-tools libc6:i386 libstdc++6:i386 zlib1g:i386`):
```bash
cp configs/hi3798mv300/hi3798mv3dmw_hi3798mv300_cfg.mak cfg.mak
source env.sh

# 1. Build bootloader, kernel (hi_kernel.bin), modules (*.ko), and MSP libs
make prebuilts
make hiboot -j$(nproc)
make linux -j$(nproc)
make common msp -j$(nproc)

# 2. (Optional) Build complete Debian 11 armhf rootfs (requires debootstrap & qemu-user-static)
sudo ./debian/mk-rootfs.sh dist/p7_rootfs.tar.gz
```
*(To rebuild only `hi_vdec.ko`, run `make -C source/msp/drv/vdec all`.)*

---

### 5. Pre-Flashing Stock Backup & Binary Installation

#### 5.1 Stock Android Preparation & Full Backup (Do Before Flashing!)
1. **Gain Root via TTL**: Brand-new/stock boards ship with **Android** by default. Connect a USB-TTL adapter (`115200 8N1`) to the UART header to obtain a direct **`root` shell** after boot.
2. **Back Up All Stock Partitions**: Stock Android firmware uses a 15+ partition layout (`mmcblk0p1`..`p13`, `system`, `userdata`, etc.). Before modifying `bootargs` or flashing anything, plug in a FAT32/ext4 USB drive (e.g. `/mnt/usb`) and dump every partition:
   ```bash
   cat /proc/partitions
   for p in /dev/mmcblk0p*; do
       dd if="$p" of="/mnt/usb/$(basename "$p").img" bs=1048576
   done
   sync
   ```
   Keep `p3(baseparam)`, `p4(pqparam)`, and `p5(logo)` safe—they hold board-specific display/calibration parameters.

#### 5.2 Partition Table Migration & Binary Release Flashing
Release assets provide two tarballs:
- `hi3798mv300-armhf-debian11-rootfs-<tag>.tar.gz`: Complete Debian 11 `armhf` rootfs (`p7`).
- `hi3798mv300-armhf-kernel-bsp-<tag>.tar.gz`: Bootloader (`fastboot-burn.bin`), kernel (`hi_kernel.bin`), kernel modules (`*.ko`), MSP libs (`libhi_*.so`), CLI tools (`hi3798-hdmi-mode`, `vdec_test`), and `custom/` sources.

- **First-Time Migration from Stock Android (7-Partition Layout)**:
  This project consolidates eMMC via `p2(bootargs)` into:
  `blkdevparts=mmcblk0:1M(boot),1M(bootargs),4M(baseparam),4M(pqparam),4M(logo),40M(kernel),-(debian)`
  1. Flash `p2(bootargs)` (with the 7-partition `blkdevparts` above) and `p6(kernel)` (`hi_kernel.bin`), then reboot into a USB/initramfs rescue shell so `p7` is unmounted.
  2. Format and extract the Debian 11 rootfs onto `p7`:
     ```bash
     mkfs.ext4 -F /dev/mmcblk0p7
     mkdir -p /mnt/p7 && mount /dev/mmcblk0p7 /mnt/p7
     tar -xzpf hi3798mv300-armhf-debian11-rootfs-<tag>.tar.gz --numeric-owner -C /mnt/p7
     umount /mnt/p7 && sync
     ```
- **Incremental Update on Running Debian `armhf` System**:
  ```bash
  tar -xzf hi3798mv300-armhf-kernel-bsp-<tag>.tar.gz
  cd hi3798mv300-armhf-kernel-bsp-<tag>
  dd if=kernel/hi_kernel.bin of=/dev/mmcblk0p6 bs=1M conv=fsync
  cp -a kernel/kmod/*.ko /lib/modules/4.4.35_hi3798mv2x/extra/
  cp -a lib/*.so* /usr/lib/
  cp -a bin/* /usr/local/bin/
  depmod -a 4.4.35_hi3798mv2x && sync && reboot
  ```
*(Post-flash full system backups can be saved under `backups/` and restored using `restore.sh --verify` / `--ssh root@<board-ip>` / `--local /dev/mmcblk0`.)*

---

### 6. Bootloader & TTL Unbrick Guide
- **Bootloader Overview**: `p1(boot)` stores HiSilicon **Fastboot** (customized U-Boot, prompt `fastboot#`), which reads `p2(bootargs)` and boots `p6(kernel)` (FIP package containing `BL31` built with `SPD=none DISABLE_TEE=1` + `uImage` + appended DTB).
- **TTL / UART Recovery**:
  1. **Kernel/Rootfs Bricked (`fastboot#` alive)**: Hold `Ctrl+C` on UART (`115200 8N1`) at power-on to enter `fastboot#`, upload `hi_kernel.bin` via `loady 0x1FFFFC0` (YMODEM), `tftp`, or `fatload usb 0`, and flash with `mmc write 0 0x1FFFFC0 0x7000 <blk_count>` (or test in RAM via `bootm 0x1FFFFC0`).
  2. **Bootloader (`p1`) Erased / Hard-Bricked**: On non-CA boards, the **on-chip BootROM** ([`source/boot/fastboot/common/bootstrap.c`](source/boot/fastboot/common/bootstrap.c), `CONFIG_BOOTROM_SUPPORT` / `SELF_BOOT_TYPE_UART`) listens on UART0 at power-on for HiSilicon serial download (`HiTool` HiBurn serial mode or `tools/windows/HiPro-serial/`), loading `fastboot-burn.bin` directly into DDR over TTL to bring `fastboot#` up and rebuild all partitions.
  > [!WARNING]
  > **CA / Secure Boot Reminder**: Unsigned `fastboot-burn.bin` and `hi_kernel.bin` (including TTL BootROM recovery) **only work on non-OTP-CA-locked boards**. Check UART logs for `ADVCA` / `CONAX` / `NAGRA` / `VERIMATRIX` / `TEE` before flashing.

---

<a name="中文说明"></a>
## 中文说明

### 1. 项目简介
本项目基于海思 **HiSTBLinuxV100R005C00SPC050** SDK，面向 **Hi3798MV300**（1GB 内存 / 8GB eMMC）机顶盒/媒体主板进行深度定制与全链路硬件加速适配。  
项目将用户态统一迁移至 **32 位 `armhf` Debian 11 (`bullseye`)**（规避 64 位 SDK 指针/对齐 Bug 并显著降低 1GB 内存占用），实现了 Xorg 桌面、FFmpeg、`mpv`、`xfreerdp`/Remmina 的全链路硬件加速：

- **Xorg 2D / 视频 / 显示驱动（`xf86-video-hifb`）**：TDE2 EXA 2D 加速（12 MB MMZ 缓冲池）、32 端口 TDE2 XVideo 硬件缩放与色彩转换（`NV21` CrCb 排列）、TearFree 离屏双缓冲 + VSync 拷贝、以及 RandR 1.2 动态分辨率切换（`HDMI-1`）。
- **FFmpeg 4.3.7 硬解与硬编（`ffmpeg-hisi`）**：新增 `h264_hisi` / `hevc_hisi` VDEC 硬解码器与 `h264_hisi` VENC 硬编码器。
- **FreeRDP / Remmina 硬件加速（`freerdp-hisi`）**：通过 `h264_hisi` + `AV_CODEC_FLAG_LOW_DELAY` 加速 RDP H.264 画面解码。
- **HDMI / 显示自适配（`hi3798-hdmi-mode`）**：开机读取显示器 EDID，最高支持输出 `3840x2160@60`（4K），图形层 `fb0` 上限锁定 `1920x1080` 并优先启用 `32bpp` `ARGB8888`。
- **内核 VDEC 驱动修复**：修复 `hi_vdec.ko` 多路并发退出/强杀时的 `BUFMNG_Destroy` 竞态内核崩溃（`Oops: 805`），以及 SEI/用户数据无效句柄导致的串口 `printk` 刷屏卡死。

详细的芯片硬件能力与研究记录请见 [docs/HARDWARE_ANALYSIS.md](docs/HARDWARE_ANALYSIS.md)。

---

### 2. 适用硬件与已支持驱动
- **主控芯片**：海思 **Hi3798MV300**（四核 ARM Cortex-A53，ARMv7 `armhf` + NEON）
- **内存**：1 GB DDR3（`mem=1G mmz=ddr,0,0,64M vmalloc=500M` + SMMU IOMMU）
- **存储**：8 GB eMMC（`7.28 GiB`，调整为 7 分区布局：`1M(boot),1M(bootargs),4M(baseparam),4M(pqparam),4M(logo),40M(kernel),-(debian)`）
- **显示**：HDMI 2.0（物理输出最高 `3840x2160@60`；GP0 图形层最高 `1920x1080`，由硬件 ZME 放大至 4K）
- **网络与外设**：`RTL8822BS` SDIO Wi-Fi + UART/HCI 蓝牙、百兆有线网卡、USB 2.0

> [!WARNING]
> **不适用于开启安全启动（CA / 高安固件）的主板**：部分运营商/商业版 Hi3798MV300 机顶盒已在芯片 **OTP** 中熔断开启 **ADVCA / 安全启动**（`CONFIG_BOOTROM_CA_SUPPORT` / `CONFIG_SUPPORT_CA`）。此类主板会强制校验 `p1(boot)` 与 `p6(kernel)` 的厂商数字签名，本仓库的未签名固件及开源构建产物**无法在其上启动，且不可用未签名镜像进行 TTL 救砖**。刷机前请先通过 TTL 串口启动日志确认是否存在 `ADVCA` / `CONAX` / `NAGRA` / `VERIMATRIX` / `TEE` 等签名校验提示，并优先在内存试跑（`bootm`）及做好全分区备份。

#### 已支持的常见设备驱动
- **海思多媒体与显示**：`hi_common`、`hi_mmz`（DDR + SMMU）、`hi_pdm`、`hi_pq`、`hi_tde`（TDE2 2D/Xv）、`hi_hdmi`（HDMI 2.0）、`hi_vou`、`hi_fb`（`fb0`）、`hi_vdec` / `hi_vfmw` / `hi_vpss`（H.264/HEVC 硬解）、`hi_venc` / `hi_jpge`（H.264 硬编）、`hi_aiao` / `hi_adsp`（音频）
- **无线与蓝牙**：`rtl8822bs`（SDIO Wi-Fi）、`hci_uart`（H4/H5）/ `btusb` / `rfcomm` / `bnep` / `hidp`
- **USB 与常见外设**：`ehci-platform` / `ohci-platform` / `xhci-plat-hcd`、`usb-storage`（U 盘/移动硬盘）、`usbhid`（键鼠）、`uvcvideo`（USB 摄像头）、`snd-usb-audio`（USB 声卡）、USB 转串口（`ch341`、`cp210x`、`ftdi_sio`、`pl2303`、`option`）、USB 网卡（`asix`、`ax88179_178a`、`cdc_ether`、`dm9601`、`rndis_host`、`cdc_ncm`）
- **存储与板载基础外设**：`himciv200`（eMMC/SD）、`ahci_platform`（SATA）、`hix5hd2-ir`（红外遥控）、`hi3798_thermal`（温控）、`sp805-wdt`（看门狗）、`hi_gpio`、`hi_otp`、`hi_pmoc`、`zram`

---

### 3. 目录结构与新增内容
```text
.
├── configs/                 # 海思 SDK 板级配置（cfg.mak）
├── custom/                  # 本项目新增的硬件加速适配代码与工具
│   ├── ffmpeg-hisi/         # FFmpeg h264_hisi/hevc_hisi 硬解与 h264_hisi 硬编
│   ├── freerdp-hisi/        # FreeRDP H.264 硬件解码桥接（h264_ffmpeg.c）
│   ├── rtk_hciattach/       # RTL8822BS 串口蓝牙初始化工具（rtk_h5）
│   ├── tools/               # hi3798-hdmi-mode 开机 EDID 与 fb0 初始化工具
│   ├── vdec_test/           # 独立 HI_MPI_VDEC 解码测试程序
│   └── xf86-video-hifb/     # Xorg 驱动（TDE2 EXA + XVideo + TearFree + RandR 1.2）
├── debian/                  # Debian 11 (bullseye) armhf 根文件系统自动化构建目录
│   ├── overlay/             # systemd 服务、初始化脚本、Xorg/mpv/LXDE 配置及 RTL8822BS 固件
│   ├── build-hwaccel.sh     # 在 chroot 内编译安装 xf86-video-hifb、rtk_hciattach、FFmpeg 与 FreeRDP
│   ├── mk-rootfs.sh         # 基于 debootstrap + QEMU armhf 生成完整 p7_rootfs.tar.gz
│   └── packages.list        # Debian 11 软件包清单（LXDE、Xorg、mpv、Remmina/FreeRDP、SMB 等）
├── docs/
│   ├── HARDWARE_ANALYSIS.md     # 硬件能力与研究记录文档
│   └── UPSTREAM_SDK_README.txt  # 原厂海思 SDK 说明文档（归档）
├── sample/                  # 海思 SDK 参考例程
├── scripts/                 # SDK 构建与根文件系统脚本
├── source/                  # Linux 4.4.y 内核、MSP 驱动（hi_vdec/hi_fb/tde 等）、Wi-Fi 驱动
├── third_party/             # 第三方开源归档源码包（含 ffmpeg-4.3.7.tar.xz、freerdp-2.3.0.tar.gz）
├── tools/                   # 交叉编译工具链与宿主机工具
├── backups/                 # （已忽略）板子全量备份镜像与 restore.sh
├── out/                     # （已忽略）内核与 SDK 编译输出
├── Makefile / base.mak      # 顶层 SDK 编译规则
└── env.sh                   # 工具链环境变量初始化脚本
```

#### `custom/` 硬件加速组件

| 目录 | 作用 | 编译与整合方法 |
| :--- | :--- | :--- |
| `custom/xf86-video-hifb/` | Xorg ABI 24.1（`xserver 1.20`）显卡驱动 `hifb_drv.so`：TDE2 EXA 2D、32 端口 XVideo（`NV21` CrCb）、TearFree 双缓冲、RandR 1.2（`HDMI-1`）。 | `make clean all install` -> `/usr/lib/xorg/modules/drivers/hifb_drv.so`（依赖 `xserver-xorg-dev`、`x11proto-dev`、`libpixman-1-dev` 与 `/usr/local/include/hisi`）。 |
| `custom/ffmpeg-hisi/` | `hisi_vdec.c`（`h264_hisi`/`hevc_hisi` 硬解）、`hisi_venc.c`（`h264_hisi` 硬编）、`avcodec_bench.c`。 | 放入 FFmpeg `4.3.7` `libavcodec/` 并在 `allcodecs.c`/`Makefile` 注册后，携 `-I/usr/local/include/hisi` 与 `-lhi_common -lhi_msp` 编译安装至 `/usr/local`。 |
| `custom/freerdp-hisi/` | 替换 FreeRDP `2.3.0` 的 `libfreerdp/codec/h264_ffmpeg.c`，启用 `h264_hisi` + `AV_CODEC_FLAG_LOW_DELAY`。 | 基于 `third_party/open_source/freerdp-2.3.0.tar.gz` 以 `-DWITH_FFMPEG=ON -DWITH_ALSA=ON -DWITH_PULSE=OFF -DCMAKE_EXE_LINKER_FLAGS="-Wl,--allow-shlib-undefined"` 编译安装至 `/usr/local`。 |
| `custom/rtk_hciattach/` | `RTL8822BS` 串口蓝牙（`rtk_h5`）初始化工具。 | `make -C custom/rtk_hciattach` -> `/usr/local/sbin/rtk_hciattach`。 |
| `custom/tools/` | `hi3798-hdmi-mode.c`：开机查询 HDMI EDID（最高 `4K@60/30`），限制 `fb0` <= `1920x1080` 并优先 `32bpp` `ARGB8888`；`hi3798-led-netmon.c`：GPIO 状态与网络流量指示灯守护程序。 | `hi3798-hdmi-mode` 链接 `-lhi_common -lhi_msp -lpthread -ldl -lrt -lm` -> `/usr/local/sbin/`；`hi3798-led-netmon` -> `/usr/local/bin/`。 |
| `custom/vdec_test/` | `vdec_test.c`：不依赖 FFmpeg 的独立 `HI_MPI_VDEC` 解码验证程序。 | 链接 `-lhi_common -lhi_msp -lpthread -ldl -lrt -lm`。 |

#### `debian/` 运行时服务与桌面环境集成
- **Systemd 服务**：
  - `hi3798-display.service` + `hi3798-x11.service`：初始化显示（`hi_fb` `vram0_size:17000`、支持 `1080p`/`4K` 自适配）并拉起 LXDE X11 桌面。
  - `hi3798-cpufreq.service` & `hi3798-zram.service`：开机设置 `ondemand` 调频与 400 MB `lz4` `zram` 交换空间（`vm.swappiness=100`）。
  - `hi3798-wifi.service`、`hi3798-bt.service` & `hi3798-led.service`：初始化 `RTL8822BS` SDIO Wi-Fi（`gpio35`）、UART 蓝牙（`rtk_hciattach` `rtk_h5`，加载 `/lib/firmware/rtlbt/rtl8822b_fw` 与 `rtl8822b_config`）以及 LED 网络指示灯（`hi3798-led-netmon`）。
- **桌面、多媒体与 RDP**：
  - **LXDE**：替换早期 Openbox + `tint2` + `pasystray`（`volumealsa` 省约 55 MB 内存；`desktop.conf` 清空 `polkit/command=` 消除 `lxpolkit` 报错弹窗）。
  - **Onboard 软键盘**：`at-spi2-core` + `libatk-adaptor` + `python3-pyatspi`（`org.a11y.Bus`）支持输入框聚焦自动弹出。
  - **`mpv` 与 PCManFM**：`/etc/mpv/mpv.conf` 默认 `vo=xv`、`vd=lavc:h264_hisi,lavc:hevc_hisi,`、`ao=alsa`；`gvfs-backends` + `smbclient` 支持 `smb://` 网络磁盘。
  - **Remmina / FreeRDP**：`remmina` + `remmina-plugin-rdp` 底层调用硬解版 `freerdp-hisi`（`WITH_ALSA=ON`、`WITH_PULSE=OFF`）。

---

### 4. 源码编译与构建（宿主机）
在 x86_64 Linux 宿主机（需安装 `bc bison flex libssl-dev u-boot-tools libc6:i386 libstdc++6:i386 zlib1g:i386`）执行：
```bash
cp configs/hi3798mv300/hi3798mv3dmw_hi3798mv300_cfg.mak cfg.mak
source env.sh

# 1. 编译 Bootloader、内核（hi_kernel.bin）、驱动模块（*.ko）与 MSP 动态库
make prebuilts
make hiboot -j$(nproc)
make linux -j$(nproc)
make common msp -j$(nproc)

# 2. （可选）一键构建完整 Debian 11 armhf 根文件系统（需 debootstrap 与 qemu-user-static）
sudo ./debian/mk-rootfs.sh dist/p7_rootfs.tar.gz
```
*（若仅单独重编修复后的 `hi_vdec.ko`，可执行 `make -C source/msp/drv/vdec all`。）*

---

### 5. 刷机前原机备份与二进制包安装

#### 5.1 全新原厂主板获取 Root 与刷机前全量备份（务必先做！）
1. **通过 TTL 获取原厂 Root**：全新主板默认运行 **Android 系统**。使用 USB-TTL 串口（`115200 8N1`）接入板载 UART，系统启动后即可**直接拿到 `root` shell 权限**。
2. **刷机前备份原厂全部分区**：原厂 Android 固件通常采用 15+ 分区结构（`mmcblk0p1`~`p13`、含 `system`/`userdata` 等）。修改分区表或刷机前，先插上 U 盘（如挂载在 `/mnt/usb`）备份全部原机分区：
   ```bash
   cat /proc/partitions
   for p in /dev/mmcblk0p*; do
       dd if="$p" of="/mnt/usb/$(basename "$p").img" bs=1048576
   done
   sync
   ```
   请妥善保存 `p3(baseparam)`、`p4(pqparam)` 与 `p5(logo)`，其中包含主板出厂显示/校准参数。

#### 5.2 分区表调整与二进制发布包刷写
发布产物包含两类压缩包：
- `hi3798mv300-armhf-debian11-rootfs-<tag>.tar.gz`：完整 **Debian 11 (`bullseye`) `armhf` 根文件系统**（`p7`，已预装全部硬件加速用户态、LXDE/Remmina/mpv、自启服务及 `/lib/firmware/rtlbt/`）。
- `hi3798mv300-armhf-kernel-bsp-<tag>.tar.gz`：引导与内核/BSP 增量包（`fastboot-burn.bin`、`hi_kernel.bin`、`*.ko`、`libhi_*.so`、`hi3798-hdmi-mode`、`vdec_test` 与 `custom/` 源码）。

- **从原厂 Android 首次迁移（7 分区布局）**：
  本项目通过 `p2(bootargs)` 将 eMMC 精简为：
  `blkdevparts=mmcblk0:1M(boot),1M(bootargs),4M(baseparam),4M(pqparam),4M(logo),40M(kernel),-(debian)`
  1. 先更新 `p2(bootargs)` 为上述 7 分区参数并刷入 `p6(kernel)`（`hi_kernel.bin`），重启进入 U 盘 / `initramfs` 救援模式（确保 `p7` 未挂载）。
  2. 格式化 `p7` 并解压 Debian 11 根文件系统：
     ```bash
     mkfs.ext4 -F /dev/mmcblk0p7
     mkdir -p /mnt/p7 && mount /dev/mmcblk0p7 /mnt/p7
     tar -xzpf hi3798mv300-armhf-debian11-rootfs-<tag>.tar.gz --numeric-owner -C /mnt/p7
     umount /mnt/p7 && sync
     ```
- **已运行 Debian `armhf` 时的增量更新**：
  ```bash
  tar -xzf hi3798mv300-armhf-kernel-bsp-<tag>.tar.gz
  cd hi3798mv300-armhf-kernel-bsp-<tag>
  dd if=kernel/hi_kernel.bin of=/dev/mmcblk0p6 bs=1M conv=fsync
  cp -a kernel/kmod/*.ko /lib/modules/4.4.35_hi3798mv2x/extra/
  cp -a lib/*.so* /usr/lib/
  cp -a bin/* /usr/local/bin/
  depmod -a 4.4.35_hi3798mv2x && sync && reboot
  ```
*（刷入本项目后如需做二次全量备份，可保存在 `backups/` 并配合 `restore.sh --verify` / `--ssh root@<board-ip>` / `--local /dev/mmcblk0` 恢复。）*

---

### 6. Bootloader 架构与 TTL 救砖说明
- **Bootloader 架构**：`p1(boot)` 存放海思定制 U-Boot（**Fastboot**，提示符 `fastboot#`），启动后读取 `p2(bootargs)` 并加载 `p6(kernel)`（FIP 镜像，内含以 `SPD=none DISABLE_TEE=1` 编译的 `BL31`、`uImage` 与追加 DTB），最后挂载 `p7(debian)`。
- **TTL 串口救砖机制**：
  1. **内核或根分区损坏（`fastboot#` 仍可进入）**：UART（`115200 8N1`）上电按住 `Ctrl+C` 进入 `fastboot#`，通过 `loady 0x1FFFFC0`（YMODEM）、`tftp` 或 `fatload usb 0` 传入 `hi_kernel.bin`，执行 `mmc write 0 0x1FFFFC0 0x7000 <块数>` 写回 eMMC（或 `bootm 0x1FFFFC0` 内存试跑）。
  2. **Bootloader（`p1`）彻底擦除 / 完全刷死**：在非高安主板上，**片内 BootROM**（[`source/boot/fastboot/common/bootstrap.c`](source/boot/fastboot/common/bootstrap.c)，`CONFIG_BOOTROM_SUPPORT` / `SELF_BOOT_TYPE_UART`）上电初期会监听 UART0 的海思串口下载握手（`HiTool` 串口模式或 `tools/windows/HiPro-serial/`），直接通过 TTL 将 `fastboot-burn.bin` 加载至 DDR 运行并重建全部分区。
  > [!WARNING]
  > **安全启动（CA / 高安）提醒**：未签名 `fastboot-burn.bin` 与 `hi_kernel.bin`（含 TTL BootROM 救砖）**仅适用于未熔断 OTP 安全启动锁的主板**。刷机前请检查串口日志是否存在 `ADVCA` / `CONAX` / `NAGRA` / `VERIMATRIX` / `TEE` 字样。
