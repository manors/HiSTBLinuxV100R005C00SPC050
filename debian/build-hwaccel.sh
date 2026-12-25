#!/bin/bash
# Build user-space hardware-acceleration components inside Debian 11 armhf chroot (or natively on board).
# Expects /opt/hisi-custom/ to contain custom/ sources and /usr/local/include/hisi/ to contain SDK headers.
set -eo pipefail

CUSTOM_SRC="${CUSTOM_SRC:-/opt/hisi-custom}"
BUILD_DIR="${BUILD_DIR:-/tmp/hwaccel-build}"
JOBS="${JOBS:-$(nproc)}"

mkdir -p "${BUILD_DIR}"
export DEBIAN_FRONTEND=noninteractive

echo "=== [1/5] Installing temporary build dependencies ==="
BUILD_DEPS=(
    build-essential pkg-config git cmake ninja-build yasm nasm
    xserver-xorg-dev x11proto-dev libpixman-1-dev
    libasound2-dev libssl-dev libx11-dev libxext-dev libxinerama-dev
    libxcursor-dev libxdamage-dev libxfixes-dev libxrandr-dev libxrender-dev
    libxv-dev libxi-dev libxkbfile-dev libcups2-dev libusb-1.0-0-dev
    zlib1g-dev
)
apt-get update
apt-get install -y --no-install-recommends "${BUILD_DEPS[@]}"

echo "=== [2/5] Building xf86-video-hifb (hifb_drv.so) ==="
make -C "${CUSTOM_SRC}/xf86-video-hifb" clean || true
make -C "${CUSTOM_SRC}/xf86-video-hifb" -j"${JOBS}"
make -C "${CUSTOM_SRC}/xf86-video-hifb" install

echo "=== [3/5] Building rtk_hciattach (RTL8822BS Bluetooth UART tool) ==="
if [ ! -x /usr/local/sbin/rtk_hciattach ]; then
    make -C "${CUSTOM_SRC}/rtk_hciattach" clean || true
    make -C "${CUSTOM_SRC}/rtk_hciattach" -j"${JOBS}"
    install -D -m 0755 "${CUSTOM_SRC}/rtk_hciattach/rtk_hciattach" /usr/local/sbin/rtk_hciattach
    make -C "${CUSTOM_SRC}/rtk_hciattach" clean || true
fi

echo "=== [4/5] Building FFmpeg 4.3.7 with h264_hisi / hevc_hisi ==="
THIRD_PARTY_SRC="${THIRD_PARTY_SRC:-/opt/third_party}"
tar -xf "${THIRD_PARTY_SRC}/ffmpeg-4.3.7.tar.xz" -C "${BUILD_DIR}"
mv "${BUILD_DIR}/ffmpeg-4.3.7" "${BUILD_DIR}/ffmpeg"
cp "${CUSTOM_SRC}/ffmpeg-hisi/hisi_vdec.c" "${BUILD_DIR}/ffmpeg/libavcodec/"
cp "${CUSTOM_SRC}/ffmpeg-hisi/hisi_venc.c" "${BUILD_DIR}/ffmpeg/libavcodec/"

python3 - "${BUILD_DIR}/ffmpeg" << 'PYEOF'
import sys, pathlib
root = pathlib.Path(sys.argv[1])

mk = root / "libavcodec/Makefile"
mk_txt = mk.read_text()
add_mk = (
    "OBJS-$(CONFIG_H264_HISI_DECODER)       += hisi_vdec.o\n"
    "OBJS-$(CONFIG_HEVC_HISI_DECODER)       += hisi_vdec.o\n"
    "OBJS-$(CONFIG_H264_HISI_ENCODER)       += hisi_venc.o\n"
)
if "hisi_vdec.o" not in mk_txt:
    mk.write_text(mk_txt.replace("OBJS-$(CONFIG_H264_DECODER)", add_mk + "OBJS-$(CONFIG_H264_DECODER)", 1))

ac = root / "libavcodec/allcodecs.c"
ac_txt = ac.read_text()
add_ac = (
    "extern AVCodec ff_h264_hisi_decoder;\n"
    "extern AVCodec ff_hevc_hisi_decoder;\n"
    "extern AVCodec ff_h264_hisi_encoder;\n"
)
if "ff_h264_hisi_decoder" not in ac_txt:
    ac.write_text(ac_txt.replace("extern AVCodec ff_h264_decoder;", add_ac + "extern AVCodec ff_h264_decoder;", 1))
PYEOF

pushd "${BUILD_DIR}/ffmpeg" >/dev/null
./configure \
    --prefix=/usr/local \
    --enable-shared --disable-static --enable-gpl --disable-doc \
    --enable-neon \
    --extra-cflags="-I/usr/local/include/hisi" \
    --extra-ldflags="-L/usr/lib -Wl,--allow-shlib-undefined" \
    --extra-libs="-lhi_common -lhi_msp -lpthread -ldl -lrt -lm"
make -j"${JOBS}"
make install
ldconfig
popd >/dev/null

echo "=== [5/5] Building FreeRDP 2.3.0 with h264_hisi ==="
tar -xf "${THIRD_PARTY_SRC}/freerdp-2.3.0.tar.gz" -C "${BUILD_DIR}"
mv "${BUILD_DIR}/FreeRDP-2.3.0" "${BUILD_DIR}/FreeRDP"
cp "${CUSTOM_SRC}/freerdp-hisi/h264_ffmpeg.c" "${BUILD_DIR}/FreeRDP/libfreerdp/codec/h264_ffmpeg.c"
cmake -S "${BUILD_DIR}/FreeRDP" -B "${BUILD_DIR}/freerdp-build" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/usr/local \
    -DCMAKE_EXE_LINKER_FLAGS="-Wl,--allow-shlib-undefined" \
    -DCMAKE_SHARED_LINKER_FLAGS="-Wl,--allow-shlib-undefined" \
    -DWITH_FFMPEG=ON \
    -DWITH_ALSA=ON \
    -DWITH_PULSE=OFF \
    -DWITH_CUPS=OFF \
    -DWITH_MANPAGES=OFF \
    -DWITH_SERVER=OFF
cmake --build "${BUILD_DIR}/freerdp-build" -j"${JOBS}"
cmake --install "${BUILD_DIR}/freerdp-build"
ldconfig

echo "=== Cleaning temporary build artifacts ==="
rm -rf "${BUILD_DIR}"
apt-get purge -y --auto-remove "${BUILD_DEPS[@]}"
apt-get clean
rm -rf /var/lib/apt/lists/*
