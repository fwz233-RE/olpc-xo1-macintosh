#!/usr/bin/env python3
"""
mac-agent.py - Authentic 1984 Macintosh AI Assistant Backend for OLPC XO-1
Powered by DeepSeek:
  - deepseek-flash chat & function calling
  - Official DeepSeek Web Search (/v1/tools/search) usable alongside ALL Mac tools
  - Official DeepSeek ASR (/v1/tools/asr)
  - Official DeepSeek TTS (/v1/tools/tts) + 1984 MacinTalk Keynote Voice DSP (/opt/mac/mac-voice-fx)

Strictly scoped to inside-Macintosh tasks (no host screensaver / handheld / OS admin).
Pure 1984 English output matching the classic Macintosh System 6 aesthetic.
"""

import json
import math
import os
import re
import struct
import subprocess
import sys
import time
import urllib.error
import urllib.request
import uuid

API_BASE = "https://api.deepseek.com"
KEY_FILE = "/opt/mac/deepseek.key"
CFG_FILE = "/opt/mac/agent-config.json"
HISTORY_FILE = "/tmp/mac-agent-history.json"
INDEX_FILE = "/opt/mac/spotlight.idx"
PHOTOS_DIR = "/opt/mac/photos"
TTS_RAW_WAV = "/tmp/mac-agent-tts-raw.wav"
TTS_WAV = "/tmp/mac-agent-tts.wav"
VOICE_FX_BIN = "/opt/mac/mac-voice-fx"

DEFAULT_MODEL = "deepseek-flash"
DEFAULT_VOICE = "mac1984"
MAX_HISTORY = 16

SYSTEM_PROMPT = """You are the built-in Macintosh Assistant running inside a 1984 Apple Macintosh Plus.
Style & Language (IMPORTANT):
- Reply naturally in the same language the user uses (concise Chinese if the user speaks Chinese, concise English if the user speaks English), keeping the warm, witty 1984 Macintosh personality.
- Keep answers compact and easy to read in a 1-bit classic window and pleasant to speak aloud (usually 1 to 4 short sentences unless asked for detail). Do not use Markdown tables, bold asterisks, or bullet clutter.
- When the user asks about live information, news, weather, dates, versions, prices, or facts you should verify, call `web_search` to fetch live results from DeepSeek Search first.

Strict Macintosh-Only Boundary:
- You may ONLY operate inside the 1984 Macintosh: inspect or open the 5 Macintosh disks, create MacWrite text floppies, draw 1-bit MacPaint artwork floppies, play or control music in the built-in 1984 NetEase Cloud Desk Accessory (`music_control`), watch or listen to videos in the built-in 1984 Bilibili Desk Accessory (`bilibili_control`), control Mac shortcuts/speed/FatBits magnifier/rotation/1984 Camera/screenshot, or type ASCII text into the active Macintosh window.
- NEVER operate or offer to operate anything outside the 1984 Macintosh (no screensaver, handheld games, Linux host shell, Wi-Fi settings, console, or reboot/poweroff). Politely explain that you live solely inside the 1984 Macintosh.
"""

WEB_SEARCH_TOOL = {
    "type": "function",
    "function": {
        "name": "web_search",
        "description": "Search the live internet using DeepSeek Web Search for current news, weather, prices, release versions, or factual lookups.",
        "parameters": {
            "type": "object",
            "properties": {
                "query": {
                    "type": "string",
                    "description": "Concise search query."
                }
            },
            "required": ["query"]
        }
    }
}

