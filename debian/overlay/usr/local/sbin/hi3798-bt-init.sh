#!/bin/sh
if [ ! -d /sys/class/gpio/gpio43 ]; then
    echo 43 > /sys/class/gpio/export 2>/dev/null || true
fi
echo out > /sys/class/gpio/gpio43/direction 2>/dev/null || true
echo 0 > /sys/class/gpio/gpio43/value 2>/dev/null || true
sleep 0.2
echo 1 > /sys/class/gpio/gpio43/value 2>/dev/null || true
sleep 0.5
exec /usr/local/sbin/rtk_hciattach -n -s 115200 /dev/ttyAMA1 rtk_h5
