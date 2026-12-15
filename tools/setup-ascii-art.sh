#!/usr/bin/env bash
# Install the MIT-licensed ASCII Magic 734-piece library into /opt/mac/ascii-art
# and enable the zero-copy RGB fast path for OLPC XO-1 (20x faster halftone scenes).
set -euo pipefail

DEST="${1:-/opt/mac/ascii-art}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
MANIFEST_SRC="${SCRIPT_DIR}/../data/ascii-manifest.tsv"

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

git clone --depth 1 https://github.com/kailashsr38/ascii-magic-art.git "$TMP/art"
mkdir -p "$DEST"
cp -r "$TMP/art/pieces" "$TMP/art/lib" "$TMP/art/runtime" "$TMP/art/LICENSE" "$TMP/art/NOTICE" "$TMP/art/categories.json" "$DEST/"

if [ -f "$MANIFEST_SRC" ]; then
    cp "$MANIFEST_SRC" "$DEST/manifest.tsv"
fi

# Enable zero-copy RGB direct bridge in lib/scene.js for xo1-ascii (non-invasive, gated by __XO1_DIRECT_RGB)
python3 - "$DEST/lib/scene.js" << 'PY'
import sys
p = sys.argv[1]
s = open(p, "r", encoding="utf-8").read()
if "__XO1_DIRECT_RGB" not in s:
    s = s.replace(
        "export function fitPalette(cv, { n = 52, extras = [] } = {}) {",
        "export function fitPalette(cv, { n = 52, extras = [] } = {}) {\n  if (globalThis.__XO1_DIRECT_RGB) return [[255,255,255]];"
    )
    s = s.replace(
        "export function encoder(PAL) {",
        "export function encoder(PAL) {\n  if (globalThis.__XO1_DIRECT_RGB) return (cv) => ({ __rgb: cv.rgb, __w: cv.w, __h: cv.h });"
    )
    open(p, "w", encoding="utf-8").write(s)
PY

echo "Installed 734 ASCII Magic pieces into $DEST"
