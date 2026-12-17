# OLPC XO-1 × 1984 Macintosh Plus + Retro Handheld Workstation

> **Turn a 2007 OLPC XO-1 (433 MHz AMD Geode LX, 256 MB RAM, 1200×900 dual-mode sunlight-readable E-Paper LCD) into a bare-metal-feel 1984 Macintosh Plus — complete with a 1984 DeepSeek AI Voice Assistant (bilingual CN/EN with 1984 MacinTalk Keynote voice + Web Search), 1-bit NetEase Cloud Music, 1-bit Bilibili Cinema ("Bili 1984"), a modern dark Linux Host Shell, a 60 FPS GB / GBC / GBA / PICO-8 handheld console, and a 734-piece ASCII Magic screensaver.**
>
> 把一台 2007 年的 **OLPC XO-1**（433MHz 老处理器、256MB 内存、1200×900 反射式阳光电子纸双模屏）彻底改造成一台**原生手感 1984 Macintosh Plus** + **1984 中英双语 DeepSeek AI 语音助手（联网搜索 + 当年乔布斯发布会 MacinTalk 经典声线）** + **1984 1-bit 网易云黑胶播放器** + **Bili 1984 1-bit 弹幕影院** + **现代解离风中文宿主机** + **60 帧全速 GB / GBC / GBA / PICO-8 掌机** + **734 款动画原生全屏 ASCII 艺术屏保**。

<p align="center">
  <img src="docs/images/xo1-mac-laptop.jpg" width="49%" alt="OLPC XO-1 running 1984 Macintosh in Laptop Mode" />
  <img src="docs/images/xo1-mac-tablet.jpg" width="49%" alt="OLPC XO-1 running 1984 Macintosh in Folded Tablet Mode" />
</p>

中文精简功能与经典软件历史参考：[docs/video-reference.md](docs/video-reference.md) · [PDF 拍摄参考手册 (2 页 A4)](docs/XO1-Macintosh-Guide-ZH.pdf)

---

## Highlights · 核心特性

### 1. Authentic 1984 Macintosh Plus (Direct `/dev/fb0` Zero-Border 1200×900)
- **Exact Pixel-Doubled 600×450 @ 2x (`1200×900`)** Landscape & **450×600 @ 2x** Portrait (`patches/patch_minivmac_v2.py`) — zero black borders, razor-sharp 1-bit pixels.
- **Direct `/dev/fb0` mmap + 8 KB L1-Cached Lookup Table Blitter**: bypasses slow X11 `XPutImage` completely (`Xorg` drops to `0%` CPU during Mac use), compiled with `-O3 -fomit-frame-pointer -march=geode -mno-sse -mno-sse2` and `AutoSlow` disabled.
- **Classic 1984 1-bit English OSD**: Brightness, Volume, E-Paper, Speed, and Screenshot popups blend natively into the 1984 desktop with double borders, hard drop shadows, and crisp pixel icons.
- **Hardware-Native Creative Extras**:
  - **Atkinson 1984 Camera (`F1`)**: live OV7670 V4L2 viewfinder with Bill Atkinson dithering -> auto-packs genuine MacPaint `.PNTG` HFS floppy and hot-mounts onto the Mac desktop.
  - **1984 Macintosh AI Assistant (`Search` key)**: bilingual CN/EN 1-bit Desk Accessory powered by DeepSeek (`deepseek-flash` + Web Search `/v1/tools/search` + ASR + TTS + custom C 18-band **1984 MacinTalk Keynote Voice DSP** `src/mac-voice-fx.c`). Operates strictly inside 1984 Macintosh (open disks, create MacWrite notes / 1-bit MacPaint art floppies, type ASCII, control NetEase 1984 & Bili 1984 by voice!).
  - **NetEase Cloud 1984 (`Alt+M` / Host `9`)**: 1-bit Atkinson spinning vinyl turntable + pure-Python EAPI (zero SSE2) + 1-bit QR login + synced LRC lyrics + `mpg123` background playback.
  - **Bili 1984 (`Alt+B` / Host `0`)**: 3×2 1-bit Atkinson video thumbnail wall + huge **800×450 1984 QuickTime Cinema** (`AV_CODEC_FLAG_GRAY` chroma-skip H.264 decoder `src/bili-player.c`) + 6-lane 1-bit scrolling Danmaku + 1-bit QR login + `<5%` CPU Audio-Only background podcast mode.
  - **FatBits Cursor Loupe (`7-dot slider`)**: live 2x / 3x / 4x cursor-following pixel magnifier with FatBits grid.
  - **ALSA XRUN Auto-Recovery + RAM Disk Pre-Warm**: zero `Broken pipe` audio hangs across suspend/resume, and all Mac disks pre-warmed into RAM page cache at boot.

