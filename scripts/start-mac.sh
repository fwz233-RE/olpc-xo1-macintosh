#!/bin/sh
xset b off
xset s off
xset -dpms
xset s noblank
amixer -q sset Master 87% unmute 2>/dev/null || true
amixer -q sset PCM 100% unmute 2>/dev/null || true
amixer -q sset "External Amplifier" unmute 2>/dev/null || true
cat /opt/mac/vMac.ROM /opt/mac/disk*.dsk > /dev/null 2>&1 &
cd /opt/mac
exec /opt/mac/xo1d
