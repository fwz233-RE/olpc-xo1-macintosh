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

# Enable zero-copy RGB/cells bridges + native C noise2/fbm hooks for xo1-ascii (non-invasive, gated by __XO1_*)
python3 - "$DEST" << 'PY'
import sys, os, glob
dest = sys.argv[1]

# 1. lib/scene.js -> __XO1_DIRECT_RGB
p = os.path.join(dest, "lib", "scene.js")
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

# 2. lib/kit.js -> native C __xo1_noise2 / __xo1_fbm
kp = os.path.join(dest, "lib", "kit.js")
ks = open(kp, "r", encoding="utf-8").read()
if "__xo1_noise2" not in ks:
    ks = ks.replace(
        "export function noise2(x, y, seed = 0) {",
        "export function noise2(x, y, seed = 0) {\n  if (globalThis.__xo1_noise2) return globalThis.__xo1_noise2(x, y, seed);"
    )
    ks = ks.replace(
        "export function fbm(x, y, octaves = 4, seed = 0) {",
        "export function fbm(x, y, octaves = 4, seed = 0) {\n  if (globalThis.__xo1_fbm) return globalThis.__xo1_fbm(x, y, octaves, seed);"
    )
    open(kp, "w", encoding="utf-8").write(ks)

# 3. lib/image.js -> __XO1_DIRECT_CELLS zero-string Uint8Array bridge
ip = os.path.join(dest, "lib", "image.js")
ims = open(ip, "r", encoding="utf-8").read()
if "__XO1_DIRECT_CELLS" not in ims and "    return (t) => {" in ims:
    fast_fn = """    if (globalThis.__XO1_DIRECT_CELLS) {
      const Cflat = new Uint8Array(W * H), Lflat = new Int8Array(W * H);
      for (let y = 0; y < H; y++) {
        const cr = data.color[y] || "", lr = data.level[y] || "", off = y * W;
        for (let x = 0; x < W; x++) { Cflat[off + x] = x < cr.length ? cr.charCodeAt(x) : 32; Lflat[off + x] = x < lr.length ? (lr.charCodeAt(x) - 48) : -1; }
      }
      const outLv = new Uint8Array(W * H), outCo = new Uint8Array(W * H);
      const DARK_C = DARK.charCodeAt(0), LIGHT_C = LIGHT.charCodeAt(0), cHash = globalThis.__xo1_hash2 || hash;
      const dot = (x, y, k, lv) => { x = Math.round(x); y = Math.round(y); if (x < 0 || y < 0 || x >= W || y >= H) return; const o = y * W + x; outLv[o] = lv; outCo[o] = k; };
      const blob = (x, y, r, k, lv) => { const ri = Math.ceil(r); for (let yy = -ri; yy <= ri; yy++) for (let xx = -ri; xx <= ri; xx++) if (xx * xx + yy * yy <= r * r + 0.5) dot(x + xx, y + yy, k, lv); };
      return (t) => {
        const swell = breathe ? Math.sin(t * 0.7) * breathe * 2 : 0;
        const glintPos = glint ? (((t % glint.every) / glint.every) * (W + H * 2 + glint.width * 2) - glint.width) : -9999;
        const flicker = Math.floor(t * 2);
        for (let y = 0; y < H; y++) {
          const off = y * W, shift = y < drift ? Math.floor(t * 1.5 * (1 - y / drift) + 0.5) : 0;
          const wetRow = y >= water, wetDx = wetRow ? Math.round(Math.sin(y * 0.9 + t * 2.2) * 1.2) : 0;
          for (let x = 0; x < W; x++) {
            let sx = x;
            if (shift) sx = (((x - shift) % W) + W) % W;
            const wet = wetRow && x >= wl;
            if (wet) { sx = x + wetDx; if (sx < 0) sx = 0; else if (sx >= W) sx = W - 1; }
            const si = off + sx, di = off + x, k = Cflat[si], lv0 = Lflat[si];
            if (k === 32 || lv0 < 0) { outLv[di] = 255; outCo[di] = 32; continue; }
            if (lv0 === 0) { outLv[di] = 0; outCo[di] = k; continue; }
            let v = lv0 + swell;
            if (wet) v += Math.sin(x * 0.45 + t * 3.1 + y * 0.7) * 1.4;
            if (glint) { const d = Math.abs(x + y * 2 - glintPos); if (d < glint.width) v += (1 - d / glint.width) * 2.5; }
            if (twinkle && lv0 >= 5 && cHash(x, y, flicker) < twinkle * 0.06) v += 3;
            let lv = (v + 0.5) | 0; if (lv < 0) lv = 0; else if (lv > 7) lv = 7;
            outLv[di] = lv; outCo[di] = k;
          }
        }
        for (const [bx, ht, lean, fl] of palms) {
          const sway = Math.sin(t * 0.6 + bx * 9) * 0.01 * W, x0 = bx * W, y0 = H + 2, x1 = x0 + lean * W + sway, y1 = H - ht * H;
          const cx = x0 + lean * W * 0.15, cy = (y0 + y1) / 2;
          for (let i = 0; i <= 90; i++) { const u = i / 90, x = (1 - u) * (1 - u) * x0 + 2 * (1 - u) * u * cx + u * u * x1, y = (1 - u) * (1 - u) * y0 + 2 * (1 - u) * u * cy + u * u * y1; blob(x, y, u < 0.35 ? 2 : u < 0.8 ? 1.5 : 1, DARK_C, 0); }
          const L0 = fl * W;
          for (let f = 0; f < 11; f++) {
            const side = f < 5.5 ? -1 : 1, spread = (f / 10) * Math.PI, ang = Math.PI + spread + Math.sin(t * 0.9 + f * 1.7 + bx * 7) * 0.05;
            const L = L0 * (0.75 + 0.3 * Math.sin(f * 2.3 + 1)), lift = Math.sin(spread) * 0.55;
            for (let i = 0; i <= 50; i++) {
              const u = i / 50, x = x1 + Math.cos(ang) * L * u, y = y1 - lift * L * u * 0.7 + (u * u) * L * 0.62;
              blob(x, y, u < 0.5 ? 1 : 0, DARK_C, 0);
              if (i % 3 === 0 && u > 0.12) { const n = Math.max(1, Math.round(3.4 * (1 - u))); for (let k = 1; k <= n; k++) { dot(x - k * 0.5 * side * 0.3, y + k, DARK_C, 0); dot(x + Math.cos(ang) * 0.5, y + k * 0.8, DARK_C, 0); } }
            }
          }
          blob(x1, y1 + 1, 2, DARK_C, 0); blob(x1 - 1.5, y1 + 3, 1, DARK_C, 0); blob(x1 + 1.5, y1 + 3, 1, DARK_C, 0);
        }
        if (flock.length) {
          const per = 22, bt = (t % per) / per, fx = W + 20 - bt * (W + 60), fy = H * 0.22 + Math.sin(bt * 5) * 5;
          for (const b of flock) {
            const x = fx + b.dx * b.sp, y = fy + b.dy + Math.sin(t * 1.5 + b.ph) * 1.5, up = Math.sin(t * 8 + b.ph) > 0;
            dot(x, y, DARK_C, 0); dot(x - 1, y + (up ? -1 : 0), DARK_C, 0); dot(x + 1, y + (up ? -1 : 0), DARK_C, 0);
            if (!up) { dot(x - 2, y + 1, DARK_C, 0); dot(x + 2, y + 1, DARK_C, 0); }
          }
        }
        if (motion.shooting) {
          const per = 9, st = (t % per) / per;
          if (st < 0.09) { const k = st / 0.09, sx = W * (0.25 + 0.4 * Math.floor(t / per) % 2 * 0.5), sy = H * 0.12;
            for (let i = 0; i < 14; i++) { const u = k - i * 0.012; if (u < 0) break; dot(sx + u * W * 0.5, sy + u * H * 0.18, LIGHT_C, i < 3 ? 7 : Math.max(3, 6 - (i >> 2))); } }
        }
        return { __lv: outLv, __co: outCo, __w: W, __h: H };
      };
    }
    return (t) => {"""
    ims = ims.replace("    return (t) => {", fast_fn, 1)
    open(ip, "w", encoding="utf-8").write(ims)

