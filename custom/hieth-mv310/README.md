# custom/hieth-mv310 — Hi3798MV300H / Hi3798MV310 以太网（hieth）外部模块

用于 **Hi3798MV310（Hi3798MV300H，chipid `0x0037980300`）** 板卡的以太网驱动。把 MV310 SDK
（`/root/mv310sdk/source/kernel/linux-4.4.y/drivers/net/ethernet/hieth`，即 `hi_eth` 驱动）
移植为针对本仓库 `4.4.35_hi3798mv2x` 内核编译的 out-of-tree 模块 `hi_eth_mv310.ko`，
**不替换内核、不重刷 p6**。

## 为什么需要它

仓库内核内建的 SPC050 `drivers/net/ethernet/hieth/` 是旧版驱动，在 MV310 上 probe 失败：

1. `hieth_internal_phy_reset()` 只识别 `_HI3798MV200/_HI3798MV300`，MV310 落进 `else`
   分支把 `FEPHY_LDO_CTRL` 写成 `0x68`，内部 FEPHY 无法就绪，MDIO 读不到 PHY ID；
2. 内建 `drivers/net/phy/hisilicon.c` 没有 MV310 内部 FEPHY（s28v113，PHY ID `0x20669903`）条目；
3. 内建旧驱动已占用平台驱动名 `hieth`（sysfs `/sys/bus/platform/drivers/hieth`）。

于是 `dmesg` 只有 `libphy: himii: probed` → `hieth: connect to port[0] PHY failed!` →
`hieth: no dev probed!`，`/sys/class/net/` 没有 `eth0`。`higmac`（`ethernet@f9840000`）是另一路
MAC，在本板 DTB 上同样找不到 PHY（`No eth phy found at address 0`），可忽略。

加载 `hi_eth_mv310.ko` 后（DT 中 `hieth@f9c30000` 的 child `hieth_phy@0`：`reg=2`、
`internal-phy`、`phy-mode="mii"`，`chiptrim0=0x000a6b1c`）：

```text
FEPHY:addr=2, la_am=0xd, ldo_am=0x3, r_tuning=0x1c
libphy: himii: probed
hi_eth_mv310: attached port 0 PHY 2 to driver HiSilicon Festa s28v113
```

随后 `eth0` 出现（未插网线时为 `NO-CARRIER`）。

## 相对原版 MV310 SDK hieth 驱动的改动

- `hieth.h`：`HIETH_DRIVER_NAME` 由 `hieth` 改为 `hieth_mv310`，避免与内建同名平台驱动冲突
  （sysfs 重名会导致注册失败）。
- `hieth.c`：把 `hieth_phy_register_fixups()` 提前到 `hieth_mdiobus_driver_init()` 之前。
  原顺序下 `of_mdiobus_register()` 触发的首次 `phy_probe()` 发生时 fixup 尚未注册，s28v112
  fixup（眼图寄存器 + ED time）不会生效；同时新增 `mdiobus_phy_driver_register()` 调用。
- `phy.c`：
  - 末尾注册 MV310 内部 PHY 驱动 `HiSilicon Festa s28v113`（`phy_id=0x20669903`，
    `mask=0xffffffff`，`PHY_IS_INTERNAL`，genphy ops）；
  - `hieth_phy_unregister_fixups()` 改为空：该 4.4 内核没有导出 `phy_unregister_fixup_for_uid`。
- `include/linux/hisilicon/cputable.h`：在 SPC050 头基础上补 `_HI3798MV310 (0x0037980300)`、
  `_HI3798MV300_H (0x0137980300)`、`_HI3716MV410N (0x0137160460)`。
- `include/linux/hisilicon_phy.h`：补 `HISILICON_PHY_ID_FESTAV212 (0x20669833)`、
  `HISILICON_PHY_ID_FESTA_S28V112 (0x20669900)`。
- `Makefile`：用 `-include` 强制先加载上面两份覆盖头（内核 `-I include` 排在 `ccflags-y`
  之前，普通 `-I` 会被内核自带头文件遮住）。
- 其余 `hieth.c/mdio.c/phy.c/autoeee.c/hieth_dbg.c/pm.c/festa_*.h` 均为 MV310 SDK 原样代码。

## 构建

在 SDK 根目录（已按 `configs/hi3798mv300/hi3798mv3dmw_hi3798mv300_cfg.mak` 执行过
`source env.sh` 与 `make linux`，存在内核输出目录 `$KOUT`）下：

```sh
export PATH=$PWD/tools/linux/toolchains/arm-histbv320-linux/bin:$PATH
KDIR=$PWD/source/kernel/linux-4.4.y
KOUT=<make linux 产生的内核 O= 输出目录>
make -C "$KDIR" O="$KOUT" ARCH=arm CROSS_COMPILE=arm-histbv320-linux- \
     M="$PWD/custom/hieth-mv310" modules
```

生成 `hi_eth_mv310.ko`（`vermagic: 4.4.35_hi3798mv2x SMP mod_unload ARMv7 p2v8`）。
模块必须与目标内核使用同一份 `.config` 及该内核的 `Module.symvers` 一起编译；目标内核
`.config` 未开启 `CONFIG_MODVERSIONS`。已用这种方式加载到运行 `4.4.35_hi3798mv2x` 的
Hi3798MV310 盒子上验证通过。

## 安装到板子（Debian 11 rootfs）

```sh
cp hi_eth_mv310.ko /lib/modules/4.4.35_hi3798mv2x/extra/
depmod -a 4.4.35_hi3798mv2x
echo hi_eth_mv310 > /etc/modules-load.d/hi_eth.conf
cat > /etc/network/interfaces.d/eth0 <<'EOT'
allow-hotplug eth0
iface eth0 inet dhcp
	hwaddress ether 02:83:9a:af:6a:8a
EOT
```

- 驱动 DT 中没有 `mac-address`，默认每次加载随机 MAC；用 `hwaddress` 固定一个本地管理 MAC
  （按需改成自己的）。
- 重启后 `dmesg | grep -E 'FEPHY|hi_eth_mv310|eth0'` 应看到上面的 attach 日志；插上网线后
  `ip addr show eth0` 应经 dhclient 取得地址，热插未拿到 IP 时执行 `ifup eth0`。
- 若板子靠串口/SSH 远程维护，建议先 `insmod` 确认成功后再写入 `modules-load.d`。

## 已知限制

- 内建旧 `hieth`/`higmac` 仍会在开机时 probe 一次并失败（无副作用）；只有加载本模块后
  `eth0` 才出现。
- 仅验证于 `Hi3798MV310`（chipid `0x0037980300`）板卡；`Hi3798MV300`（`0x0037980210`）用内建
  驱动即可。
- 不涉及硬解：MV310 上 SPC050 的 vfmw 硬解不可用，见 `docs/HARDWARE_ANALYSIS.md` 3.6。
