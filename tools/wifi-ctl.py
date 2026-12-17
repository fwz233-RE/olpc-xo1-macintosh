#!/usr/bin/env python3
"""XO-1 Modern Host Shell Wi-Fi helper (wraps wpa_cli + dhclient)."""
import sys
import os
import re
import time
import subprocess

IFACE = "wlan0"


def run(cmd, timeout=10):
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        return p.returncode, p.stdout, p.stderr
    except Exception as e:
        return 1, "", str(e)


def unescape_ssid(s):
    """Decode wpa_cli \\xNN escapes into printable UTF-8 text."""
    out = bytearray()
    i = 0
    while i < len(s):
        if s[i] == "\\" and i + 3 < len(s) and s[i + 1] == "x":
            try:
                out.append(int(s[i + 2 : i + 4], 16))
                i += 4
                continue
            except ValueError:
                pass
        out.extend(s[i].encode("utf-8", "ignore"))
        i += 1
    try:
        return out.decode("utf-8", "replace")
    except Exception:
        return s


def wpa_status():
    rc, out, _ = run(["wpa_cli", "-i", IFACE, "status"], timeout=3)
    d = {}
    if rc == 0:
        for line in out.splitlines():
            if "=" in line:
                k, v = line.split("=", 1)
                d[k.strip()] = v.strip()
    if "ip_address" not in d:
        rc2, out2, _ = run(["ip", "-4", "-o", "addr", "show", IFACE], timeout=3)
        m = re.search(r"inet\s+(\d+\.\d+\.\d+\.\d+)", out2)
        if m:
            d["ip_address"] = m.group(1)
    sig = -100
    rc3, out3, _ = run(["wpa_cli", "-i", IFACE, "signal_poll"], timeout=3)
    if rc3 == 0:
        for line in out3.splitlines():
            if line.startswith("RSSI="):
                try:
                    sig = int(line.split("=", 1)[1].strip())
                except ValueError:
                    pass
    d["rssi"] = str(sig)
    return d


def cmd_status():
    d = wpa_status()
    state = d.get("wpa_state", "DISCONNECTED")
    ssid = unescape_ssid(d.get("ssid", ""))
    ip = d.get("ip_address", "")
    rssi = d.get("rssi", "-100")
    print(f"{state}\t{ssid}\t{ip}\t{rssi}")


def list_saved():
    rc, out, _ = run(["wpa_cli", "-i", IFACE, "list_networks"], timeout=4)
    saved = {}
    if rc == 0:
        for line in out.splitlines()[1:]:
            parts = line.split("\t")
            if len(parts) >= 2:
                nid = parts[0].strip()
                ssid = unescape_ssid(parts[1].strip())
                flags = parts[3].strip() if len(parts) >= 4 else ""
                saved[ssid] = (nid, flags)
    return saved


def cmd_scan():
    run(["wpa_cli", "-i", IFACE, "scan"], timeout=4)
    time.sleep(2.2)
    st = wpa_status()
    cur_ssid = unescape_ssid(st.get("ssid", "")) if st.get("wpa_state") == "COMPLETED" else ""
    saved = list_saved()

    rc, out, _ = run(["wpa_cli", "-i", IFACE, "scan_results"], timeout=4)
    best = {}
    if rc == 0:
        for line in out.splitlines()[1:]:
            parts = line.split("\t")
            if len(parts) < 5:
                continue
            try:
                sig = int(parts[2].strip())
            except ValueError:
                sig = -99
            flags = parts[3].strip()
            ssid = unescape_ssid(parts[4].strip())
            if not ssid or ssid.startswith("\\x00"):
                continue
            sec = "开放"
            if "WPA3" in flags or "SAE" in flags:
                sec = "WPA3"
            elif "WPA2" in flags:
                sec = "WPA2"
            elif "WPA" in flags:
                sec = "WPA"
            elif "WEP" in flags:
                sec = "WEP"
            if ssid not in best or sig > best[ssid][0]:
                best[ssid] = (sig, sec)

    items = sorted(best.items(), key=lambda kv: (kv[0] != cur_ssid, -kv[1][0]))
    for ssid, (sig, sec) in items[:24]:
        is_cur = 1 if ssid == cur_ssid else 0
        is_saved = 1 if ssid in saved else 0
        safe_ssid = ssid.replace("\t", " ").replace("\n", "")
        print(f"{sig}\t{sec}\t{is_cur}\t{is_saved}\t{safe_ssid}")


