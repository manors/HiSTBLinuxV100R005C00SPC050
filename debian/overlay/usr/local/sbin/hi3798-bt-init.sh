#!/bin/sh
if [ ! -s /opt/bdaddr ]; then
    BASE_MAC=""
    for iface in eth0 wlan0; do
        if [ -r "/sys/class/net/${iface}/address" ]; then
            CAND=$(cat "/sys/class/net/${iface}/address")
            case "$CAND" in
                ""|00:00:00:00:00:00) ;;
                *) BASE_MAC="$CAND"; break ;;
            esac
        fi
    done
    if [ -n "$BASE_MAC" ]; then
        PREFIX=${BASE_MAC%:*}
        LAST=${BASE_MAC##*:}
        NEXT=$(printf "%02x" $(( (0x$LAST + 1) & 0xff )))
        mkdir -p /opt
        printf "%s:%s\n" "$PREFIX" "$NEXT" > /opt/bdaddr
    fi
fi

if [ ! -d /sys/class/gpio/gpio43 ]; then
    echo 43 > /sys/class/gpio/export 2>/dev/null || true
fi
echo out > /sys/class/gpio/gpio43/direction 2>/dev/null || true
echo 0 > /sys/class/gpio/gpio43/value 2>/dev/null || true
sleep 0.2
echo 1 > /sys/class/gpio/gpio43/value 2>/dev/null || true
sleep 0.5
exec /usr/local/sbin/rtk_hciattach -n -s 115200 /dev/ttyAMA1 rtk_h5
