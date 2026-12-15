#!/usr/bin/env python3
"""Lightweight LAN HTTP portal for XO-1 Screenshots & GB/GBC/GBA ROM Uploads (port 8080)."""
import os
import re
import html
import json
import zipfile
import tempfile
import urllib.parse
from http.server import HTTPServer, BaseHTTPRequestHandler

SHOTS_DIR = "/opt/mac/screenshots"
ROMS_DIR = "/opt/mac/roms"
SAVES_DIR = "/opt/mac/roms/saves"
PORT = 8080
VALID_EXTS = (".gb", ".gbc", ".gba", ".p8", ".p8.png")


def safe_filename(name):
    name = os.path.basename(name or "").strip()
    name = re.sub(r'[\\/\x00-\x1f<>:"|?*]', "_", name)
    return name


def list_roms():
    items = []
    if os.path.isdir(ROMS_DIR):
        for name in sorted(os.listdir(ROMS_DIR), key=lambda s: s.lower()):
            low = name.lower()
            if low.endswith(VALID_EXTS):
                fp = os.path.join(ROMS_DIR, name)
                if os.path.isfile(fp):
                    if low.endswith(".p8.png"):
                        ext = "P8"
                        base = name[:-7]
                    elif low.endswith(".p8"):
                        ext = "P8"
                        base = name[:-3]
                    else:
                        ext = os.path.splitext(low)[1][1:].upper()
                        base = os.path.splitext(name)[0]
                    has_sav = os.path.isfile(os.path.join(SAVES_DIR, base + ".sav"))
                    items.append((name, ext, os.path.getsize(fp), has_sav))
    return items


STYLE = """
body{margin:0;background:#0b0f17;color:#f1f5f9;font-family:-apple-system,BlinkMacSystemFont,sans-serif;padding:16px;max-width:860px;margin:0 auto}
.tabs{display:flex;gap:10px;margin-bottom:18px}
.tab{flex:1;text-align:center;padding:11px 12px;border-radius:10px;background:#141b29;border:1px solid #263146;color:#94a3b8;text-decoration:none;font-weight:600;font-size:15px}
.tab.active{background:#123048;border-color:#38bdf8;color:#38bdf8}
h1{font-size:20px;margin:0 0 6px}
.sub{color:#94a3b8;font-size:13px;margin:0 0 16px}
.grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(260px,1fr));gap:14px}
.card{background:#141b29;border:1px solid #263146;border-radius:12px;overflow:hidden}
.card img{width:100%;display:block;image-rendering:pixelated;background:#000}
.meta{display:flex;justify-content:space-between;align-items:center;padding:10px 12px;font-size:12px;color:#94a3b8;gap:8px}
.btn{background:#123048;color:#38bdf8;border:1px solid #38bdf8;border-radius:8px;padding:6px 12px;text-decoration:none;font-weight:600;font-size:13px;cursor:pointer;display:inline-block}
.btn-del{background:#3a1420;color:#f43f5e;border:1px solid #f43f5e;border-radius:8px;padding:5px 10px;font-weight:600;font-size:12px;cursor:pointer}
.upload-box{background:#141b29;border:2px dashed #38bdf8;border-radius:14px;padding:24px 16px;text-align:center;margin-bottom:18px}
.upload-box input{display:none}
.pick-btn{background:#38bdf8;color:#0b0f17;border:none;border-radius:10px;padding:12px 24px;font-size:16px;font-weight:700;cursor:pointer}
#status{margin-top:12px;font-size:14px;color:#38bdf8;min-height:20px}
.rom-row{display:flex;align-items:center;justify-content:space-between;background:#141b29;border:1px solid #263146;border-radius:10px;padding:12px 14px;margin-bottom:10px;gap:10px}
.rom-left{display:flex;align-items:center;gap:10px;min-width:0}
.badge{font-size:11px;font-weight:700;padding:3px 7px;border-radius:6px;flex-shrink:0}
.badge.GB{background:#113224;color:#22c55e;border:1px solid #22c55e}
.badge.GBC{background:#123048;color:#38bdf8;border:1px solid #38bdf8}
.badge.GBA{background:#202444;color:#818cf8;border:1px solid #818cf8}
.badge.P8{background:#3a1420;color:#f43f5e;border:1px solid #f43f5e}
.rom-name{font-weight:600;font-size:14px;word-break:break-all}
.rom-sub{font-size:12px;color:#94a3b8;margin-top:2px}
.empty{color:#94a3b8;text-align:center;padding:40px 0}
"""


