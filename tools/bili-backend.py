#!/usr/bin/env python3
"""
bili-backend.py - 1984 Macintosh Bilibili ("Bili 1984") Backend for OLPC XO-1

Features:
  - Pure Python stdlib + lazy PIL/qrcode (zero SSE2 / zero Node.js)
  - Bilibili WBI signing for Search API
  - 1-bit QR Code Login (saves cookies locally to /opt/mac/bili.cookie chmod 600)
  - Guest & Signed-in feeds: Popular, Ranking, Tech/History, Search
  - Deflate-compressed Danmaku (弹幕) XML parser
  - Bill Atkinson 1-bit 480x270 thumbnail renderer (for Audio-Only & cover preview)
  - Supervises /opt/mac/bili-player (1-bit Atkinson H.264 + smooth ALSA audio)
"""

import hashlib
import json
import os
import re
import ssl
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import xml.etree.ElementTree as ET
import zlib

SSL_CTX = ssl.create_default_context()

COOKIE_FILE = "/opt/mac/bili.cookie"
PLAYER_BIN = "/opt/mac/bili-player"
COVER_1BIT = "/tmp/bili-cover.1bit"
THUMB_DIR = "/dev/shm"

UA = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/122.0.0.0 Safari/537.36"

MIXIN_KEY_ENC_TAB = [
    46, 47, 18, 2, 53, 8, 23, 32, 15, 50, 10, 31, 58, 3, 45, 35,
    27, 43, 5, 49, 33, 9, 42, 19, 29, 28, 14, 39, 12, 38, 41, 13,
    37, 48, 7, 16, 24, 55, 40, 61, 26, 17, 0, 1, 60, 51, 30, 4,
    22, 25, 54, 21, 56, 59, 6, 63, 57, 62, 11, 36, 20, 34, 44, 52,
]

emit_lock = threading.Lock()


def emit(obj):
    with emit_lock:
        sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
        sys.stdout.flush()


cookies = {}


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
    if os.path.exists(COOKIE_FILE):
        try:
            os.remove(COOKIE_FILE)
        except Exception:
            pass


def cookie_header():
    return "; ".join(f"{k}={v}" for k, v in cookies.items() if v)


def http_get_json(url, capture_cookies=False, timeout=12):
    hdrs = {
        "User-Agent": UA,
        "Referer": "https://www.bilibili.com/",
    }
    ck = cookie_header()
    if ck:
        hdrs["Cookie"] = ck
    req = urllib.request.Request(url, headers=hdrs)
    with urllib.request.urlopen(req, timeout=timeout, context=SSL_CTX) as resp:
        if capture_cookies:
            changed = False
            for sc in (resp.headers.get_all("Set-Cookie") or []):
                pair = sc.split(";", 1)[0].strip()
                if "=" in pair:
                    k, v = pair.split("=", 1)
                    if k.strip() and v.strip():
                        cookies[k.strip()] = v.strip()
                        changed = True
            if changed:
                save_cookies()
        return json.loads(resp.read().decode("utf-8", "replace"))


def ensure_buvid3():
    if cookies.get("buvid3") and cookies.get("b_nut"):
        return
    try:
        req = urllib.request.Request("https://www.bilibili.com/", headers={"User-Agent": UA}, method="HEAD")
        with urllib.request.urlopen(req, timeout=6, context=SSL_CTX) as r:
            for sc in (r.headers.get_all("Set-Cookie") or []):
                pair = sc.split(";", 1)[0].strip()
                if "=" in pair:
                    k, v = pair.split("=", 1)
                    if k.strip() and v.strip():
                        cookies[k.strip()] = v.strip()
    except Exception:
        pass
    if not cookies.get("buvid3"):
        try:
            r = http_get_json("https://api.bilibili.com/x/frontend/finger/spi", timeout=6)
            b3 = ((r.get("data") or {}).get("b_3")) or ""
            if b3:
                cookies["buvid3"] = b3
        except Exception:
            pass