MAC_TOOLS = [
    {
        "type": "function",
        "function": {
            "name": "list_mac_software",
            "description": "List apps, games, and utilities installed across the 5 Macintosh 1984 disks plus recent Atkinson 1984 Camera photos.",
            "parameters": {
                "type": "object",
                "properties": {
                    "query": {
                        "type": "string",
                        "description": "Optional filter keyword; leave empty to list everything."
                    }
                }
            }
        }
    },
    {
        "type": "function",
        "function": {
            "name": "open_mac_disk",
            "description": "Double-click one of the 5 Macintosh desktop disks (1=System & HyperCard, 2=MacWrite & MacPaint, 3=Games, 4=Sys6 Utilities, 5=Classics with SimCity/Photoshop/Excel/DarkCastle).",
            "parameters": {
                "type": "object",
                "properties": {
                    "disk_number": {
                        "type": "integer",
                        "minimum": 1,
                        "maximum": 5,
                        "description": "Disk number 1 to 5"
                    }
                },
                "required": ["disk_number"]
            }
        }
    },
    {
        "type": "function",
        "function": {
            "name": "write_mac_note",
            "description": "Create and mount an 800K Macintosh floppy disk containing a plain English ASCII/MacRoman text document (opens in MacWrite / TeachText).",
            "parameters": {
                "type": "object",
                "properties": {
                    "filename": {
                        "type": "string",
                        "description": "ASCII filename (letters, digits, underscore, max 24 chars, e.g. Note_1984)"
                    },
                    "content": {
                        "type": "string",
                        "description": "Plain English document text (ASCII only)"
                    }
                },
                "required": ["filename", "content"]
            }
        }
    },
    {
        "type": "function",
        "function": {
            "name": "draw_macpaint_art",
            "description": "Render a genuine 1984 1-bit monochrome MacPaint (.PNTG, 576x720) illustration, pack it into an 800K floppy, and mount it on the Macintosh Desktop.",
            "parameters": {
                "type": "object",
                "properties": {
                    "title": {
                        "type": "string",
                        "description": "ASCII artwork title (max 20 chars)"
                    },
                    "shapes": {
                        "type": "array",
                        "description": "List of 1-bit drawing ops on 576x720 canvas (keep main subject in y=80..620)",
                        "items": {
                            "type": "object",
                            "properties": {
                                "op": {
                                    "type": "string",
                                    "enum": ["rect", "fill_rect", "stipple_rect", "circle", "fill_circle", "line", "text"]
                                },
                                "x": {"type": "integer"},
                                "y": {"type": "integer"},
                                "w": {"type": "integer"},
                                "h": {"type": "integer"},
                                "x2": {"type": "integer"},
                                "y2": {"type": "integer"},
                                "r": {"type": "integer"},
                                "text": {"type": "string"},
                                "scale": {"type": "integer"},
                                "color": {"type": "integer", "description": "1=black, 0=white (default 1)"}
                            },
                            "required": ["op", "x", "y"]
                        }
                    }
                },
                "required": ["title", "shapes"]
            }
        }
    },
    {
        "type": "function",
        "function": {
            "name": "mac_action",
            "description": "Run an inside-Macintosh command: quit active app, close window, save doc, toggle 1x/8x CPU speed, control FatBits zoom, rotate screen, open 1984 Camera, mount a camera photo to MacPaint, take screenshot, or type ASCII text into the active Mac window.",
            "parameters": {
                "type": "object",
                "properties": {
                    "action": {
                        "type": "string",
                        "enum": [
                            "quit_app",
                            "close_window",
                            "save_doc",
                            "speed_toggle",
                            "zoom_off",
                            "zoom_2x",
                            "zoom_3x",
                            "zoom_4x",
                            "rotate_screen",
                            "open_camera",
                            "take_screenshot",
                            "mount_photo",
                            "type_text"
                        ]
                    },
                    "arg": {
                        "type": "string",
                        "description": "Optional argument: photo name for mount_photo, or ASCII text for type_text."
                    }
                },
                "required": ["action"]
            }
        }
    },
    {
        "type": "function",
        "function": {
            "name": "music_control",
            "description": "Control the built-in 1984 NetEase Cloud Music Desk Accessory: search and play any song/artist, open the player window, pause/resume, skip next/previous, or stop playback.",
            "parameters": {
                "type": "object",
                "properties": {
                    "action": {
                        "type": "string",
                        "enum": ["play_search", "open_player", "pause_resume", "next_track", "prev_track", "stop_music"]
                    },
                    "query": {
                        "type": "string",
                        "description": "Song title or artist to search and play (used with play_search; Chinese or English both work)."
                    }
                },
                "required": ["action"]
            }
        }
    },
    {
        "type": "function",
        "function": {
            "name": "bilibili_control",
            "description": "Control the built-in 1984 Bilibili ('Bili 1984') 1-bit Atkinson video & podcast Desk Accessory: search and play any Bilibili video, open Bili 1984, pause/resume, toggle Audio-Only podcast mode, toggle 1-bit Danmaku, or stop playback.",
            "parameters": {
                "type": "object",
                "properties": {
                    "action": {
                        "type": "string",
                        "enum": ["play_search", "open_bili", "pause_resume", "toggle_audio_only", "toggle_danmaku", "stop_bili"]
                    },
                    "query": {
                        "type": "string",
                        "description": "Video topic, title, or UP name to search and play on Bilibili (Chinese or English)."
                    },
                    "audio_only": {
                        "type": "boolean",
                        "description": "Set true if the user wants to listen to the Bilibili video as an audio-only background podcast."
                    }
                },
                "required": ["action"]
            }
        }
    }
]


def emit(obj):
    data = (json.dumps(obj, ensure_ascii=False) + "\n").encode("utf-8", errors="replace")
    sys.stdout.buffer.write(data)
    sys.stdout.buffer.flush()


def load_config():
    cfg = {
        "api_key": "",
        "model": DEFAULT_MODEL,
        "voice_id": DEFAULT_VOICE,
        "api_base": API_BASE,
    }
    if os.path.exists(CFG_FILE):
        try:
            with open(CFG_FILE, "r", encoding="utf-8") as f:
                data = json.load(f)
            if isinstance(data, dict):
                cfg.update({k: v for k, v in data.items() if v})
        except Exception:
            pass
    if os.path.exists(KEY_FILE):
        try:
            with open(KEY_FILE, "r", encoding="utf-8") as f:
                k = f.read().strip()
            if k:
                cfg["api_key"] = k
        except Exception:
            pass
    env_key = os.environ.get("DEEPSEEK_API_KEY", "").strip()
    if env_key:
        cfg["api_key"] = env_key
    return cfg


