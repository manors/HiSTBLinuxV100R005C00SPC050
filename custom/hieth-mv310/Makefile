# MV310 (Hi3798MV300H) hieth driver as an out-of-tree module for the box's
# 4.4.35_hi3798mv2x kernel (SPC050 based tree in /root/hirepo).
obj-m += hi_eth_mv310.o
hi_eth_mv310-objs := hieth.o mdio.o phy.o autoeee.o hieth_dbg.o
ccflags-y += -include $(src)/include/linux/hisilicon/cputable.h -include $(src)/include/linux/hisilicon_phy.h
