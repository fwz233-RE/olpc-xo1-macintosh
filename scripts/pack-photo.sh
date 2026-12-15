#!/bin/sh
# Pack a 1984 MacPaint .pntg file onto an 800K HFS floppy image with Type=PNTG Creator=MPNT
set -e
PNTG="$1"
NAME="$2"
OUT="$3"

dd if=/dev/zero of="$OUT" bs=1024 count=800 2>/dev/null
hformat -l "XO-1 Camera" "$OUT" >/dev/null
hmount "$OUT" >/dev/null
hcopy -r "$PNTG" ":$NAME" >/dev/null
hattrib -t PNTG -c MPNT ":$NAME" >/dev/null
humount >/dev/null
chmod 444 "$OUT"