def load_history():
    if not os.path.exists(HISTORY_FILE):
        return []
    try:
        with open(HISTORY_FILE, "r", encoding="utf-8") as f:
            h = json.load(f)
        if isinstance(h, list):
            return h[-MAX_HISTORY:]
    except Exception:
        pass
    return []


def save_history(hist):
    try:
        with open(HISTORY_FILE, "w", encoding="utf-8") as f:
            json.dump(hist[-MAX_HISTORY:], f, ensure_ascii=False)
    except Exception:
        pass


def to_clean_ascii(text):
    if not text:
        return ""
    repl = {
        "\u2018": "'", "\u2019": "'", "\u201c": '"', "\u201d": '"',
        "\u2013": "-", "\u2014": " - ", "\u2026": "...", "\u00b7": "-",
        "\u2022": "*", "\u00a0": " ",
    }
    for k, v in repl.items():
        text = text.replace(k, v)
    return text


def clean_for_display(text):
    if not text:
        return ""
    text = to_clean_ascii(text)
    text = re.sub(r"\*\*(.+?)\*\*", r"\1", text)
    text = re.sub(r"__(.+?)__", r"\1", text)
    text = re.sub(r"(?m)^#{1,6}\s+", "", text)
    text = re.sub(r"```[a-zA-Z0-9_-]*\n?", "", text)
    text = text.replace("```", "")
    text = re.sub(r"`([^`]+)`", r"\1", text)
    text = re.sub(r"\n{3,}", "\n\n", text)
    return text.strip()


def sanitize_mac_name(name, fallback="MacDoc", max_len=24):
    s = re.sub(r"[^A-Za-z0-9 _.-]", "", (name or "").strip())
    s = re.sub(r"\s+", "_", s).strip("._")
    if not s:
        s = fallback
    return s[:max_len]


FONT5X7 = {
    ' ': [0x00,0x00,0x00,0x00,0x00,0x00,0x00],
    '!': [0x04,0x04,0x04,0x04,0x04,0x00,0x04],
    '-': [0x00,0x00,0x00,0x1F,0x00,0x00,0x00],
    '.': [0x00,0x00,0x00,0x00,0x00,0x0C,0x0C],
    ':': [0x00,0x04,0x04,0x00,0x04,0x04,0x00],
    '/': [0x01,0x02,0x04,0x08,0x10,0x00,0x00],
    '0': [0x0E,0x11,0x13,0x15,0x19,0x11,0x0E],
    '1': [0x04,0x0C,0x04,0x04,0x04,0x04,0x0E],
    '2': [0x0E,0x11,0x01,0x02,0x04,0x08,0x1F],
    '3': [0x1F,0x02,0x04,0x02,0x01,0x11,0x0E],
    '4': [0x02,0x06,0x0A,0x12,0x1F,0x02,0x02],
    '5': [0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E],
    '6': [0x06,0x08,0x10,0x1E,0x11,0x11,0x0E],
    '7': [0x1F,0x01,0x02,0x04,0x08,0x08,0x08],
    '8': [0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E],
    '9': [0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C],
    'A': [0x0E,0x11,0x11,0x1F,0x11,0x11,0x11],
    'B': [0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E],
    'C': [0x0E,0x11,0x10,0x10,0x10,0x11,0x0E],
    'D': [0x1C,0x12,0x11,0x11,0x11,0x12,0x1C],
    'E': [0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F],
    'F': [0x1F,0x10,0x10,0x1E,0x10,0x10,0x10],
    'G': [0x0E,0x11,0x10,0x17,0x11,0x11,0x0F],
    'H': [0x11,0x11,0x11,0x1F,0x11,0x11,0x11],
    'I': [0x0E,0x04,0x04,0x04,0x04,0x04,0x0E],
    'J': [0x07,0x02,0x02,0x02,0x02,0x12,0x0C],
    'K': [0x11,0x12,0x14,0x18,0x14,0x12,0x11],
    'L': [0x10,0x10,0x10,0x10,0x10,0x10,0x1F],
    'M': [0x11,0x1B,0x15,0x15,0x11,0x11,0x11],
    'N': [0x11,0x19,0x15,0x13,0x11,0x11,0x11],
    'O': [0x0E,0x11,0x11,0x11,0x11,0x11,0x0E],
    'P': [0x1E,0x11,0x11,0x1E,0x10,0x10,0x10],
    'Q': [0x0E,0x11,0x11,0x11,0x15,0x12,0x0D],
    'R': [0x1E,0x11,0x11,0x1E,0x14,0x12,0x11],
    'S': [0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E],
    'T': [0x1F,0x04,0x04,0x04,0x04,0x04,0x04],
    'U': [0x11,0x11,0x11,0x11,0x11,0x11,0x0E],
    'V': [0x11,0x11,0x11,0x11,0x11,0x0A,0x04],
    'W': [0x11,0x11,0x11,0x15,0x15,0x1B,0x11],
    'X': [0x11,0x11,0x0A,0x04,0x0A,0x11,0x11],
    'Y': [0x11,0x11,0x0A,0x04,0x04,0x04,0x04],
    'Z': [0x1F,0x01,0x02,0x04,0x08,0x10,0x1F],
}