def strip_html(s):
    s = re.sub(r"<[^>]+>", "", s or "")
    s = s.replace("&amp;", "&").replace("&lt;", "<").replace("&gt;", ">").replace("&quot;", '"')
    return s.strip()


def parse_dur_str(d):
    if isinstance(d, (int, float)):
        return int(d)
    parts = str(d or "0").split(":")
    try:
        if len(parts) == 2:
            return int(parts[0]) * 60 + int(parts[1])
        if len(parts) == 3:
            return int(parts[0]) * 3600 + int(parts[1]) * 60 + int(parts[2])
        return int(float(d))
    except Exception:
        return 0


_CONTRAST_LUT = [max(0, min(255, int((i - 128) * 1.18 + 128))) for i in range(256)]


def dither_url_to_1bit(pic_url, W, H, out_path):
    if not pic_url:
        return None
    if pic_url.startswith("//"):
        pic_url = "https:" + pic_url
    url = f"{pic_url}@{W}w_{H}h_1c.jpg" if "@" not in pic_url else pic_url
    try:
        from io import BytesIO
        from PIL import Image
        req = urllib.request.Request(url, headers={"User-Agent": UA, "Referer": "https://www.bilibili.com/"})
        with urllib.request.urlopen(req, timeout=8, context=SSL_CTX) as r:
            raw = r.read()
        im = Image.open(BytesIO(raw)).convert("L").resize((W, H), Image.BILINEAR)
        im = im.point(_CONTRAST_LUT).convert("1")
        # PIL mode "1": MSB-first, 1=white, 0=black. Invert so 1=black, 0=white for xo1_bili.c
        bits = bytes(b ^ 0xFF for b in im.tobytes())
        tmp = out_path + ".part"
        with open(tmp, "wb") as f:
            f.write(bits)
        os.replace(tmp, out_path)
        return out_path
    except Exception:
        return None


def make_atkinson_cover_400(pic_url):
    return dither_url_to_1bit(pic_url, 400, 225, COVER_1BIT)


def fetch_danmaku(cid):
    if not cid:
        return []
    url = f"https://comment.bilibili.com/{cid}.xml"
    try:
        req = urllib.request.Request(url, headers={
            "User-Agent": UA,
            "Referer": "https://www.bilibili.com/",
            "Accept-Encoding": "deflate, gzip",
        })
        with urllib.request.urlopen(req, timeout=8, context=SSL_CTX) as r:
            raw = r.read()
        try:
            xml_bytes = zlib.decompress(raw, -zlib.MAX_WBITS)
        except Exception:
            try:
                xml_bytes = zlib.decompress(raw, 16 + zlib.MAX_WBITS)
            except Exception:
                xml_bytes = raw
        root = ET.fromstring(xml_bytes)
        items = []
        for d in root.findall("d"):
            p = (d.attrib.get("p") or "").split(",")
            txt = (d.text or "").strip()
            if not p or not txt or len(txt) > 36:
                continue
            try:
                t = float(p[0])
            except ValueError:
                continue
            items.append((t, txt))
        items.sort(key=lambda x: x[0])
        # Thin densely packed danmaku (keep max ~2 per second, up to 240 total)
        out = []
        last_t = -1.0
        for t, txt in items:
            if t - last_t >= 0.45 or len(out) < 10:
                out.append({"t": round(t, 1), "s": txt})
                last_t = t
                if len(out) >= 240:
                    break
        return out
    except Exception:
        return []


