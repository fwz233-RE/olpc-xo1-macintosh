#!/usr/bin/env python3
import subprocess, shutil, os

def run_hfs(cmd):
    r = subprocess.run(cmd, capture_output=True)
    return r.stdout.decode("mac_roman", errors="replace")

def walk_hfs(vol_name, dsk_idx, path=":", depth=0, out=None):
    if depth > 4:
        return
    txt = run_hfs(["hls", "-1a", "-l", path])
    for line in txt.splitlines():
        if len(line) < 40:
            continue
        is_dir = line.startswith("d")
        # Format: d         5 items               ...  Name
        # or      f  APPL/????      0   51200 ...  Name
        parts = line.split(None, 7)
        if len(parts) < 8:
            continue
        name = parts[7].strip()
        if not name or name in (".", "..") or name.startswith("."):
            continue
        if name in ("Desktop", "Desktop DB", "Desktop DF", "System Folder", "Desktop Folder"):
            continue
        # Sanitize to clean ASCII for 1984 8x8 bitmap font display
        disp = name.replace("\u2122", "TM").replace("\u00a9", "(c)").replace("\u0192", "f").replace("\u2022", "*")
        disp = "".join(c if 32 <= ord(c) < 127 else " " for c in disp).strip()
        if not disp:
            continue
        loc = vol_name if path == ":" else (vol_name + " > " + path.strip(":").replace(":", " > "))
        loc = "".join(c if 32 <= ord(c) < 127 else " " for c in loc)
        if is_dir:
            out.append(("DIR", disp, loc, str(dsk_idx)))
            sub = (path + name + ":") if path.endswith(":") else (path + ":" + name + ":")
            walk_hfs(vol_name, dsk_idx, sub, depth + 1, out)
        else:
            ftype = parts[1][:4] if len(parts) > 1 else "FILE"
            kind = "APP" if ftype == "APPL" else "DOC"
            out.append((kind, disp, loc, str(dsk_idx)))

items = []
for idx, fn in enumerate(["disk1.dsk", "disk2.dsk", "disk3.dsk", "disk4.dsk"], 1):
    src = f"/opt/mac/{fn}"
    if not os.path.exists(src):
        continue
    tmp = f"/tmp/idx_{fn}"
    shutil.copy2(src, tmp)
    out_m = run_hfs(["hmount", tmp])
    vol = fn
    for l in out_m.splitlines():
        if "Volume name is" in l and '"' in l:
            vol = l.split('"')[1]
            break
    walk_hfs(vol, idx, ":", 0, items)
    run_hfs(["humount"])
    os.remove(tmp)

# Deduplicate & sort: APPs first, then DIRs, then DOCs
order = {"APP": 0, "DIR": 1, "DOC": 2}
items.sort(key=lambda x: (order.get(x[0], 9), x[1].lower()))

with open("/opt/mac/spotlight.idx", "w") as f:
    for kind, disp, loc, dsk_idx in items:
        f.write(f"{kind}\t{disp}\t{loc}\t{dsk_idx}\n")

print(f"Indexed {len(items)} items into /opt/mac/spotlight.idx")
for it in items[:30]:
    print(" ", it)
