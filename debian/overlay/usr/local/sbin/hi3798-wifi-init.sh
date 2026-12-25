#!/bin/sh
sysctl -w kernel.hung_task_timeout_secs=0 kernel.hung_task_panic=0 >/dev/null 2>&1 || true
# Power on RTL8822BS (GPIO 35 = gpio4_3) and trigger SDIO card detect
if [ ! -d /sys/class/gpio/gpio35 ]; then
    echo 35 > /sys/class/gpio/export 2>/dev/null || true
fi
echo out > /sys/class/gpio/gpio35/direction 2>/dev/null || true
echo 1 > /sys/class/gpio/gpio35/value 2>/dev/null || true
sleep 0.2
VAL=$(busybox devmem 0xf8a20008 32)
NEW_VAL=$(printf "0x%x" $((VAL | 0x2)))
busybox devmem 0xf8a20008 32 "$NEW_VAL"
sleep 1
modprobe cfg80211 || true
modprobe rtl8822bs || true
