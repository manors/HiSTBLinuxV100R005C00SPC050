#!/bin/bash
# Build a complete Debian 11 (bullseye) armhf rootfs (p7_rootfs.tar.gz)
# Usage: sudo ./debian/mk-rootfs.sh [output_tar_gz]
set -eo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
OUT_DIR="${REPO_ROOT}/out/hi3798mv300/hi3798mv3dmw"
WORK_DIR="${WORK_DIR:-${REPO_ROOT}/out/debian_rootfs_work}"
ROOTFS_DIR="${WORK_DIR}/rootfs"
OUTPUT_TAR="${1:-${REPO_ROOT}/dist/p7_rootfs.tar.gz}"
DEBIAN_MIRROR="${DEBIAN_MIRROR:-http://deb.debian.org/debian}"
DEBIAN_SECURITY_MIRROR="${DEBIAN_SECURITY_MIRROR:-http://archive.debian.org/debian-security}"
KVER="${KVER:-4.4.35_hi3798mv2x}"

if [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: mk-rootfs.sh must run as root (for debootstrap/chroot)." >&2
    exit 1
fi

for cmd in debootstrap qemu-arm-static chroot tar; do
    command -v "$cmd" >/dev/null || { echo "ERROR: missing host tool '$cmd'" >&2; exit 1; }
done

if [ ! -d "${OUT_DIR}/kmod" ] || [ ! -d "${OUT_DIR}/lib/share" ]; then
    echo "ERROR: SDK outputs missing under ${OUT_DIR}. Build linux/common/msp first." >&2
    exit 1
fi

cleanup_mounts() {
    for mp in dev/pts dev proc sys; do
        if mountpoint -q "${ROOTFS_DIR}/${mp}" 2>/dev/null; then
            umount -lf "${ROOTFS_DIR}/${mp}" || true
        fi
    done
}
trap cleanup_mounts EXIT

rm -rf "${ROOTFS_DIR}"
mkdir -p "${ROOTFS_DIR}" "$(dirname "${OUTPUT_TAR}")"

echo "=== [1/6] Running debootstrap --foreign (bullseye armhf) ==="
debootstrap --arch=armhf --foreign bullseye "${ROOTFS_DIR}" "${DEBIAN_MIRROR}"
cp "$(command -v qemu-arm-static)" "${ROOTFS_DIR}/usr/bin/"

echo "=== [2/6] Running debootstrap --second-stage ==="
chroot "${ROOTFS_DIR}" /debootstrap/debootstrap --second-stage

mount --bind /proc "${ROOTFS_DIR}/proc"
mount --bind /sys "${ROOTFS_DIR}/sys"
mount --bind /dev "${ROOTFS_DIR}/dev"
mount --bind /dev/pts "${ROOTFS_DIR}/dev/pts"

cat > "${ROOTFS_DIR}/etc/apt/sources.list" << EOF
deb ${DEBIAN_MIRROR} bullseye main contrib non-free
deb ${DEBIAN_MIRROR} bullseye-updates main contrib non-free
deb ${DEBIAN_SECURITY_MIRROR} bullseye-security main contrib non-free
EOF
cat > "${ROOTFS_DIR}/etc/apt/apt.conf.d/99no-check-valid-until" << 'EOF'
Acquire::Check-Valid-Until "false";
Acquire::Retries "5";
EOF

echo "=== [3/6] Installing Debian 11 packages ==="
PKGS=$(grep -vE '^\s*(#|$)' "${SCRIPT_DIR}/packages.list" | tr '\n' ' ')
chroot "${ROOTFS_DIR}" env DEBIAN_FRONTEND=noninteractive bash -lc "
    apt-get update &&
    apt-get install -y --no-install-recommends ${PKGS}
"

echo "=== [4/6] Installing kernel modules, MSP libs, headers, and custom binaries ==="
mkdir -p "${ROOTFS_DIR}/lib/modules/${KVER}/extra" \
         "${ROOTFS_DIR}/usr/local/include/hisi" \
         "${ROOTFS_DIR}/usr/local/sbin" \
         "${ROOTFS_DIR}/usr/local/bin" \
         "${ROOTFS_DIR}/opt/hisi-custom" \
         "${ROOTFS_DIR}/opt/third_party"

cp -a "${OUT_DIR}/kmod/"*.ko "${ROOTFS_DIR}/lib/modules/${KVER}/extra/"
cp -a "${OUT_DIR}/lib/share/"*.so* "${ROOTFS_DIR}/usr/lib/"
cp -a "${OUT_DIR}/include/"* "${ROOTFS_DIR}/usr/local/include/hisi/"
if [ -f "${REPO_ROOT}/source/msp/api/include/hi_mpi_vdec.h" ]; then
    cp -a "${REPO_ROOT}/source/msp/api/include/"*.h "${ROOTFS_DIR}/usr/local/include/hisi/" || true
    cp -a "${REPO_ROOT}/source/msp/drv/include/"*.h "${ROOTFS_DIR}/usr/local/include/hisi/" || true
fi
[ -x "${OUT_DIR}/custom_bin/hi3798-hdmi-mode" ] && cp -a "${OUT_DIR}/custom_bin/hi3798-hdmi-mode" "${ROOTFS_DIR}/usr/local/sbin/"
[ -x "${OUT_DIR}/custom_bin/vdec_test" ] && cp -a "${OUT_DIR}/custom_bin/vdec_test" "${ROOTFS_DIR}/usr/local/bin/"
[ -x "${OUT_DIR}/custom_bin/hi3798-led-netmon" ] && cp -a "${OUT_DIR}/custom_bin/hi3798-led-netmon" "${ROOTFS_DIR}/usr/local/bin/"

cp -a "${REPO_ROOT}/custom/"* "${ROOTFS_DIR}/opt/hisi-custom/"
cp -a "${REPO_ROOT}/third_party/open_source/ffmpeg-4.3.7.tar.xz" "${ROOTFS_DIR}/opt/third_party/"
cp -a "${REPO_ROOT}/third_party/open_source/freerdp-2.3.0.tar.gz" "${ROOTFS_DIR}/opt/third_party/"
cp -a "${SCRIPT_DIR}/build-hwaccel.sh" "${ROOTFS_DIR}/opt/hisi-custom/"
chmod +x "${ROOTFS_DIR}/opt/hisi-custom/build-hwaccel.sh"

chroot "${ROOTFS_DIR}" /sbin/depmod -a "${KVER}" || true

echo "=== [5/6] Building hardware-acceleration userspace inside chroot ==="
chroot "${ROOTFS_DIR}" /bin/bash -lc "/opt/hisi-custom/build-hwaccel.sh"
rm -rf "${ROOTFS_DIR}/opt/hisi-custom" "${ROOTFS_DIR}/opt/third_party"

echo "=== [6/6] Applying overlay, enabling services, and packing rootfs ==="
cp -a "${SCRIPT_DIR}/overlay/." "${ROOTFS_DIR}/"
chmod +x "${ROOTFS_DIR}/usr/local/sbin/hi3798-bt-init.sh" \
         "${ROOTFS_DIR}/usr/local/sbin/hi3798-wifi-init.sh"

echo "hi3798mv300" > "${ROOTFS_DIR}/etc/hostname"
sed -i 's/^#PermitRootLogin.*/PermitRootLogin yes/' "${ROOTFS_DIR}/etc/ssh/sshd_config" || true

chroot "${ROOTFS_DIR}" systemctl enable \
    hi3798-cpufreq.service \
    hi3798-zram.service \
    hi3798-display.service \
    hi3798-wifi.service \
    hi3798-bt.service \
    hi3798-led.service \
    hi3798-x11.service || true

# Safety check: ensure no sensitive user files exist
rm -rf "${ROOTFS_DIR}/root/.local/share/remmina" \
       "${ROOTFS_DIR}/root/.config/remmina" \
       "${ROOTFS_DIR}/root/.ssh" \
       "${ROOTFS_DIR}/etc/wpa_supplicant/wpa_supplicant.conf" \
       "${ROOTFS_DIR}/usr/bin/qemu-arm-static"

cleanup_mounts
tar -C "${ROOTFS_DIR}" --numeric-owner -czf "${OUTPUT_TAR}" .
ls -lh "${OUTPUT_TAR}"