def cmd_connect(ssid, psk):
    saved = list_saved()
    nid = None
    if ssid in saved and psk == "":
        nid = saved[ssid][0]
    else:
        if ssid in saved:
            nid = saved[ssid][0]
        else:
            rc, out, _ = run(["wpa_cli", "-i", IFACE, "add_network"], timeout=4)
            if rc != 0:
                print("ERR\t创建网络配置失败")
                return 1
            nid = out.strip().splitlines()[-1].strip()
        q_ssid = '"' + ssid.replace("\\", "\\\\").replace('"', '\\"') + '"'
        rc, out, _ = run(["wpa_cli", "-i", IFACE, "set_network", nid, "ssid", q_ssid], timeout=4)
        if "OK" not in out:
            print("ERR\t无效的热点名称")
            return 1
        if psk:
            run(["wpa_cli", "-i", IFACE, "set_network", nid, "key_mgmt", "WPA-PSK"], timeout=4)
            run(["wpa_cli", "-i", IFACE, "set_network", nid, "ieee80211w", "0"], timeout=4)
            run(["wpa_cli", "-i", IFACE, "set_network", nid, "scan_ssid", "1"], timeout=4)
            q_psk = '"' + psk.replace("\\", "\\\\").replace('"', '\\"') + '"'
            rc, out, _ = run(["wpa_cli", "-i", IFACE, "set_network", nid, "psk", q_psk], timeout=4)
            if "OK" not in out:
                print("ERR\t密码长度需为 8~63 位")
                return 1
        else:
            run(["wpa_cli", "-i", IFACE, "set_network", nid, "key_mgmt", "NONE"], timeout=4)

    run(["wpa_cli", "-i", IFACE, "select_network", nid], timeout=4)
    run(["wpa_cli", "-i", IFACE, "enable_network", nid], timeout=4)
    run(["wpa_cli", "-i", IFACE, "reassociate"], timeout=4)

    connected = False
    for _ in range(32):
        time.sleep(0.5)
        st = wpa_status()
        if st.get("wpa_state") == "COMPLETED" and unescape_ssid(st.get("ssid", "")) == ssid:
            connected = True
            break

    if not connected:
        run(["wpa_cli", "-i", IFACE, "enable_network", "all"], timeout=4)
        print("ERR\t连接超时或密码错误")
        return 1

    run(["wpa_cli", "-i", IFACE, "save_config"], timeout=4)
    run(["dhclient", "-r", IFACE], timeout=4)
    run(["ip", "addr", "flush", "dev", IFACE], timeout=4)
    run(["dhclient", "-1", IFACE], timeout=12)
    st = wpa_status()
    ip = st.get("ip_address", "")
    print(f"OK\t{ip or '已连接'}")
    return 0


def main():
    if len(sys.argv) < 2:
        print("usage: wifi-ctl.py status|scan|connect [ssid] [psk]")
        return 1
    sub = sys.argv[1]
    if sub == "status":
        cmd_status()
        return 0
    if sub == "scan":
        cmd_scan()
        return 0
    if sub == "connect":
        if len(sys.argv) < 3:
            print("ERR\t缺少热点名称")
            return 1
        ssid = sys.argv[2]
        psk = sys.argv[3] if len(sys.argv) >= 4 else ""
        return cmd_connect(ssid, psk)
    return 1


if __name__ == "__main__":
    sys.exit(main())