class BiliController:
    def __init__(self):
        self.user_name = ""
        self.logged_in = False
        self.wbi_img = ""
        self.wbi_sub = ""
        self.videos = []
        self.cur_idx = -1
        self.cur_vid = None
        self.audio_only = False
        self.playing = False
        self.paused = False

        self.proc = None
        self.proc_lock = threading.Lock()
        self.play_gen = 0
        self.thumb_gen = 0
        self.qr_active = False
        self.qr_gen = 0

    def check_nav(self):
        try:
            nav = http_get_json("https://api.bilibili.com/x/web-interface/nav", timeout=8)
            d = nav.get("data") or {}
            self.logged_in = bool(d.get("isLogin"))
            self.user_name = (d.get("uname") or "").strip() if self.logged_in else ""
            wi = d.get("wbi_img") or {}
            iu = wi.get("img_url") or ""
            su = wi.get("sub_url") or ""
            if iu and su:
                self.wbi_img = iu.rsplit("/", 1)[-1].split(".")[0]
                self.wbi_sub = su.rsplit("/", 1)[-1].split(".")[0]
        except Exception:
            pass

    def sign_wbi(self, params):
        if not self.wbi_img or not self.wbi_sub:
            self.check_nav()
        orig = self.wbi_img + self.wbi_sub
        mixin = "".join(orig[i] for i in MIXIN_KEY_ENC_TAB if i < len(orig))[:32]
        p = dict(params)
        p["wts"] = str(int(time.time()))
        p = {k: re.sub(r"[!'()*]", "", str(v)) for k, v in sorted(p.items())}
        q = urllib.parse.urlencode(p, quote_via=urllib.parse.quote)
        p["w_rid"] = hashlib.md5((q + mixin).encode("utf-8")).hexdigest()
        return urllib.parse.urlencode(p, quote_via=urllib.parse.quote)

    def emit_videos(self, title, vids, fetch_thumbs=True):
        self.videos = vids
        emit({
            "ev": "videos",
            "title": title,
            "count": len(vids),
            "items": [
                {
                    "bvid": v["bvid"],
                    "cid": v["cid"],
                    "title": v["title"],
                    "up": v["up"],
                    "dur": v["dur"],
                }
                for v in vids[:24]
            ],
        })
        if fetch_thumbs:
            self.fetch_page_thumbs(0)

    def fetch_page_thumbs(self, page):
        self.thumb_gen += 1
        gen = self.thumb_gen
        start = page * 6
        subset = list(enumerate(self.videos[start:start + 6]))
        def worker():
            for slot, v in subset:
                if gen != self.thumb_gen:
                    return
                pic = v.get("pic") or ""
                if not pic:
                    continue
                out_p = f"{THUMB_DIR}/bili-t{slot}.1bit"
                if dither_url_to_1bit(pic, 272, 153, out_p) and gen == self.thumb_gen:
                    emit({"ev": "thumb", "page": page, "slot": slot, "path": out_p})
        threading.Thread(target=worker, daemon=True).start()

    def load_tab(self, tab):
        emit({"ev": "status", "msg": f"Loading {tab}..."})
        try:
            vids = []
            title = "Bilibili Popular"
            if tab == "popular":
                res = http_get_json("https://api.bilibili.com/x/web-interface/popular?ps=25&pn=1")
                for x in ((res.get("data") or {}).get("list") or []):
                    vids.append({
                        "bvid": x.get("bvid", ""),
                        "cid": int(x.get("cid") or 0),
                        "title": strip_html(x.get("title")),
                        "up": ((x.get("owner") or {}).get("name") or "UP").strip(),
                        "dur": int(x.get("duration") or 0),
                        "pic": x.get("pic") or "",
                    })
                title = "Bilibili Popular"
            elif tab == "ranking":
                res = http_get_json("https://api.bilibili.com/x/web-interface/ranking/v2?rid=0&type=all")
                for x in ((res.get("data") or {}).get("list") or [])[:25]:
                    vids.append({
                        "bvid": x.get("bvid", ""),
                        "cid": int(x.get("cid") or 0),
                        "title": strip_html(x.get("title")),
                        "up": ((x.get("owner") or {}).get("name") or "UP").strip(),
                        "dur": int(x.get("duration") or 0),
                        "pic": x.get("pic") or "",
                    })
                title = "Bilibili Ranking"
            elif tab == "feed":
                if self.logged_in:
                    res = http_get_json("https://api.bilibili.com/x/web-interface/history/cursor?ps=25&type=archive")
                    for x in ((res.get("data") or {}).get("list") or []):
                        h = x.get("history") or {}
                        if not h.get("bvid"):
                            continue
                        vids.append({
                            "bvid": h.get("bvid", ""),
                            "cid": int(h.get("cid") or 0),
                            "title": strip_html(x.get("title")),
                            "up": (x.get("author_name") or "UP").strip(),
                            "dur": int(x.get("duration") or 0),
                            "pic": x.get("cover") or "",
                        })
                    title = f"{self.user_name}'s History"
                if not vids:
                    res = http_get_json("https://api.bilibili.com/x/web-interface/ranking/v2?rid=188&type=all")
                    for x in ((res.get("data") or {}).get("list") or [])[:25]:
                        vids.append({
                            "bvid": x.get("bvid", ""),
                            "cid": int(x.get("cid") or 0),
                            "title": strip_html(x.get("title")),
                            "up": ((x.get("owner") or {}).get("name") or "UP").strip(),
                            "dur": int(x.get("duration") or 0),
                            "pic": x.get("pic") or "",
                        })
                    title = "Tech & Digital"
            self.emit_videos(title, vids)
        except Exception as e:
            emit({"ev": "error", "msg": f"Load failed: {e}"})

    def search_videos(self, q, auto_play=False, audio_only=None):
        q = (q or "").strip()
        if not q:
            return
        if audio_only is not None:
            self.audio_only = bool(audio_only)
        emit({"ev": "status", "msg": f"Searching Bilibili: {q}..."})
        ensure_buvid3()
        vids = []
        try:
            qs = urllib.parse.urlencode({"search_type": "video", "keyword": q, "page": 1})
            res = http_get_json(f"https://api.bilibili.com/x/web-interface/search/type?{qs}")
            raw_list = ((res.get("data") or {}).get("result")) or []
            if not raw_list:
                qs2 = self.sign_wbi({"search_type": "video", "keyword": q, "page": 1})
                res = http_get_json(f"https://api.bilibili.com/x/web-interface/wbi/search/type?{qs2}")
                raw_list = ((res.get("data") or {}).get("result")) or []
            for x in raw_list[:25]:
                if not x.get("bvid"):
                    continue
                vids.append({
                    "bvid": x.get("bvid", ""),
                    "cid": 0,
                    "title": strip_html(x.get("title")),
                    "up": (x.get("author") or "UP").strip(),
                    "dur": parse_dur_str(x.get("duration")),
                    "pic": x.get("pic") or "",
                })
        except Exception as e:
            emit({"ev": "error", "msg": f"Search failed: {e}"})
            return
        self.emit_videos(f"Search: {q}", vids, fetch_thumbs=(not auto_play))
        if auto_play and vids:
            self.play_index(0)

    def stop_player(self):
        with self.proc_lock:
            p = self.proc
            self.proc = None
        if p and p.poll() is None:
            try:
                p.stdin.write("QUIT\n")
                p.stdin.flush()
            except Exception:
                pass
            try:
                p.wait(timeout=1.0)
            except Exception:
                try:
                    p.terminate()
                except Exception:
                    pass
        self.playing = False
        self.paused = False

    def player_cmd(self, cmd):
        with self.proc_lock:
            p = self.proc
        if p and p.poll() is None and p.stdin:
            try:
                p.stdin.write(cmd + "\n")
                p.stdin.flush()
            except Exception:
                pass

    def play_index(self, idx):
        if not self.videos or idx < 0 or idx >= len(self.videos):
            return
        self.thumb_gen += 1  # Immediately cancel background feed thumbnail fetches so playback starts fast!
        self.play_gen += 1
        gen = self.play_gen
        v = self.videos[idx]
        self.cur_idx = idx
        self.cur_vid = v
        self.stop_player()

        emit({
            "ev": "now",
            "idx": idx,
            "bvid": v["bvid"],
            "title": v["title"],
            "up": v["up"],
            "dur": v["dur"],
            "audio_only": self.audio_only,
            "status": f"Opening {v['bvid']}...",
        })
        threading.Thread(target=self._play_worker, args=(gen, v), daemon=True).start()

    def _play_worker(self, gen, v):
        bvid = v["bvid"]
        cid = v.get("cid") or 0
        pic = v.get("pic") or ""
        try:
            if not cid or not pic:
                info = http_get_json(f"https://api.bilibili.com/x/web-interface/view?bvid={bvid}")
                d = info.get("data") or {}
                cid = int(d.get("cid") or 0)
                if not pic:
                    pic = d.get("pic") or ""
                v["cid"] = cid
                v["pic"] = pic
        except Exception as e:
            if gen == self.play_gen:
                emit({"ev": "error", "msg": f"Video info error: {e}"})
            return

        if gen != self.play_gen:
            return

        # Fetch 360p MP4 stream URL FIRST (never let cover/danmaku compete with startup on 433MHz single core!)
        try:
            pu = http_get_json(
                f"https://api.bilibili.com/x/player/playurl?bvid={bvid}&cid={cid}&qn=16&fnval=1&platform=html5&high_quality=0"
            )
            durl = ((pu.get("data") or {}).get("durl")) or []
            if not durl or not durl[0].get("url"):
                emit({"ev": "error", "msg": "Stream unavailable (PGC/VIP video - pick another)"})
                return
            stream_url = durl[0]["url"]
        except Exception as e:
            if gen == self.play_gen:
                emit({"ev": "error", "msg": f"Stream URL error: {e}"})
            return

        if gen != self.play_gen:
            return

        # Only download 400x225 cover in Audio-Only mode; delay danmaku fetch 2.5s until playback is steady!
        if self.audio_only and pic:
            def do_cov():
                p = make_atkinson_cover_400(pic)
                if p and gen == self.play_gen:
                    emit({"ev": "cover", "path": p})
            threading.Thread(target=do_cov, daemon=True).start()

        def do_dm_delayed():
            time.sleep(2.5)
            if gen != self.play_gen or self.audio_only:
                return
            dm = fetch_danmaku(cid)
            if dm and gen == self.play_gen:
                emit({"ev": "danmaku", "items": dm[:120]})
        threading.Thread(target=do_dm_delayed, daemon=True).start()

        emit({"ev": "status", "msg": "Starting 1984 1-bit stream..."})
        proc = subprocess.Popen(
            [PLAYER_BIN, stream_url, "1" if self.audio_only else "0", cookie_header()],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            bufsize=1,
        )
        with self.proc_lock:
            if gen != self.play_gen:
                proc.terminate()
                return
            self.proc = proc
        self.playing = True
        self.paused = False
        emit({"ev": "state", "playing": True, "paused": False, "audio_only": self.audio_only, "status": "Playing 360p 1-bit"})

        try:
            for ln in proc.stdout:
                if gen != self.play_gen:
                    break
                ln = ln.strip()
                if ln.startswith("POS "):
                    parts = ln.split()
                    if len(parts) >= 6:
                        cur = float(parts[1])
                        dur = float(parts[2])
                        fps = float(parts[3])
                        psd = (parts[4] == "1")
                        ao = (parts[5] == "1")
                        self.paused = psd
                        self.audio_only = ao
                        emit({
                            "ev": "prog",
                            "cur": int(cur),
                            "dur": int(dur),
                            "fps": round(fps, 1),
                            "paused": psd,
                            "audio_only": ao,
                        })
                elif ln.startswith("ERR "):
                    emit({"ev": "error", "msg": ln[4:]})
                elif ln == "EOF":
                    self.playing = False
                    self.paused = False
                    emit({"ev": "state", "playing": False, "paused": False, "audio_only": self.audio_only, "status": "Finished"})
                    break
        except Exception:
            pass

    # --- Bilibili 1-bit QR Code Login ---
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
            res = http_get_json("https://passport.bilibili.com/x/passport-login/web/qrcode/generate")
            d = res.get("data") or {}
            qr_url = d.get("url") or ""
            qr_key = d.get("qrcode_key") or ""
            if not qr_url or not qr_key:
                emit({"ev": "qr_err", "msg": "Failed to fetch Bilibili QR"})
                return
            import qrcode
            qr = qrcode.QRCode(border=1, box_size=1, error_correction=qrcode.constants.ERROR_CORRECT_L)
            qr.add_data(qr_url)
            qr.make(fit=True)
            mat = qr.get_matrix()
            sz = len(mat)
            bits = "".join("1" if c else "0" for row in mat for c in row)
            if gen != self.qr_gen:
                return
            emit({"ev": "qr", "size": sz, "bits": bits, "status": "Scan with Bilibili App"})

            for _ in range(90):
                time.sleep(2.0)
                if gen != self.qr_gen or not self.qr_active:
                    return
                chk = http_get_json(
                    f"https://passport.bilibili.com/x/passport-login/web/qrcode/poll?qrcode_key={qr_key}",
                    capture_cookies=True,
                )
                code = int(((chk.get("data") or {}).get("code")) if chk.get("data") else -1)
                if code == 86101:
                    continue
                elif code == 86090:
                    emit({"ev": "qr_status", "status": "Scanned! Tap Confirm on Bilibili App"})
                elif code == 0:
                    self.qr_active = False
                    self.check_nav()
                    emit({"ev": "qr_done", "user": self.user_name or "Bilibili User"})
                    self.load_tab("feed")
                    return
                elif code == 86038:
                    emit({"ev": "qr_err", "msg": "QR expired. Click Refresh."})
                    self.qr_active = False
                    return
        except Exception as e:
            if gen == self.qr_gen:
                emit({"ev": "qr_err", "msg": f"QR error: {e}"})