def packbits_row(row_bytes):
    out = bytearray()
    i = 0
    n = len(row_bytes)
    while i < n:
        run = 1
        while i + run < n and row_bytes[i + run] == row_bytes[i] and run < 128:
            run += 1
        if run >= 3:
            out.append(257 - run)
            out.append(row_bytes[i])
            i += run
        else:
            start = i
            lit = 0
            while i < n and lit < 128:
                if i + 2 < n and row_bytes[i] == row_bytes[i + 1] == row_bytes[i + 2]:
                    break
                i += 1
                lit += 1
            out.append(lit - 1)
            out.extend(row_bytes[start:start + lit])
    return bytes(out)


def render_macpaint_pntg(title, shapes, out_pntg):
    W, H = 576, 720
    stride = 72
    bits = bytearray(stride * H)

    def px(x, y, c=1):
        if 0 <= x < W and 0 <= y < H:
            idx = y * stride + (x >> 3)
            m = 0x80 >> (x & 7)
            if c:
                bits[idx] |= m
            else:
                bits[idx] &= (~m & 0xFF)

    def line(x0, y0, x1, y1, c=1):
        dx = abs(x1 - x0)
        dy = -abs(y1 - y0)
        sx = 1 if x0 < x1 else -1
        sy = 1 if y0 < y1 else -1
        err = dx + dy
        while True:
            px(x0, y0, c)
            if x0 == x1 and y0 == y1:
                break
            e2 = 2 * err
            if e2 >= dy:
                err += dy
                x0 += sx
            if e2 <= dx:
                err += dx
                y0 += sy

    def draw_text(x, y, s, scale=2, c=1):
        scale = max(1, min(6, int(scale)))
        cx = x
        for ch in (s or "").upper():
            g = FONT5X7.get(ch, FONT5X7[' '])
            for r in range(7):
                row = g[r]
                for col in range(5):
                    if row & (0x10 >> col):
                        for sy in range(scale):
                            for sx in range(scale):
                                px(cx + col * scale + sx, y + r * scale + sy, c)
            cx += 6 * scale

    for x in range(16, W - 16):
        px(x, 16, 1)
        px(x, H - 17, 1)
    for y in range(16, H - 16):
        px(16, y, 1)
        px(W - 17, y, 1)

    for sh in (shapes or [])[:200]:
        if not isinstance(sh, dict):
            continue
        op = sh.get("op", "")
        x = int(sh.get("x", 0))
        y = int(sh.get("y", 0))
        c = 1 if int(sh.get("color", 1)) != 0 else 0
        if op == "rect":
            w = int(sh.get("w", 40))
            h = int(sh.get("h", 40))
            for i in range(x, x + w):
                px(i, y, c)
                px(i, y + h - 1, c)
            for j in range(y, y + h):
                px(x, j, c)
                px(x + w - 1, j, c)
        elif op == "fill_rect":
            w = int(sh.get("w", 40))
            h = int(sh.get("h", 40))
            for j in range(max(0, y), min(H, y + h)):
                for i in range(max(0, x), min(W, x + w)):
                    px(i, j, c)
        elif op == "stipple_rect":
            w = int(sh.get("w", 40))
            h = int(sh.get("h", 40))
            for j in range(max(0, y), min(H, y + h)):
                for i in range(max(0, x), min(W, x + w)):
                    if (i ^ j) & 1:
                        px(i, j, c)
        elif op == "circle":
            r = max(1, int(sh.get("r", 20)))
            steps = max(24, int(r * 6.5))
            for k in range(steps):
                ang = (2.0 * math.pi * k) / steps
                px(int(round(x + r * math.cos(ang))), int(round(y + r * math.sin(ang))), c)
        elif op == "fill_circle":
            r = max(1, int(sh.get("r", 20)))
            r2 = r * r
            for dy in range(-r, r + 1):
                for dx in range(-r, r + 1):
                    if dx * dx + dy * dy <= r2:
                        px(x + dx, y + dy, c)
        elif op == "line":
            x2 = int(sh.get("x2", x + 40))
            y2 = int(sh.get("y2", y))
            line(x, y, x2, y2, c)
        elif op == "text":
            draw_text(x, y, str(sh.get("text", "")), int(sh.get("scale", 2)), c)

    draw_text(28, H - 36, f"MACINTOSH 1984 - {title[:24]}", scale=1, c=1)

    with open(out_pntg, "wb") as f:
        f.write(bytes(512))
        for row in range(H):
            f.write(packbits_row(bits[row * stride:(row + 1) * stride]))