<p align="center">
  <img src="docs/images/mac-1984-osd.png" width="49%" alt="1984 Macintosh Direct fb0 Desktop with 1-bit Brightness OSD" />
  <img src="docs/images/mac-classics-moose.png" width="49%" alt="1984 Macintosh Classics Disk and Talking Moose" />
</p>

### 2. Modern Chinese Linux Host Shell ("解离感" 宿主机壳)
- Press the **Frame key** (or **short-press the Power Button** in tablet mode) to suspend 1984 Mac safely and drop into a contemporary dark obsidian 16-bit Linux Host Shell (`src/xo1_shell.c`) with FreeType anti-aliased Inter + WQY MicroHei typography.
- **Giant 840×630 Live Mac Preview** (bilinear 5→7 moiré-free upscale) alongside Handheld Games, PNG Screenshot Manager (with LAN phone download), Wi-Fi scanner/connector, One-Click Disk Restore, and TTY1 Console exit.
- **100% Bezel-Gamepad Navigable**: fold the XO-1 into a slate tablet (no keyboard needed) and control every screen, slider, confirmation dialog, and game with the left D-pad + right `✓ × ○ □` + Power Button + Rotate Button.

<p align="center">
  <img src="docs/images/host-shell-overview.png" width="49%" alt="Modern Chinese Linux Host Shell Overview" />
  <img src="docs/images/host-shell-games.png" width="49%" alt="Handheld Games Launcher with Bezel Controls" />
</p>

### 3. Ultra-Light Native Handheld Runner (`xo1-emu`) — GB / GBC / GBA / PICO-8
Built from scratch in pure C (`src/xo1-emu.c`) specifically for the 433 MHz Geode LX (no SSE, no GPU acceleration):
- **Direct `/dev/fb0` Write-Only L1 Row Scaler** (zero VRAM reads, dirty-row skipping) with exact integer scaling:
  - **GB / GBC (`160×144`) → 6x (`960×864`)** via `gambatte_libretro.so` — **129 FPS** benchmarked (locked 60 FPS in-game).
  - **GBA (`240×160`) → 5x (`1200×800`)** via `gpsp_libretro.so` (x86_32 dynarec) / `mgba_libretro.so` — **165 FPS** benchmarked.
  - **PICO-8 (`128×128`) → 7x (`896×896`)** via `fake08_libretro.so` — **103 FPS** benchmarked.
- **Zero-Crackle 48 kHz Native ALSA Audio Engine**: fixed-point 16.16 resampler directly into CS5535 `dmixer` (256-frame batches, lazy priming, proactive video-blit protection) — **0 ALSA xruns** verified across all 3 platforms.
- **Phone LAN Web Uploader** (`tools/shots-share.py` on port `8080`): upload `.gb / .gbc / .gba / .p8 / .p8.png / .zip` ROMs and browse/download PNG screenshots straight from your phone browser.

<p align="center">
  <img src="docs/images/handheld-gbc-6x.png" width="32%" alt="GBC 6x Integer Scaled" />
  <img src="docs/images/handheld-gba-5x.png" width="32%" alt="GBA 5x Full Width" />
  <img src="docs/images/handheld-pico8-7x.png" width="32%" alt="PICO-8 7x Square Screen" />
</p>

