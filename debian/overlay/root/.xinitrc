export LANG=C.UTF-8
export SHELL=/bin/bash
[ -f /etc/profile ] && source /etc/profile
[ -f /root/.bashrc ] && source /root/.bashrc
xset s off
xset -dpms
xset s noblank
export NO_AT_BRIDGE=0
export GTK_MODULES=gail:atk-bridge
export QT_ACCESSIBILITY=1
exec dbus-run-session -- startlxde