def main():
    load_cookies()
    ctl = BiliController()
    emit({"ev": "ready", "user": ctl.user_name, "logged_in": ctl.logged_in})

    def init_bg():
        ensure_buvid3()
        ctl.check_nav()
        if ctl.logged_in:
            emit({"ev": "ready", "user": ctl.user_name, "logged_in": ctl.logged_in})

    threading.Thread(target=init_bg, daemon=True).start()
    threading.Thread(target=ctl.load_tab, args=("popular",), daemon=True).start()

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
            ctl.qr_cancel()
            ctl.stop_player()
            break
        elif cmd == "tab":
            threading.Thread(target=ctl.load_tab, args=(req.get("tab", "popular"),), daemon=True).start()
        elif cmd == "search":
            threading.Thread(target=ctl.search_videos, args=(req.get("q", ""), False, None), daemon=True).start()
        elif cmd == "play_search":
            ao = req.get("audio_only")
            threading.Thread(target=ctl.search_videos, args=(req.get("q", ""), True, ao), daemon=True).start()
        elif cmd == "play_idx":
            ctl.play_index(int(req.get("idx", 0)))
        elif cmd == "page":
            ctl.fetch_page_thumbs(int(req.get("page", 0)))
        elif cmd == "pause":
            ctl.player_cmd("PAUSE")
        elif cmd == "seek":
            ctl.player_cmd(f"SEEK {int(req.get('delta', 15))}")
        elif cmd == "audio_only":
            ctl.audio_only = bool(req.get("on", False))
            ctl.player_cmd(f"AUDIO {1 if ctl.audio_only else 0}")
            emit({"ev": "state", "playing": ctl.playing, "paused": ctl.paused, "audio_only": ctl.audio_only,
                  "status": "Audio-Only Podcast Mode" if ctl.audio_only else "Playing 360p 1-bit"})
        elif cmd == "stop":
            ctl.play_gen += 1
            ctl.stop_player()
            emit({"ev": "state", "playing": False, "paused": False, "audio_only": ctl.audio_only, "status": "Stopped"})
        elif cmd == "qr_start":
            ctl.qr_start()
        elif cmd == "qr_cancel":
            ctl.qr_cancel()
        elif cmd == "logout":
            clear_cookies()
            ctl.logged_in = False
            ctl.user_name = ""
            emit({"ev": "ready", "user": "", "logged_in": False})
            threading.Thread(target=ctl.load_tab, args=("popular",), daemon=True).start()


if __name__ == "__main__":
    main()
