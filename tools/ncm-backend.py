#!/usr/bin/env python3
"""
ncm-backend.py - 1984 Macintosh NetEase Cloud Music Backend for OLPC XO-1

Features:
  - Pure Python NetEase EAPI (AES-128-ECB + MD5) - zero Node.js required
  - 1-bit QR Code Login (saves cookies locally to /opt/mac/ncm.cookie chmod 600)
  - Guest mode out of the box (Search, Hot/Soaring/New/Classics charts, LRC lyrics)
  - Logged-in mode (Daily Recommended Songs, Liked Songs, VIP tracks)
  - Bill Atkinson 1984 1-bit error-diffusion dithered 160x160 album covers
  - Background playback via mpg123 -R with real-time progress, synced LRC lyrics,
    and automatic next-track advance even when the UI window is closed.
"""

import hashlib
import json
import os
import random
import re
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

EAPI_KEY = b"e82ckenh8dichen8"

# --- Zero-dependency Pure-Python AES-128-ECB (100% Geode LX safe, zero SSE2!) ---
_SBOX = (
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
)
_RCON = (0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36)

def _xtime(a):
    return (((a << 1) ^ 0x1b) & 0xff) if (a & 0x80) else (a << 1)

def _aes_expand_key(key):
    w = [list(key[i:i+4]) for i in range(0, 16, 4)]
    for i in range(4, 44):
        t = list(w[i - 1])
        if i % 4 == 0:
            t = [_SBOX[t[1]] ^ _RCON[i // 4 - 1], _SBOX[t[2]], _SBOX[t[3]], _SBOX[t[0]]]
        w.append([w[i - 4][j] ^ t[j] for j in range(4)])
    return [sum(w[r*4:(r+1)*4], []) for r in range(11)]

_EAPI_RK = _aes_expand_key(EAPI_KEY)

def _aes128_ecb_encrypt(raw):
    out = bytearray()
    rk = _EAPI_RK
    sb = _SBOX
    for off in range(0, len(raw), 16):
        s = [raw[off + i] ^ rk[0][i] for i in range(16)]
        for r in range(1, 11):
            s = [sb[b] for b in s]
            s = [s[0],s[5],s[10],s[15], s[4],s[9],s[14],s[3], s[8],s[13],s[2],s[7], s[12],s[1],s[6],s[11]]
            if r < 10:
                for c in range(0, 16, 4):
                    a0, a1, a2, a3 = s[c], s[c+1], s[c+2], s[c+3]
                    t = a0 ^ a1 ^ a2 ^ a3
                    s[c]   = a0 ^ t ^ _xtime(a0 ^ a1)
                    s[c+1] = a1 ^ t ^ _xtime(a1 ^ a2)
                    s[c+2] = a2 ^ t ^ _xtime(a2 ^ a3)
                    s[c+3] = a3 ^ t ^ _xtime(a3 ^ a0)
            kr = rk[r]
            s = [s[i] ^ kr[i] for i in range(16)]
        out.extend(s)
    return bytes(out)
COOKIE_FILE = "/opt/mac/ncm.cookie"
COVER_1BIT = "/tmp/ncm-cover.1bit"
TRACK_MP3 = "/tmp/ncm-cur.mp3"

UA = "Mozilla/5.0 (Linux; Android 11; Pixel 5) AppleWebKit/537.36 NeteaseMusic/8.7.0"

CHARTS = {
    "hot":     ("3778678",  "NetEase Hot Chart"),
    "soar":    ("19723756", "Soaring Chart"),
    "new":     ("3779629",  "New Songs Chart"),
    "classic": ("2884035",  "Original / Classics"),
}

emit_lock = threading.Lock()


def emit(obj):
    with emit_lock:
        sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
        sys.stdout.flush()


# --- Cookie Persistence (strictly local 0600) ---
cookies = {"os": "pc", "appver": "2.9.7", "channel": "netease"}


def load_cookies():
    if os.path.exists(COOKIE_FILE):
        try:
            with open(COOKIE_FILE, "r", encoding="utf-8") as f:
                data = json.load(f)
            if isinstance(data, dict):
                cookies.update(data)
        except Exception:
            pass


def save_cookies():
    try:
        fd = os.open(COOKIE_FILE, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            json.dump(cookies, f, ensure_ascii=False)
        os.chmod(COOKIE_FILE, 0o600)
    except Exception:
        pass


def clear_cookies():
    cookies.clear()
    cookies.update({"os": "pc", "appver": "2.9.7", "channel": "netease"})
    if os.path.exists(COOKIE_FILE):
        try:
            os.remove(COOKIE_FILE)
        except Exception:
            pass


def cookie_header():
    return "; ".join(f"{k}={v}" for k, v in cookies.items() if v)


# --- NetEase EAPI Crypto ---
def eapi_encrypt(path, obj):
    text = json.dumps(obj, separators=(",", ":"), ensure_ascii=False)
    msg = f"nobody{path}use{text}md5forencrypt"
    dig = hashlib.md5(msg.encode("utf-8")).hexdigest()
    raw = f"{path}-36cd479b6b5-{text}-36cd479b6b5-{dig}".encode("utf-8")
    pad = 16 - (len(raw) % 16)
    raw += bytes([pad] * pad)
    return _aes128_ecb_encrypt(raw).hex().upper()


def eapi_post(path, payload, capture_cookies=False, timeout=12):
    p = dict(payload)
    p.setdefault("header", json.dumps({
        "os": "pc",
        "appver": "2.9.7",
        "__csrf": cookies.get("__csrf", ""),
    }, separators=(",", ":")))
    url = "https://music.163.com" + path.replace("/api/", "/eapi/", 1)
    data = urllib.parse.urlencode({"params": eapi_encrypt(path, p)}).encode("ascii")
    req = urllib.request.Request(url, data=data, headers={
        "User-Agent": UA,
        "Referer": "https://music.163.com/",
        "Cookie": cookie_header(),
        "Content-Type": "application/x-www-form-urlencoded",
    })
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        if capture_cookies:
            sc_list = resp.headers.get_all("Set-Cookie") or []
            changed = False
            for sc in sc_list:
                pair = sc.split(";", 1)[0].strip()
                if "=" in pair:
                    k, v = pair.split("=", 1)
                    if k.strip() and v.strip():
                        cookies[k.strip()] = v.strip()
                        changed = True
            if changed:
                save_cookies()
        return json.loads(resp.read().decode("utf-8", "replace"))


def api_get(url, timeout=10):
    req = urllib.request.Request(url, headers={
        "User-Agent": UA,
        "Referer": "https://music.163.com/",
        "Cookie": cookie_header(),
    })
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8", "replace"))


# --- Bill Atkinson 1984 1-bit Error Diffusion Dithering (160x160) ---
def make_atkinson_cover(pic_url):
    if not pic_url:
        return None
    sep = "&" if "?" in pic_url else "?"
    url = f"{pic_url}{sep}param=160y160"
    try:
        req = urllib.request.Request(url, headers={"User-Agent": UA})
        with urllib.request.urlopen(req, timeout=8) as r:
            raw = r.read()
        from io import BytesIO
        from PIL import Image
        im = Image.open(BytesIO(raw)).convert("L").resize((160, 160), Image.BILINEAR)
        px = list(im.getdata())
        W, H = 160, 160
        # Slight S-curve contrast boost for crisp 1984 1-bit vinyl art
        buf = [max(0.0, min(255.0, (v - 128.0) * 1.18 + 128.0)) for v in px]
        bits = bytearray((W // 8) * H)
        for y in range(H):
            row_off = y * W
            bit_row = y * (W // 8)
            for x in range(W):
                old = buf[row_off + x]
                new = 255.0 if old >= 128.0 else 0.0
                if new == 0.0:
                    bits[bit_row + (x >> 3)] |= (0x80 >> (x & 7))
                err = (old - new) * 0.125
                if x + 1 < W:
                    buf[row_off + x + 1] += err
                if x + 2 < W:
                    buf[row_off + x + 2] += err
                if y + 1 < H:
                    nr = row_off + W
                    if x > 0:
                        buf[nr + x - 1] += err
                    buf[nr + x] += err
                    if x + 1 < W:
                        buf[nr + x + 1] += err
                if y + 2 < H:
                    buf[row_off + 2 * W + x] += err
        tmp = COVER_1BIT + ".part"
        with open(tmp, "wb") as f:
            f.write(bits)
        os.replace(tmp, COVER_1BIT)
        return COVER_1BIT
    except Exception:
        return None


# --- LRC Lyrics Parser ---
def parse_lrc(lrc_text):
    lines = []
    if not lrc_text:
        return lines
    pat = re.compile(r"\[(\d+):(\d+(?:\.\d+)?)\]")
    for raw in lrc_text.splitlines():
        matches = pat.findall(raw)
        txt = pat.sub("", raw).strip()
        if not matches or not txt:
            continue
        for mm, ss in matches:
            t = int(mm) * 60.0 + float(ss)
            lines.append((t, txt))
    lines.sort(key=lambda x: x[0])
    return lines


def format_track(s):
    ar_list = s.get("ar") or s.get("artists") or []
    artist = " / ".join(a.get("name", "") for a in ar_list if a.get("name")) or "Unknown"
    al = s.get("al") or s.get("album") or {}
    pic = al.get("picUrl") or ""
    dur_ms = s.get("dt") or s.get("duration") or 0
    fee = int(s.get("fee") or 0)
    return {
        "id": int(s.get("id") or 0),
        "name": (s.get("name") or "Untitled").strip(),
        "artist": artist.strip(),
        "album": (al.get("name") or "").strip(),
        "pic": pic,
        "dur": int(dur_ms // 1000),
        "vip": (fee == 1),
    }


# --- Main Player Controller ---
class NCMController:
    def __init__(self):
        self.user_name = ""
        self.user_id = 0
        self.liked_playlist_id = ""
        self.tracks = []
        self.cur_idx = -1
        self.cur_track = None
        self.lyrics = []  # [(sec, text), ...]
        self.playing = False
        self.paused = False
        self.play_mode = 0  # 0=Seq, 1=Shuffle, 2=Repeat-1
        self.cur_sec = 0.0
        self.dur_sec = 0.0
        self.last_lrc_idx = -1
        self.last_prog_emit = 0.0

        self.mpg_proc = None
        self.mpg_lock = threading.Lock()
        self.play_gen = 0
        self.user_stopped = False

        self.qr_active = False
        self.qr_gen = 0

    def ensure_mpg(self):
        with self.mpg_lock:
            if self.mpg_proc and self.mpg_proc.poll() is None:
                return self.mpg_proc
            self.mpg_proc = subprocess.Popen(
                ["mpg123", "-R", "--utf8"],
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                text=True,
                bufsize=1,
            )
            t = threading.Thread(target=self._mpg_reader, args=(self.mpg_proc,), daemon=True)
            t.start()
            return self.mpg_proc

    def mpg_cmd(self, cmd):
        proc = self.ensure_mpg()
        with self.mpg_lock:
            if proc and proc.poll() is None and proc.stdin:
                try:
                    proc.stdin.write(cmd + "\n")
                    proc.stdin.flush()
                except Exception:
                    pass

    def _mpg_reader(self, proc):
        try:
            for line in proc.stdout:
                line = line.strip()
                if not line:
                    continue
                if line.startswith("@F "):
                    parts = line.split()
                    if len(parts) >= 5:
                        try:
                            cur = float(parts[3])
                            left = float(parts[4])
                        except ValueError:
                            continue
                        self.cur_sec = cur
                        self.dur_sec = max(self.dur_sec, cur + left)
                        now = time.monotonic()
                        lidx = self._find_lrc_idx(cur)
                        if now - self.last_prog_emit >= 0.45 or lidx != self.last_lrc_idx:
                            self.last_prog_emit = now
                            self.last_lrc_idx = lidx
                            cur_l = self.lyrics[lidx][1] if 0 <= lidx < len(self.lyrics) else ""
                            nxt_l = self.lyrics[lidx + 1][1] if 0 <= lidx + 1 < len(self.lyrics) else ""
                            emit({
                                "ev": "prog",
                                "cur": int(cur),
                                "dur": int(self.dur_sec),
                                "playing": self.playing,
                                "paused": self.paused,
                                "lidx": lidx,
                                "lrc": cur_l,
                                "lrc_next": nxt_l,
                            })
                elif line.startswith("@P "):
                    st = line.split()[1] if len(line.split()) > 1 else ""
                    if st == "0":
                        # Track ended naturally -> auto-advance in background!
                        if self.playing and not self.user_stopped:
                            self.playing = False
                            self.paused = False
                            threading.Thread(target=self._auto_next, daemon=True).start()
                    elif st == "1":
                        self.paused = True
                        emit({"ev": "state", "playing": True, "paused": True, "status": "Paused"})
                    elif st == "2":
                        self.playing = True
                        self.paused = False
                        emit({"ev": "state", "playing": True, "paused": False, "status": "Playing"})
        except Exception:
            pass

    def _find_lrc_idx(self, sec):
        if not self.lyrics:
            return -1
        idx = -1
        for i, (t, _txt) in enumerate(self.lyrics):
            if t <= sec + 0.25:
                idx = i
            else:
                break
        return idx

    def _auto_next(self):
        time.sleep(0.25)
        if not self.tracks:
            return
        if self.play_mode == 2 and 0 <= self.cur_idx < len(self.tracks):
            self.play_index(self.cur_idx)
        elif self.play_mode == 1 and len(self.tracks) > 1:
            choices = [i for i in range(len(self.tracks)) if i != self.cur_idx]
            self.play_index(random.choice(choices))
        else:
            nxt = (self.cur_idx + 1) % len(self.tracks)
            self.play_index(nxt)

    def check_account(self):
        if not cookies.get("MUSIC_U"):
            self.user_name = ""
            self.user_id = 0
            self.liked_playlist_id = ""
            return
        try:
            res = eapi_post("/api/nuser/account/get", {})
            prof = res.get("profile") or {}
            if prof.get("userId"):
                self.user_id = int(prof["userId"])
                self.user_name = (prof.get("nickname") or "NetEase User").strip()
                pl = eapi_post("/api/user/playlist", {"uid": self.user_id, "limit": 10, "offset": 0})
                pls = pl.get("playlist") or []
                if pls:
                    self.liked_playlist_id = str(pls[0].get("id") or "")
            else:
                self.user_name = ""
                self.user_id = 0
        except Exception:
            pass

    def emit_tracks(self, title, tracks):
        self.tracks = tracks
        emit({
            "ev": "tracks",
            "title": title,
            "count": len(tracks),
            "items": [
                {
                    "id": t["id"],
                    "name": t["name"],
                    "artist": t["artist"],
                    "dur": t["dur"],
                    "vip": t["vip"],
                }
                for t in tracks[:40]
            ],
        })

    def load_tab(self, tab):
        emit({"ev": "status", "msg": f"Loading {tab}..."})
        try:
            if tab == "daily" and self.user_id:
                res = eapi_post("/api/v3/discovery/recommend/songs", {})
                songs = ((res.get("data") or {}).get("dailySongs")) or []
                tracks = [format_track(s) for s in songs[:30]]
                if tracks:
                    self.emit_tracks("Daily Recommended", tracks)
                    return
            if tab == "liked" and self.liked_playlist_id:
                res = eapi_post("/api/v6/playlist/detail", {"id": self.liked_playlist_id, "n": 35, "s": 0})
                songs = ((res.get("playlist") or {}).get("tracks")) or []
                tracks = [format_track(s) for s in songs[:35]]
                if tracks:
                    self.emit_tracks(f"{self.user_name}'s Liked", tracks)
                    return
            chart_key = tab if tab in CHARTS else ("classic" if tab == "liked" else "hot")
            pid, label = CHARTS[chart_key]
            res = eapi_post("/api/v6/playlist/detail", {"id": pid, "n": 35, "s": 0})
            songs = ((res.get("playlist") or {}).get("tracks")) or []
            tracks = [format_track(s) for s in songs[:35]]
            self.emit_tracks(label, tracks)
        except Exception as e:
            emit({"ev": "error", "msg": f"Load failed: {e}"})

    def search_songs(self, q, auto_play=False):
        q = (q or "").strip()
        if not q:
            return
        emit({"ev": "status", "msg": f"Searching: {q}..."})
        tracks = []
        try:
            res = eapi_post("/api/cloudsearch/pc", {"s": q, "type": 1, "limit": 25, "offset": 0})
            songs = ((res.get("result") or {}).get("songs")) or []
            tracks = [format_track(s) for s in songs]
        except Exception:
            pass
        if not tracks:
            try:
                url = "https://music.163.com/api/search/get/web?s=" + urllib.parse.quote(q) + "&type=1&limit=25"
                res = api_get(url)
                songs = ((res.get("result") or {}).get("songs")) or []
                tracks = [format_track(s) for s in songs]
            except Exception as e:
                emit({"ev": "error", "msg": f"Search failed: {e}"})
                return
        self.emit_tracks(f"Search: {q}", tracks)
        if auto_play and tracks:
            # Prefer a free track if not signed in, else #1
            pick = 0
            if not self.user_id:
                for i, t in enumerate(tracks[:5]):
                    if not t["vip"]:
                        pick = i
                        break
            self.play_index(pick)

    def fetch_track_url(self, song_id):
        try:
            res = eapi_post("/api/song/enhance/player/url/v1", {
                "ids": [song_id],
                "level": "standard",
                "encodeType": "mp3",
            })
            data = res.get("data") or []
            if data and data[0].get("url"):
                return data[0]["url"], bool(data[0].get("freeTrialInfo"))
        except Exception:
            pass
        # Public outer MP3 fallback for non-VIP tracks
        outer = f"https://music.163.com/song/media/outer/url?id={song_id}.mp3"
        try:
            req = urllib.request.Request(outer, headers={"User-Agent": UA}, method="HEAD")
            with urllib.request.urlopen(req, timeout=8) as r:
                ct = (r.headers.get("Content-Type") or "").lower()
                if "audio" in ct or "octet-stream" in ct:
                    return r.geturl(), False
        except Exception:
            pass
        return "", False

    def play_index(self, idx):
        if not self.tracks or idx < 0 or idx >= len(self.tracks):
            return
        self.play_gen += 1
        gen = self.play_gen
        track = self.tracks[idx]
        self.cur_idx = idx
        self.cur_track = track
        self.lyrics = []
        self.last_lrc_idx = -1
        self.cur_sec = 0.0
        self.dur_sec = float(track.get("dur") or 0)
        self.user_stopped = False

        emit({
            "ev": "now",
            "idx": idx,
            "id": track["id"],
            "name": track["name"],
            "artist": track["artist"],
            "album": track["album"],
            "dur": track["dur"],
            "vip": track["vip"],
            "status": f"Loading {track['name']}...",
        })

        threading.Thread(target=self._play_worker, args=(gen, track), daemon=True).start()

    def _play_worker(self, gen, track):
        sid = track["id"]
        # 1. Fetch lyrics + cover in parallel threads
        def do_lrc():
            try:
                res = api_get(f"https://music.163.com/api/song/lyric?id={sid}&lv=1")
                lrc_txt = ((res.get("lrc") or {}).get("lyric")) or ""
                parsed = parse_lrc(lrc_txt)
                if gen == self.play_gen:
                    self.lyrics = parsed
                    emit({
                        "ev": "lyrics",
                        "lines": [txt for (_t, txt) in parsed[:120]],
                    })
            except Exception:
                pass

        def do_cover():
            pic = track.get("pic") or ""
            if not pic:
                try:
                    d = eapi_post("/api/v3/song/detail", {"c": json.dumps([{"id": sid}])})
                    ss = d.get("songs") or []
                    if ss:
                        pic = ((ss[0].get("al") or {}).get("picUrl")) or ""
                except Exception:
                    pass
            p = make_atkinson_cover(pic)
            if p and gen == self.play_gen:
                emit({"ev": "cover", "path": p})

        threading.Thread(target=do_lrc, daemon=True).start()
        threading.Thread(target=do_cover, daemon=True).start()

        # 2. Fetch audio URL
        url, is_trial = self.fetch_track_url(sid)
        if gen != self.play_gen:
            return
        if not url:
            emit({"ev": "error", "msg": "VIP / copyright restricted. Scan QR to login!"})
            return

        # 3. Stream directly via mpg123 -R (starts playback in <1s without waiting for full download!)
        self.playing = True
        self.paused = False
        self.user_stopped = False
        self.mpg_cmd(f"LOAD {url}")
        st_txt = "Playing (30s VIP preview - scan QR)" if is_trial else "Playing"
        emit({"ev": "state", "playing": True, "paused": False, "status": st_txt})

    def toggle_pause(self):
        if self.playing:
            self.mpg_cmd("PAUSE")
        elif self.tracks:
            self.play_index(self.cur_idx if self.cur_idx >= 0 else 0)

    def stop_play(self):
        self.play_gen += 1
        self.user_stopped = True
        self.playing = False
        self.paused = False
        self.mpg_cmd("STOP")
        emit({"ev": "state", "playing": False, "paused": False, "status": "Stopped"})

    def next_track(self):
        if not self.tracks:
            return
        if self.play_mode == 1 and len(self.tracks) > 1:
            choices = [i for i in range(len(self.tracks)) if i != self.cur_idx]
            self.play_index(random.choice(choices))
        else:
            self.play_index((self.cur_idx + 1) % len(self.tracks))

    def prev_track(self):
        if not self.tracks:
            return
        self.play_index((self.cur_idx - 1) % len(self.tracks))

    def cycle_mode(self):
        self.play_mode = (self.play_mode + 1) % 3
        emit({"ev": "mode", "mode": self.play_mode})

    # --- QR Code Login ---
    def qr_start(self):
        self.qr_gen += 1
        gen = self.qr_gen
        self.qr_active = True
        threading.Thread(target=self._qr_worker, args=(gen,), daemon=True).start()

    def qr_cancel(self):
        self.qr_active = False
        self.qr_gen += 1

    def _qr_worker(self, gen):
        try:
            res = eapi_post("/api/login/qrcode/unikey", {"type": 1})
            unikey = res.get("unikey") or ""
            if not unikey:
                emit({"ev": "qr_err", "msg": "Failed to get QR unikey"})
                return
            login_url = f"https://music.163.com/login?codekey={unikey}"
            import qrcode
            qr = qrcode.QRCode(border=1, box_size=1, error_correction=qrcode.constants.ERROR_CORRECT_L)
            qr.add_data(login_url)
            qr.make(fit=True)
            mat = qr.get_matrix()
            sz = len(mat)
            bits = "".join("1" if cell else "0" for row in mat for cell in row)
            if gen != self.qr_gen:
                return
            emit({"ev": "qr", "size": sz, "bits": bits, "status": "Scan with NetEase Cloud Music App"})

            for _ in range(90):
                time.sleep(2.0)
                if gen != self.qr_gen or not self.qr_active:
                    return
                chk = eapi_post("/api/login/qrcode/client/login", {"key": unikey, "type": 1}, capture_cookies=True)
                code = int(chk.get("code") or 0)
                if code == 801:
                    continue
                elif code == 802:
                    nick = (chk.get("nickname") or "").strip()
                    msg = f"Scanned ({nick}) - tap Confirm on phone" if nick else "Scanned! Tap Confirm on phone"
                    emit({"ev": "qr_status", "status": msg})
                elif code == 803:
                    self.qr_active = False
                    self.check_account()
                    emit({"ev": "qr_done", "user": self.user_name or "NetEase User"})
                    self.load_tab("daily")
                    return
                elif code == 800:
                    emit({"ev": "qr_err", "msg": "QR expired. Click Refresh."})
                    self.qr_active = False
                    return
        except Exception as e:
            if gen == self.qr_gen:
                emit({"ev": "qr_err", "msg": f"QR error: {e}"})

    def shutdown(self):
        self.qr_cancel()
        self.user_stopped = True
        with self.mpg_lock:
            if self.mpg_proc and self.mpg_proc.poll() is None:
                try:
                    self.mpg_proc.terminate()
                except Exception:
                    pass


def main():
    load_cookies()
    ctl = NCMController()
    ctl.check_account()
    emit({"ev": "ready", "user": ctl.user_name, "logged_in": bool(ctl.user_id)})
    threading.Thread(target=ctl.load_tab, args=("daily" if ctl.user_id else "hot",), daemon=True).start()

    for raw in sys.stdin:
        raw = raw.strip()
        if not raw:
            continue
        try:
            req = json.loads(raw)
        except Exception:
            continue
        cmd = req.get("cmd")
        if cmd == "quit":
            ctl.shutdown()
            break
        elif cmd == "search":
            threading.Thread(target=ctl.search_songs, args=(req.get("q", ""), False), daemon=True).start()
        elif cmd == "play_search":
            threading.Thread(target=ctl.search_songs, args=(req.get("q", ""), True), daemon=True).start()
        elif cmd == "tab":
            threading.Thread(target=ctl.load_tab, args=(req.get("tab", "hot"),), daemon=True).start()
        elif cmd == "play_idx":
            ctl.play_index(int(req.get("idx", 0)))
        elif cmd == "toggle":
            ctl.toggle_pause()
        elif cmd == "stop":
            ctl.stop_play()
        elif cmd == "next":
            ctl.next_track()
        elif cmd == "prev":
            ctl.prev_track()
        elif cmd == "mode":
            ctl.cycle_mode()
        elif cmd == "qr_start":
            ctl.qr_start()
        elif cmd == "qr_cancel":
            ctl.qr_cancel()
        elif cmd == "logout":
            clear_cookies()
            ctl.user_name = ""
            ctl.user_id = 0
            ctl.liked_playlist_id = ""
            emit({"ev": "ready", "user": "", "logged_in": False})
            threading.Thread(target=ctl.load_tab, args=("hot",), daemon=True).start()


if __name__ == "__main__":
    main()