def pack_hfs_floppy(vol_label, src_path, mac_name, ftype, creator, out_dsk):
    subprocess.run(["dd", "if=/dev/zero", f"of={out_dsk}", "bs=1024", "count=800"],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    subprocess.run(["hformat", "-l", vol_label[:27], out_dsk],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    subprocess.run(["hmount", out_dsk],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        subprocess.run(["hcopy", "-r", src_path, f":{mac_name}"],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        subprocess.run(["hattrib", "-t", ftype, "-c", creator, f":{mac_name}"],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    finally:
        subprocess.run(["humount"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    os.chmod(out_dsk, 0o444)


def http_json(url, api_key, payload, timeout=60):
    body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    req = urllib.request.Request(
        url,
        data=body,
        headers={
            "Authorization": f"Bearer {api_key}",
            "Content-Type": "application/json",
            "Accept": "application/json",
        },
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as e:
        detail = e.read().decode("utf-8", errors="replace")[:240]
        raise RuntimeError(f"DeepSeek HTTP {e.code}: {detail}")
    except Exception as e:
        raise RuntimeError(f"Network error: {e}")


def call_deepseek_search(query, cfg):
    url = cfg["api_base"].rstrip("/") + "/v1/tools/search"
    data = http_json(url, cfg["api_key"], {
        "query": query,
        "count": 5,
        "need_content": True,
    }, timeout=30)
    results = data.get("results") or []
    if not results:
        return "No web search results found."
    out = []
    for idx, r in enumerate(results[:5], 1):
        title = (r.get("title") or "").strip()
        site = (r.get("site_name") or "").strip()
        date = (r.get("date") or "").strip()
        snip = (r.get("content") or r.get("snippet") or "").strip()
        snip = re.sub(r"\s+", " ", snip)[:450]
        hdr = f"{idx}. {title}"
        if site or date:
            hdr += f" ({site} {date})".strip()
        out.append(f"{hdr}\n{snip}")
    return "\n\n".join(out)


def exec_tool(name, args, cfg):
    if name == "web_search":
        q = (args.get("query") or "").strip()
        if not q:
            return "Empty query."
        emit({"ev": "tool", "label": f"Web Search: {q[:64]}"})
        try:
            return call_deepseek_search(q, cfg)
        except Exception as e:
            return f"Web search failed: {e}"

    if name == "list_mac_software":
        q = (args.get("query") or "").strip().lower()
        rows = []
        if os.path.exists(INDEX_FILE):
            with open(INDEX_FILE, "r", encoding="utf-8", errors="replace") as f:
                for line in f:
                    parts = line.rstrip("\r\n").split("\t")
                    if len(parts) < 4:
                        continue
                    kind, title, loc, dno = parts[0], parts[1], parts[2], parts[3]
                    if q and q not in title.lower() and q not in loc.lower() and q not in kind.lower():
                        continue
                    rows.append(f"[{kind}] {title} ({loc}, Disk {dno})")
        photos = []
        if os.path.isdir(PHOTOS_DIR):
            for fn in sorted(os.listdir(PHOTOS_DIR), reverse=True):
                if fn.endswith(".pntg"):
                    nm = fn[:-5]
                    if not q or q in nm.lower() or "photo" in q:
                        photos.append(nm)
        emit({"ev": "tool", "label": "Scanned 5 Macintosh disks"})
        out = "Macintosh Software & Disks:\n" + ("\n".join(rows[:40]) if rows else "(no match)")
        if photos:
            out += "\nRecent Atkinson 1984 Photos:\n" + ", ".join(photos[:8])
        return out

    if name == "open_mac_disk":
        dno = max(1, min(5, int(args.get("disk_number", 1))))
        names = {1: "System/HyperCard", 2: "Write/Paint", 3: "Games", 4: "Sys6 Utilities", 5: "Classics"}
        emit({"ev": "tool", "label": f"Queued Disk {dno} ({names[dno]})"})
        emit({"ev": "mac_exec", "action": "open_disk", "arg": str(dno)})
        return f"Queued double-click on Macintosh Desktop Disk {dno} ({names[dno]}) when the window closes."

    if name == "write_mac_note":
        fname = sanitize_mac_name(args.get("filename"), "MacNote", 24)
        content = to_clean_ascii(str(args.get("content") or ""))
        tag = f"{int(time.time())}-{uuid.uuid4().hex[:4]}"
        txt_path = f"/tmp/mac-note-{tag}.txt"
        dsk_path = f"/tmp/mac-note-{tag}.dsk"
        mac_bytes = content.replace("\r\n", "\n").replace("\n", "\r").encode("mac_roman", errors="replace")
        with open(txt_path, "wb") as f:
            f.write(mac_bytes)
        try:
            pack_hfs_floppy("Agent Note", txt_path, fname, "TEXT", "MACA", dsk_path)
            emit({"ev": "tool", "label": f"Created MacWrite floppy '{fname}'"})
            emit({"ev": "mac_exec", "action": "mount_disk", "arg": dsk_path})
            return f"Created 1984 Macintosh text floppy '{fname}'. It will mount onto the Desktop when you close this window."
        except Exception as e:
            return f"Failed to pack Macintosh floppy: {e}"
        finally:
            if os.path.exists(txt_path):
                os.remove(txt_path)

    if name == "draw_macpaint_art":
        title = sanitize_mac_name(args.get("title"), "MacArt", 20)
        shapes = args.get("shapes") or []
        tag = f"{int(time.time())}-{uuid.uuid4().hex[:4]}"
        pntg_path = f"/tmp/mac-art-{tag}.pntg"
        dsk_path = f"/tmp/mac-art-{tag}.dsk"
        try:
            render_macpaint_pntg(title, shapes, pntg_path)
            pack_hfs_floppy("Agent Paint", pntg_path, title, "PNTG", "MPNT", dsk_path)
            emit({"ev": "tool", "label": f"Created MacPaint floppy '{title}'"})
            emit({"ev": "mac_exec", "action": "mount_disk", "arg": dsk_path})
            return f"Rendered 576x720 1-bit MacPaint artwork '{title}' ({len(shapes)} shapes). It will mount onto the Desktop when you close this window."
        except Exception as e:
            return f"Failed to create MacPaint floppy: {e}"
        finally:
            if os.path.exists(pntg_path):
                os.remove(pntg_path)

    if name == "mac_action":
        act = str(args.get("action") or "")
        arg = to_clean_ascii(str(args.get("arg") or ""))
        allowed = {
            "quit_app": "Queued Cmd+Q (Quit Mac app)",
            "close_window": "Queued Cmd+W (Close Mac window)",
            "save_doc": "Queued Cmd+S (Save Mac document)",
            "speed_toggle": "Queued 1x/8x Macintosh CPU toggle",
            "zoom_off": "Queued FatBits Magnifier OFF",
            "zoom_2x": "Queued FatBits Magnifier 2x",
            "zoom_3x": "Queued FatBits Magnifier 3x",
            "zoom_4x": "Queued FatBits Magnifier 4x",
            "rotate_screen": "Queued Macintosh screen rotation",
            "open_camera": "Opening Atkinson 1984 Camera",
            "take_screenshot": "Queued Macintosh screenshot",
            "mount_photo": f"Queued MacPaint photo mount ({arg or 'latest'})",
            "type_text": "Queued ASCII typing into Macintosh",
        }
        if act not in allowed:
            return "Action rejected: only inside-Macintosh actions are permitted."
        if act == "mount_photo":
            target = ""
            if os.path.isdir(PHOTOS_DIR):
                for fn in sorted(os.listdir(PHOTOS_DIR), reverse=True):
                    if fn.endswith(".pntg"):
                        if not arg or arg.lower() in fn.lower():
                            target = os.path.join(PHOTOS_DIR, fn)
                            break
            if not target:
                return "No matching Atkinson 1984 photo found."
            arg = target
        emit({"ev": "tool", "label": allowed[act]})
        emit({"ev": "mac_exec", "action": act, "arg": arg})
        return f"Done: {allowed[act]}."

    if name == "music_control":
        act = str(args.get("action") or "")
        q = str(args.get("query") or "").strip()
        if act == "play_search" and q:
            emit({"ev": "tool", "label": f"NetEase 1984: Playing '{q[:48]}'"})
            emit({"ev": "mac_exec", "action": "music_play", "arg": q})
            return f"Opening 1984 NetEase Cloud Music and playing '{q}'."
        if act == "open_player":
            emit({"ev": "tool", "label": "Opening NetEase Cloud 1984"})
            emit({"ev": "mac_exec", "action": "music_open", "arg": ""})
            return "Opening the 1984 NetEase Cloud Music Desk Accessory."
        m_map = {
            "pause_resume": ("music_toggle", "Toggled NetEase 1984 Play/Pause"),
            "next_track":   ("music_next",   "Skipped to next track"),
            "prev_track":   ("music_prev",   "Switched to previous track"),
            "stop_music":   ("music_stop",   "Stopped NetEase 1984 playback"),
        }
        if act in m_map:
            mact, lbl = m_map[act]
            emit({"ev": "tool", "label": lbl})
            emit({"ev": "mac_exec", "action": mact, "arg": ""})
            return f"Done: {lbl}."
        return "Invalid music_control action."

    if name == "bilibili_control":
        act = str(args.get("action") or "")
        q = str(args.get("query") or "").strip()
        ao = bool(args.get("audio_only", False))
        if act == "play_search" and q:
            mact = "bili_podcast" if ao else "bili_play"
            emit({"ev": "tool", "label": f"Bili 1984: Playing '{q[:46]}'"})
            emit({"ev": "mac_exec", "action": mact, "arg": q})
            return f"Opening Bili 1984 and playing '{q}' ({'Audio-Only Podcast' if ao else '1-bit 360p Video'})."
        if act == "open_bili":
            emit({"ev": "tool", "label": "Opening Bili 1984"})
            emit({"ev": "mac_exec", "action": "bili_open", "arg": ""})
            return "Opening the Bili 1984 Desk Accessory."
        b_map = {
            "pause_resume":      ("bili_pause",   "Toggled Bili 1984 Play/Pause"),
            "toggle_audio_only": ("bili_audio",   "Toggled Bili 1984 Audio-Only mode"),
            "toggle_danmaku":    ("bili_danmaku", "Toggled Bili 1984 1-bit Danmaku"),
            "stop_bili":         ("bili_stop",    "Stopped Bili 1984 playback"),
        }
        if act in b_map:
            bact, lbl = b_map[act]
            emit({"ev": "tool", "label": lbl})
            emit({"ev": "mac_exec", "action": bact, "arg": ""})
            return f"Done: {lbl}."
        return "Invalid bilibili_control action."

    return "Unknown tool."


def call_deepseek_asr(wav_path, cfg):
    api_key = cfg["api_key"]
    if not api_key:
        raise RuntimeError("Missing DeepSeek API key (/opt/mac/deepseek.key)")
    if not os.path.exists(wav_path) or os.path.getsize(wav_path) < 1000:
        raise RuntimeError("Recording too short - please speak a bit longer.")

    with open(wav_path, "rb") as f:
        audio_bytes = f.read()

    boundary = "----XO1MacASR" + uuid.uuid4().hex
    parts = [
        f"--{boundary}\r\n".encode("ascii"),
        b'Content-Disposition: form-data; name="file"; filename="speech.wav"\r\n',
        b"Content-Type: audio/wav\r\n\r\n",
        audio_bytes,
        f"\r\n--{boundary}--\r\n".encode("ascii"),
    ]
    body = b"".join(parts)
    url = cfg["api_base"].rstrip("/") + "/v1/tools/asr"
    req = urllib.request.Request(
        url,
        data=body,
        headers={
            "Authorization": f"Bearer {api_key}",
            "Content-Type": f"multipart/form-data; boundary={boundary}",
        },
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=45) as resp:
            data = json.loads(resp.read().decode("utf-8"))
        return (data.get("text") or "").strip()
    except urllib.error.HTTPError as e:
        detail = e.read().decode("utf-8", errors="replace")[:200]
        raise RuntimeError(f"ASR HTTP {e.code}: {detail}")
    except Exception as e:
        raise RuntimeError(f"ASR error: {e}")


def fix_wav_header_py(in_path, out_path):
    with open(in_path, "rb") as f:
        raw = f.read()
    if len(raw) >= 44 and raw[:4] == b"RIFF" and raw[8:12] == b"WAVE":
        pcm = raw[44:]
        _, _, _, _, _, afmt, ch, sr, br, ba, bps = struct.unpack("<4sI4s4sIHHIIHH", raw[:36])
        hdr = struct.pack("<4sI4s4sIHHIIHH4sI", b"RIFF", 36 + len(pcm), b"WAVE", b"fmt ", 16,
                          afmt, ch, sr, br, ba, bps, b"data", len(pcm))
        with open(out_path, "wb") as f:
            f.write(hdr)
            f.write(pcm)
    else:
        os.replace(in_path, out_path)


def call_deepseek_tts(text, voice_mode, cfg):
    api_key = cfg["api_key"]
    if not api_key or not text.strip():
        return None
    speak_text = clean_for_display(text)
    if len(speak_text) > 800:
        speak_text = speak_text[:800]

    # mac1984 uses DeepSeek's deep male 'tide' base voice + our C 1984 MacinTalk Keynote DSP!
    use_mac1984 = (voice_mode == "mac1984")
    ds_voice = "stella" if voice_mode == "stella" else "tide"

    url = cfg["api_base"].rstrip("/") + "/v1/tools/tts"
    payload = {
        "text": speak_text,
        "voice_id": ds_voice,
        "format": "wav",
        "filter_markdown": True,
    }
    body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    req = urllib.request.Request(
        url,
        data=body,
        headers={
            "Authorization": f"Bearer {api_key}",
            "Content-Type": "application/json",
        },
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=45) as resp:
            with open(TTS_RAW_WAV, "wb") as f:
                while True:
                    chunk = resp.read(8192)
                    if not chunk:
                        break
                    f.write(chunk)
    except urllib.error.HTTPError as e:
        detail = e.read().decode("utf-8", errors="replace")[:200]
        raise RuntimeError(f"TTS HTTP {e.code}: {detail}")
    except Exception as e:
        raise RuntimeError(f"TTS error: {e}")

    tmp_out = TTS_WAV + ".part"
    if os.path.exists(VOICE_FX_BIN):
        mode_arg = "mac1984" if use_mac1984 else "clean"
        r = subprocess.run([VOICE_FX_BIN, mode_arg, TTS_RAW_WAV, tmp_out],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if r.returncode == 0 and os.path.exists(tmp_out):
            os.replace(tmp_out, TTS_WAV)
            return TTS_WAV

    fix_wav_header_py(TTS_RAW_WAV, tmp_out)
    os.replace(tmp_out, TTS_WAV)
    return TTS_WAV


def run_chat_turn(user_text, web_on, tts_on, think_on, voice_mode, cfg, history):
    api_key = cfg["api_key"]
    if not api_key:
        emit({"ev": "error", "msg": "Missing DeepSeek API key (/opt/mac/deepseek.key)"})
        emit({"ev": "state", "state": "idle", "detail": ""})
        return history

    model = cfg.get("model") or DEFAULT_MODEL
    url = cfg["api_base"].rstrip("/") + "/chat/completions"

    # Build temporary turn messages; ONLY commit to persistent history if turn succeeds!
    turn_history = list(history) + [{"role": "user", "content": user_text}]
    if len(turn_history) > MAX_HISTORY:
        turn_history = turn_history[-MAX_HISTORY:]

    messages = [{"role": "system", "content": SYSTEM_PROMPT}] + turn_history
    tools = ([WEB_SEARCH_TOOL] if web_on else []) + list(MAC_TOOLS)

    web_used = False
    final_text = ""

    for _step in range(5):
        emit({
            "ev": "state",
            "state": "searching" if web_on else "thinking",
            "detail": "Macintosh is thinking (Web enabled)..." if web_on else "Macintosh is thinking..."
        })
        payload = {
            "model": model,
            "messages": messages,
            "tools": tools,
            "stream": False,
        }
        if model == "deepseek-flash":
            payload["thinking"] = {"type": "enabled" if think_on else "disabled"}

        try:
            resp = http_json(url, api_key, payload, timeout=90)
        except Exception as e:
            emit({"ev": "error", "msg": str(e)})
            emit({"ev": "state", "state": "idle", "detail": ""})
            return history

        choices = resp.get("choices") or []
        if not choices:
            emit({"ev": "error", "msg": "DeepSeek returned an empty response."})
            emit({"ev": "state", "state": "idle", "detail": ""})
            return history

        msg = choices[0].get("message") or {}
        tool_calls = msg.get("tool_calls") or []
        if tool_calls:
            assistant_msg = {
                "role": "assistant",
                "content": msg.get("content") or "",
                "tool_calls": tool_calls,
            }
            if msg.get("reasoning_content"):
                assistant_msg["reasoning_content"] = msg["reasoning_content"]
            messages.append(assistant_msg)

            for tc in tool_calls:
                fn = tc.get("function") or {}
                tname = fn.get("name") or ""
                try:
                    targs = json.loads(fn.get("arguments") or "{}")
                except Exception:
                    targs = {}
                if tname == "web_search":
                    web_used = True
                    emit({"ev": "state", "state": "searching", "detail": "Searching the web via DeepSeek..."})
                else:
                    emit({"ev": "state", "state": "tool", "detail": f"Running Macintosh tool: {tname}..."})
                result = exec_tool(tname, targs, cfg)
                messages.append({
                    "role": "tool",
                    "tool_call_id": tc.get("id") or "call_0",
                    "content": result,
                })
            continue

        final_text = clean_for_display(msg.get("content") or "")
        break

    if not final_text:
        final_text = "Done."

    turn_history.append({"role": "assistant", "content": final_text})
    save_history(turn_history)
    emit({"ev": "reply", "text": final_text, "web_used": web_used})

    if tts_on and final_text:
        det = "Synthesizing 1984 Macintosh voice..." if voice_mode == "mac1984" else "Synthesizing DeepSeek TTS..."
        emit({"ev": "state", "state": "tts", "detail": det})
        try:
            wav = call_deepseek_tts(final_text, voice_mode, cfg)
            if wav:
                emit({"ev": "tts_wav", "path": wav})
        except Exception as e:
            emit({"ev": "error", "msg": str(e)})

    emit({"ev": "state", "state": "idle", "detail": ""})
    return turn_history


def main():
    cfg = load_config()
    history = load_history()
    emit({"ev": "ready", "has_key": bool(cfg["api_key"]), "model": cfg["model"]})

    for raw in sys.stdin:
        raw = raw.strip()
        if not raw:
            continue
        try:
            req = json.loads(raw)
        except Exception:
            continue
        cmd = req.get("cmd")
        cfg = load_config()

        if cmd == "quit":
            break
        elif cmd == "status":
            emit({"ev": "ready", "has_key": bool(cfg["api_key"]), "model": cfg["model"]})
        elif cmd == "clear":
            history = []
            save_history(history)
            emit({"ev": "state", "state": "idle", "detail": "Conversation cleared."})
        elif cmd == "chat":
            txt = (req.get("text") or "").strip()
            if txt:
                history = run_chat_turn(
                    txt,
                    bool(req.get("web", True)),
                    bool(req.get("tts", True)),
                    bool(req.get("think", False)),
                    req.get("voice") or cfg["voice_id"],
                    cfg,
                    history,
                )
        elif cmd == "asr":
            wav = req.get("wav") or ""
            emit({"ev": "state", "state": "asr", "detail": "Transcribing speech via DeepSeek ASR..."})
            try:
                transcript = call_deepseek_asr(wav, cfg)
            except Exception as e:
                emit({"ev": "error", "msg": str(e)})
                emit({"ev": "state", "state": "idle", "detail": ""})
                continue
            if not transcript:
                emit({"ev": "error", "msg": "Could not hear any speech. Please try again."})
                emit({"ev": "state", "state": "idle", "detail": ""})
                continue
            emit({"ev": "asr_text", "text": transcript})
            history = run_chat_turn(
                transcript,
                bool(req.get("web", True)),
                bool(req.get("tts", True)),
                bool(req.get("think", False)),
                req.get("voice") or cfg["voice_id"],
                cfg,
                history,
            )
        elif cmd == "tts":
            txt = (req.get("text") or "").strip()
            if txt:
                emit({"ev": "state", "state": "tts", "detail": "Synthesizing voice..."})
                try:
                    wav = call_deepseek_tts(txt, req.get("voice") or cfg["voice_id"], cfg)
                    if wav:
                        emit({"ev": "tts_wav", "path": wav})
                except Exception as e:
                    emit({"ev": "error", "msg": str(e)})
                emit({"ev": "state", "state": "idle", "detail": ""})


if __name__ == "__main__":
    main()