# 4. Hand-built square scenes -> __XO1_DIRECT_RGB + memoized hex() cache
import re
for fp in glob.glob(os.path.join(dest, "pieces", "*.js")):
    fs = open(fp, "r", encoding="utf-8").read()
    changed = False
    if "const hex = (h) => [1, 3, 5].map((i) => parseInt(h.slice(i, i + 2), 16));" in fs:
        fs = fs.replace(
            "const hex = (h) => [1, 3, 5].map((i) => parseInt(h.slice(i, i + 2), 16));",
            "const _HX = new Map(); const hex = (h) => { let v = _HX.get(h); if (!v) { v = [parseInt(h.slice(1, 3), 16), parseInt(h.slice(3, 5), 16), parseInt(h.slice(5, 7), 16)]; _HX.set(h, v); } return v; };"
        )
        changed = True
    if "nearest(" in fs and "__XO1_DIRECT_RGB" not in fs:
        m = re.search(r'function\s+encoder\s*\([^)]*\)\s*\{', fs)
        if m:
            fs = fs[:m.end()] + '\n  if (globalThis.__XO1_DIRECT_RGB) return (out) => ({ __rgb: out && out.rgb ? out.rgb : out, __w: W, __h: H });' + fs[m.end():]
            changed = True
        elif "const finish = () => {" in fs:
            fs = fs.replace("const finish = () => {", "const finish = () => {\n    if (globalThis.__XO1_DIRECT_RGB) return { __rgb: out, __w: W, __h: H };", 1)
            changed = True
        elif "    const text = [], color = [];" in fs:
            fs = fs.replace("    const text = [], color = [];", "    if (globalThis.__XO1_DIRECT_RGB) return { __rgb: out, __w: W, __h: H };\n    const text = [], color = [];", 1)
            changed = True
    if changed:
        open(fp, "w", encoding="utf-8").write(fs)
PY

echo "Installed 734 ASCII Magic pieces into $DEST"