class PortalHandler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def _send_bytes(self, code, ctype, data):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        parsed = urllib.parse.urlparse(self.path)
        path = urllib.parse.unquote(parsed.path)

        if path in ("/", "/index.html"):
            files = []
            if os.path.isdir(SHOTS_DIR):
                for name in sorted(os.listdir(SHOTS_DIR), reverse=True):
                    if name.lower().endswith(".png"):
                        fp = os.path.join(SHOTS_DIR, name)
                        try:
                            files.append((name, os.path.getsize(fp)))
                        except OSError:
                            pass
            cards = []
            for name, sz in files:
                ename = html.escape(name)
                uname = urllib.parse.quote(name)
                kb = max(1, (sz + 512) // 1024)
                cards.append(
                    f'<div class="card">'
                    f'<a href="/img/{uname}" target="_blank"><img src="/img/{uname}" loading="lazy"></a>'
                    f'<div class="meta"><span>{ename} · {kb} KB</span>'
                    f'<a class="btn" href="/img/{uname}" download="{ename}">保存原图</a></div>'
                    f'</div>'
                )
            body_cards = "\n".join(cards) if cards else '<p class="empty">还没有截屏，在 XO-1 上按第 4 个圆圈键即可截屏。</p>'
            page = f"""<!doctype html><html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>XO-1 手机传输中心</title><style>{STYLE}</style></head><body>
<div class="tabs">
  <a class="tab active" href="/">截屏相册</a>
  <a class="tab" href="/roms">传 GB/GBA/PICO-8 游戏</a>
</div>
<h1>XO-1 截屏相册</h1>
<p class="sub">共 {len(files)} 张无损 PNG 截屏（含 Macintosh 与掌机截屏）</p>
<div class="grid">{body_cards}</div>
</body></html>"""
            self._send_bytes(200, "text/html; charset=utf-8", page.encode("utf-8"))
            return

        if path == "/roms":
            roms = list_roms()
            rows = []
            for name, ext, sz, has_sav in roms:
                ename = html.escape(name)
                uname = urllib.parse.quote(name)
                sz_str = f"{sz/1048576:.1f} MB" if sz >= 1048576 else f"{max(1, sz//1024)} KB"
                sav_tag = " · 有进度存档" if has_sav else ""
                rows.append(
                    f'<div class="rom-row">'
                    f'<div class="rom-left"><span class="badge {ext}">{ext}</span>'
                    f'<div><div class="rom-name">{ename}</div>'
                    f'<div class="rom-sub">{sz_str}{sav_tag}</div></div></div>'
                    f'<button class="btn-del" onclick="delRom(\'{uname}\')">删除</button>'
                    f'</div>'
                )
            rom_html = "\n".join(rows) if rows else '<p class="empty">还没有游戏，点上方按钮从手机上传 .gb / .gbc / .gba / .zip</p>'
            page = f"""<!doctype html><html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>XO-1 掌机传游戏</title><style>{STYLE}</style></head><body>
<div class="tabs">
  <a class="tab" href="/">截屏相册</a>
  <a class="tab active" href="/roms">传 GB/GBA/PICO-8 游戏</a>
</div>
<h1>上传 GB / GBA / PICO-8 游戏到 XO-1</h1>
<p class="sub">支持直接上传 .gb / .gbc / .gba / .p8 / .p8.png 卡带或 .zip 压缩包，传完 XO-1 列表立刻可见</p>
<div class="upload-box">
  <input id="f" type="file" multiple accept=".gb,.gbc,.gba,.p8,.png,.zip">
  <button class="pick-btn" onclick="document.getElementById('f').click()">选择手机里的 ROM 文件</button>
  <div id="status">可一次选多个游戏，单个最大 64 MB</div>
</div>
<div id="list">{rom_html}</div>
<script>
document.getElementById('f').addEventListener('change', async function(e) {{
  const files = Array.from(e.target.files || []);
  const st = document.getElementById('status');
  if (!files.length) return;
  let ok = 0;
  for (let i = 0; i < files.length; i++) {{
    const file = files[i];
    st.style.color = '#38bdf8';
    st.textContent = `正在上传 (${{i+1}}/${{files.length}})：${{file.name}} ...`;
    try {{
      const res = await fetch('/api/upload-rom?name=' + encodeURIComponent(file.name), {{
        method: 'POST',
        body: file
      }});
      const j = await res.json();
      if (j.ok) {{
        ok += (j.added || []).length;
      }} else {{
        st.style.color = '#f43f5e';
        st.textContent = '上传失败：' + (j.error || '未知错误');
        return;
      }}
    }} catch (err) {{
      st.style.color = '#f43f5e';
      st.textContent = '网络出错：' + err;
      return;
    }}
  }}
  st.style.color = '#22c55e';
  st.textContent = `成功导入 ${{ok}} 个游戏！正在刷新列表...`;
  setTimeout(() => location.reload(), 700);
}});
async function delRom(uname) {{
  if (!confirm('确定从 XO-1 删除这个游戏吗？')) return;
  await fetch('/api/del-rom?name=' + uname, {{ method: 'POST' }});
  location.reload();
}}
</script>
</body></html>"""
            self._send_bytes(200, "text/html; charset=utf-8", page.encode("utf-8"))
            return

        if path.startswith("/img/"):
            fname = os.path.basename(path[5:])
            fp = os.path.join(SHOTS_DIR, fname)
            if fname.lower().endswith(".png") and os.path.isfile(fp):
                with open(fp, "rb") as f:
                    data = f.read()
                self._send_bytes(200, "image/png", data)
                return

        self.send_error(404)

    def do_POST(self):
        parsed = urllib.parse.urlparse(self.path)
        qs = urllib.parse.parse_qs(parsed.query)

        if parsed.path == "/api/upload-rom":
            raw_name = (qs.get("name") or [""])[0]
            fname = safe_filename(raw_name)
            try:
                clen = int(self.headers.get("Content-Length", "0"))
            except ValueError:
                clen = 0
            if not fname or clen <= 0 or clen > 64 * 1024 * 1024:
                self._send_bytes(400, "application/json", json.dumps({"ok": False, "error": "文件名无效或超过 64MB"}).encode())
                return

            os.makedirs(ROMS_DIR, exist_ok=True)
            low = fname.lower()
            added = []

            if low.endswith(VALID_EXTS):
                dst = os.path.join(ROMS_DIR, fname)
                rem = clen
                with open(dst, "wb") as out:
                    while rem > 0:
                        chunk = self.rfile.read(min(65536, rem))
                        if not chunk:
                            break
                        out.write(chunk)
                        rem -= len(chunk)
                added.append(fname)
            elif low.endswith(".zip"):
                fd, tmp_zip = tempfile.mkstemp(suffix=".zip", dir="/tmp")
                try:
                    rem = clen
                    with os.fdopen(fd, "wb") as out:
                        while rem > 0:
                            chunk = self.rfile.read(min(65536, rem))
                            if not chunk:
                                break
                            out.write(chunk)
                            rem -= len(chunk)
                    with zipfile.ZipFile(tmp_zip, "r") as zf:
                        for zi in zf.infolist():
                            if zi.is_dir():
                                continue
                            inner = safe_filename(zi.filename)
                            if inner.lower().endswith(VALID_EXTS):
                                dst = os.path.join(ROMS_DIR, inner)
                                with zf.open(zi, "r") as src, open(dst, "wb") as out:
                                    while True:
                                        buf = src.read(65536)
                                        if not buf:
                                            break
                                        out.write(buf)
                                added.append(inner)
                except Exception as e:
                    self._send_bytes(400, "application/json", json.dumps({"ok": False, "error": f"ZIP 解压失败: {e}"}).encode())
                    return
                finally:
                    try:
                        os.unlink(tmp_zip)
                    except OSError:
                        pass
                if not added:
                    self._send_bytes(400, "application/json", json.dumps({"ok": False, "error": "压缩包内未找到 .gb/.gbc/.gba 文件"}).encode())
                    return
            else:
                # Drain body cleanly
                rem = clen
                while rem > 0:
                    chunk = self.rfile.read(min(65536, rem))
                    if not chunk:
                        break
                    rem -= len(chunk)
                self._send_bytes(400, "application/json", json.dumps({"ok": False, "error": "仅支持 .gb / .gbc / .gba / .zip"}).encode())
                return

            self._send_bytes(200, "application/json", json.dumps({"ok": True, "added": added}).encode())
            return

        if parsed.path == "/api/del-rom":
            raw_name = (qs.get("name") or [""])[0]
            fname = safe_filename(raw_name)
            fp = os.path.join(ROMS_DIR, fname)
            if fname.lower().endswith(VALID_EXTS) and os.path.isfile(fp):
                try:
                    os.unlink(fp)
                except OSError:
                    pass
            self._send_bytes(200, "application/json", b'{"ok":true}')
            return

        self.send_error(404)


def main():
    os.makedirs(SHOTS_DIR, exist_ok=True)
    os.makedirs(ROMS_DIR, exist_ok=True)
    os.makedirs(SAVES_DIR, exist_ok=True)
    HTTPServer.allow_reuse_address = True
    srv = HTTPServer(("0.0.0.0", PORT), PortalHandler)
    srv.serve_forever()


if __name__ == "__main__":
    main()