### 4. Native Full-Screen ASCII Magic Screensaver (`xo1-ascii`) — 734 Animations
Embeds **QuickJS** (ES2023 modules, pure C, zero Node.js/SSE2 dependency) directly inside a native C `/dev/fb0` renderer (`src/xo1-ascii.c`) to play all **734 open-source animations** from [ASCII Magic](https://www.ascii-magic.com/ascii) offline at full `1200×900` resolution:
- **5-Minute Idle Auto-Play in Host Shell** ("Macintosh 缩小状态") + instant manual launch (`6: ASCII 屏保`), while streamlining the right-rail power section (`7: 重启 Mac` | `8: 安全关机`).
- **Designer-Intended Complete Cycles**: `tools/gen-ascii-manifest.cjs` statically and dynamically probes every piece's real cycle duration (e.g. `11.1s`, `24.6s`, `41.6s`) into `data/ascii-manifest.tsv` — Fisher-Yates shuffled with zero repeats, advancing only after each piece finishes its intended cycle.
- **Dual Specialized Renderers**:
  - **585 Text / Box-Drawing / Braille / ANSI Pieces**: FreeType `DejaVuSansMono` glyph cache + procedural pixel-exact Braille (`U+2800–U+28FF`) & block elements (`20–26 FPS`).
  - **149 Square-Cell (`192×108`) Halftone Picture Pieces**: zero-copy `__XO1_DIRECT_RGB` bridge directly from QuickJS `TypedArray` into 5-level circular RGB565 halftone dots (**20x speedup** to `~12 FPS` on Geode LX).
- **Instant Interruption**: QuickJS interrupt handler aborts even heavy scene loads in `< 5 ms`; press the **Rotate button** to jump to a random next piece, or any other key / touchpad / Power short press to wake cleanly back to Host Shell (`0.18s`).

<p align="center">
  <img src="docs/images/ascii-text-scramble.png" width="32%" alt="ASCII Magic Text Scramble" />
  <img src="docs/images/ascii-tcp-handshake.png" width="32%" alt="ASCII Magic TCP Handshake Ladder" />
  <img src="docs/images/ascii-halftone-abu-simbel.png" width="32%" alt="ASCII Magic Halftone Abu Simbel Colossi" />
</p>

### 5. 1984 Macintosh AI Assistant + NetEase Cloud 1984 + Bili 1984 Cinema
Three pure 1-bit 1984 Desk Accessories built directly into `xo1d` with `XGrabKeyboard` isolation, local-only `600` credential storage (`/opt/mac/deepseek.key`, `/opt/mac/ncm.cookie`, `/opt/mac/bili.cookie` — never included in releases), and full voice cross-integration:

<p align="center">
  <img src="docs/images/agent-1984-chat.png" width="49%" alt="1984 Macintosh Assistant with DeepSeek Web Search & 1984 MacinTalk Voice" />
  <img src="docs/images/netease-1984-qr.png" width="49%" alt="NetEase Cloud 1984 Spinning Atkinson Vinyl, Synced Lyrics & 1-bit QR Login" />
</p>
<p align="center">
  <img src="docs/images/bili-1984-wall.png" width="49%" alt="Bili 1984 3x2 Atkinson 1-bit Video Thumbnail Wall" />
  <img src="docs/images/bili-1984-cinema.png" width="49%" alt="Bili 1984 800x450 QuickTime 1-bit Cinema & Danmaku" />
</p>

---

## Architecture · 系统架构

```mermaid
flowchart LR
    HW["XO-1 Hardware\n(evdev Bezel / Power / Rotate / DCON / OV7670)"] --> XO1D["xo1d\nHardware Supervisor & 1984 Overlays"]
    XO1D <-->|"UNIX DGRAM\n/run/xo1-mac.sock"| MVM["Patched Mini vMac\n(Direct /dev/fb0 + 8KB LUT)"]
    XO1D --> SHELL["xo1_shell\n(Modern 16-bit Chinese Host UI)"]
    SHELL -->|"LAN :8080"| WEB["shots-share.py\n(Phone ROM & Shot Portal)"]
    SHELL -->|"Wi-Fi"| WIFI["wifi-ctl.py\n(wpa_cli + dhclient)"]
    XO1D -->|"SIGSTOP Mac\nLaunch Game"| EMU["xo1-emu\n(Direct /dev/fb0 + 48kHz ALSA)"]
    EMU --> CORES["Libretro Cores\nGambatte / gpSP / mGBA / fake-08"]
    XO1D -->|"5-min Idle / Card 6\nSIGUSR1 Next"| ASCII["xo1-ascii\n(Embedded QuickJS + Direct /dev/fb0)"]
    ASCII --> ART["734 ASCII Magic Pieces\n(Text / Braille / Halftone Dots)"]
```

---

## Controls · 按键映射（笔记本 & 折叠平板双形态）

### Folded Tablet / Handheld Mode (No Keyboard Needed · 平板纯按键全控)
| Physical Button | In 1984 Mac | In Host Shell ("解离状态") | In ASCII Screensaver | In GB / GBA / PICO-8 |
| :--- | :--- | :--- | :--- | :--- |
| **Left D-Pad** | Mouse cursor | Move highlight / adjust brightness & volume | Exit back to Host Shell | Game D-Pad |
| **Right `✓` (`BTN_EAST`)** | Drag Lock | Confirm / Launch / Toggle E-Paper or Mute | Exit back to Host Shell | A (PICO-8: O) |
| **Bottom `×` (`BTN_SOUTH`)** | Mouse click | Back / Return to 1984 Mac | Exit back to Host Shell | B (PICO-8: X) |
| **Top `○` (`BTN_NORTH`)** | Page Up (`○+□` opens Host Shell) | Quick jump to Games / Phone Upload | Exit back to Host Shell | Start / Menu (GBA L/R mode: R) |
| **Left `□` (`BTN_WEST`)** | Page Down | Switch panel zone / Refresh | Exit back to Host Shell | Select (GBA L/R mode: L) |
| **Bottom-Left Rotate Key** | **Rotate Display (`0° / 90° / 180° / 270°`)** | **1-Tap Toggle: E-Paper Reflective ↔ Backlight** | **Random Next Animation (`SIGUSR1`)** | GB Palette / GBA L/R Toggle |
| **Bottom-Right Power Button** | **Short press**: Open Host Shell · **Hold 4s**: Hardware EC Power Off | **Short press**: Step Back → 1984 Mac | **Short press**: Exit back to Host Shell (`0.18s`) | **Short press**: Save SRAM & exit to Games list (`0.2s`) |

### Laptop Top-Row Keys · 笔记本顶部功能键
- **Search (Magnifying Glass)**: 1984 Macintosh AI Assistant (DeepSeek Voice / Web / Mac / Music / Bili control)
- **`Alt+M` / Host `9`**: NetEase Cloud 1984 (`Alt+Space` Play/Pause, `Alt+←/→` Prev/Next in background)
- **`Alt+B` / Host `0`**: Bili 1984 (3×2 Video Wall + 800×450 1-bit Cinema + Danmaku + Audio-Only Podcast)
- **Circle 1 (`F1`)**: Atkinson 1984 Camera (`Space/Enter` to snap → mounts MacPaint floppy)
- **Circle 2 (`F2`)**: Sunlight E-Paper Reading Mode (auto-freezes DCON after 3s idle in Mac; never freezes during gameplay)
- **Circle 3 (`F3`)**: Mac Speed `8x Smooth` ↔ `1x Classic (8MHz)` (in games: Fast-Forward)
- **Circle 4 (`F4`)**: Instant lossless PNG Screenshot (`/opt/mac/screenshots/`)
- **7-Dot Slider (`F5–F8`)**: FatBits Cursor Magnifier (`Off / 2x / 3x / 4x+Grid`)
- **Brightness / Volume Keys**: Classic 1-bit Mac OSD in Mac; live dock bars in Host Shell
- **Double-Square (`F12`)**: Quit current Mac app (`Cmd+Q`)
- **Hollow Frame (`Menu`)**: Toggle Modern Linux Host Shell

---

## Build & Install (Debian 12 i386 on OLPC XO-1)

### 1. Dependencies
```bash
sudo apt-get update
sudo apt-get install -y gcc g++ make libx11-dev libxext-dev libfreetype-dev \
    libpng-dev libasound2-dev libavformat-dev libavcodec-dev libswresample-dev \
    libavutil-dev hfsutils mpg123 python3 python3-pil python3-qrcode \
    fonts-wqy-microhei fonts-dejavu-core
```

### 2. Build & Install `xo1d`, `xo1-emu`, Scripts & Services
```bash
make
sudo make install
```

### 3. Build Patched Mini vMac (Landscape + Portrait Direct `/dev/fb0`)
Download Mini vMac `36.04` source tarball (`minivmac-36.04.src.tgz`), then run:
```bash
build_mvm() {
  MODE="$1"; HRES="$2"; VRES="$3"; OUT="$4"
  rm -rf /tmp/mvm_build && mkdir -p /tmp/mvm_build
  tar -xzf minivmac-36.04.src.tgz -C /tmp/mvm_build --strip-components=1
  cd /tmp/mvm_build
  gcc -O0 setup/tool.c -o setup_t
  ./setup_t -t lx86 -m Plus -hres "$HRES" -vres "$VRES" -sound 1 -snd-api alsa \
    -fullscreen 1 -var-fullscreen 1 -magnify 1 -mf 2 -ci 0 -speed 3 -as 0 \
    -sony-dc42 1 -sony-sum 1 -sony-tag 1 -drives 12 > setup.sh
  sh setup.sh
  python3 /path/to/patches/patch_minivmac_v2.py "$MODE"
  sed -i 's/-Os/-O3 -fomit-frame-pointer -march=geode -mno-sse -mno-sse2/g; s/-O2 /-O3 -fomit-frame-pointer -march=geode -mno-sse -mno-sse2 /g' Makefile
  make -j1
  sudo install -m 755 minivmac "$OUT"
}

build_mvm landscape 608 450 /opt/mac/minivmac
build_mvm portrait  480 600 /opt/mac/minivmac-portrait
```

### 4. Libretro Cores (Optional Handheld Support)
Place your i386 libretro cores in `/opt/mac/cores/`:
- `gambatte_libretro.so` (GB / GBC — Debian `libretro-gambatte`)
- `gpsp_libretro.so` (GBA with `HAVE_DYNAREC=1 CPU_ARCH=x86_32`) and/or `mgba_libretro.so`
- `fake08_libretro.so` (PICO-8 — built from `jtothebell/fake-08`)

### 5. Build & Install Native ASCII Magic Screensaver (Optional)
Build `libquickjs.a` from `bellard/quickjs` (compile `quickjs.c` with `-O1 -march=geode -mno-sse -mno-sse2` on Geode LX to avoid GCC `-O2` RAM exhaustion), then:
```bash
make ascii QUICKJS_DIR=/path/to/quickjs
sudo install -m 755 xo1-ascii /opt/mac/xo1-ascii
sudo bash tools/setup-ascii-art.sh /opt/mac/ascii-art
```

### 6. Supply Your Own Macintosh ROM & Disks
> **Legal Note**: No copyrighted Apple ROMs, Mac OS system disks, or commercial game ROMs are included in this repository.

Place your own files in `/opt/mac/`:
- `/opt/mac/vMac.ROM` (128 KB Macintosh Plus ROM)
- `/opt/mac/disk1.dsk` … `disk5.dsk` (System 6.0.8 boot disk & HFS app/game volumes)
- `/opt/mac/roms/` (optional `.gb`, `.gbc`, `.gba`, `.p8`, `.p8.png` homebrew/games)

Enable and start on boot:
```bash
sudo systemctl enable --now macintosh.service
```

---

## License
Code in this repository is released under the [MIT License](LICENSE). Third-party projects referenced or bundled in releases (Mini vMac, QuickJS, [ASCII Magic](https://github.com/kailashsr38/ascii-magic-art) — MIT with Unsplash NOTICE for `ocean-sunset.js` & `starry-ridge.js`, Gambatte, gpSP, mGBA, fake-08) retain their respective open-source licenses.
