#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""小智·智伴一键安装 / 更新脚本

用法：
  Windows: 双击 install.bat，或 python install.py
  Linux/macOS/WSL: python3 install.py
  无线安装: python install.py --host <设备IP>
  可选参数: --no-reboot --no-menu --no-backup --dry-run --adb <adb路径>

说明：
  - 参考原版部署流程：首次安装通过 USB ADB 先部署 xwebd，再部署 sair 等组件；原厂/刷机设备默认已开启 ADB。
  - Windows 仓库自带 platform-tools，无需另装 ADB 即可一键安装。
  - 自动优先使用 ADB（USB）；没有 ADB 时提示输入设备 IP，通过 Telnet(23) + xwebd(8080) 安装。
  - 首次安装（设备还没有 xwebd）必须先通过 USB ADB 连接电脑。
  - 自动补齐 test.sh 的 telnetd、USB ADB 保持、看门狗、xclock、菜单插件启动项。
  - 安装前会备份 test.sh / xclock.conf 等文件；不会覆盖设备已有的 xclock.conf 和菜单插件确认标记。
"""

import argparse
import hashlib
import json
import os
import re
import shlex
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from datetime import datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parent
UPGRADE = "/var/upgrade"
# 可选：DUI 授权 device profile（旧固件需要，属于授权文件，不提交到公开仓库）
SAVEPROFILE_CANDIDATES = [
    ROOT / "saveprofile.txt",
    ROOT / "device" / "assistant" / "resources" / "saveprofile.txt",
    ROOT / "device" / "assistant" / "saveprofile.txt",
]

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass


def log(msg):
    print("[install] " + msg, flush=True)


def write_text_lf(path, text):
    # Path.write_text(newline=...) 仅 Python 3.10+ 支持，旧版 Python 用 open 兼容
    with open(str(path), "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def _should_open_browser(no_open=False):
    if no_open:
        return False
    v = os.environ.get("XIAOZHI_NO_OPEN", "").strip().lower()
    return v in ("", "0", "false", "no")


def _open_url_in_browser(url):
    try:
        if os.name == "nt":
            # 用 TEMP 作为工作目录启动浏览器，避免浏览器进程锁住工具/安装包所在目录
            tmp = tempfile.gettempdir()
            subprocess.Popen(
                ["cmd", "/c", "start", "", url],
                cwd=tmp,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
            )
            return True
        import webbrowser
        if sys.platform == "darwin" or os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY"):
            return bool(webbrowser.open(url, new=2))
    except Exception:
        pass
    return False


def wait_web_online(host, port=8080, timeout=20, delay=0.0):
    """等待设备 xwebd Web 控制台可访问（重启后设备需要一段时间上线）。"""
    if not host:
        return False
    if delay > 0:
        time.sleep(delay)
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with urllib.request.urlopen("http://%s:%d/api/system" % (host, port), timeout=2.5) as r:
                if r.status < 500:
                    return True
        except Exception:
            pass
        time.sleep(1.5)
    return False


def auto_open_control_page(host, port=8080, no_open=False, wait_reboot=False):
    """设备上线后自动打开 Web 控制页面（默认 http://<host>:8080/）。"""
    if not _should_open_browser(no_open):
        return False
    url = "http://%s:%d/" % (host, port)
    if wait_reboot:
        log("等待设备重启并启动 Web 控制台（最多约 2 分钟），上线后将自动打开浏览器...")
        ok = wait_web_online(host, port, timeout=120, delay=4.0)
    else:
        ok = wait_web_online(host, port, timeout=15, delay=0.0)
    if not ok:
        log("设备 Web 控制台暂未上线，可稍后手动打开: %s" % url)
        return False
    if _open_url_in_browser(url):
        log("已自动打开 Web 控制页面: %s" % url)
        return True
    log("请打开 Web 控制页面: %s" % url)
    return False


def stop_adb_server(adb):
    """停止 adb 后台 server，避免 adb.exe 持续运行锁住工具所在目录。"""
    if not adb:
        return
    try:
        subprocess.run([adb, "kill-server"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=8)
        log("已停止 adb 后台服务，释放工具目录占用")
    except Exception:
        pass


def adb_forward_web_open(adb, serial, port=8080, timeout=120, delay=4.0):
    """USB ADB 模式下若未知设备 WiFi IP，尝试等待重启后通过 adb forward 打开本地页面。"""
    if not adb:
        return False
    base = [adb] + (["-s", serial] if serial else [])
    if delay > 0:
        time.sleep(delay)
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            r = subprocess.run(base + ["shell", "true"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=4)
            if r.returncode == 0:
                subprocess.run(base + ["forward", "tcp:%d" % port, "tcp:%d" % port],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=5)
                if wait_web_online("127.0.0.1", port, timeout=5, delay=0.0):
                    return True
        except Exception:
            pass
        time.sleep(1.5)
    return False


def md5_file(path):
    h = hashlib.md5()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


class AdbTransport:
    def __init__(self, adb, serial=None):
        self.adb = adb
        self.serial = serial

    def _base(self):
        cmd = [self.adb]
        if self.serial:
            cmd += ["-s", self.serial]
        return cmd

    def run(self, cmd, timeout=30, strict=False):
        marker = "__INST_%d__" % (int(time.time() * 1000) % 1000000)
        remote = "%s; echo %s:$?" % (cmd, marker)
        try:
            r = subprocess.run(self._base() + ["shell", remote],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout)
        except subprocess.TimeoutExpired:
            if strict:
                raise ConnectionError("ADB shell 超时（设备可能正在重启）")
            return 124, "timeout"
        out = (r.stdout + r.stderr).decode("utf-8", "replace")
        m = re.search(re.escape(marker) + r":(\d+)", out)
        if m:
            return int(m.group(1)), out[:m.start()]
        if strict:
            raise ConnectionError("ADB 连接中断（设备可能正在重启）")
        return r.returncode, out

    def upload(self, local, remote, mode=755):
        tmp = remote + ".new"
        rc, _ = self.run("mkdir -p %s" % shlex.quote(remote.rsplit("/", 1)[0]))
        if rc != 0:
            raise RuntimeError("创建远程目录失败: %s" % remote)
        try:
            r = subprocess.run(self._base() + ["push", str(local), tmp],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
        except subprocess.TimeoutExpired:
            raise RuntimeError("ADB push 超时: %s" % local)
        if r.returncode != 0:
            raise RuntimeError("ADB push 失败: %s" % (r.stderr.decode("utf-8", "replace")[:300]))
        rc, out = self.run("chmod %s %s && mv -f %s %s" % (
            mode, shlex.quote(tmp), shlex.quote(tmp), shlex.quote(remote)))
        if rc != 0:
            raise RuntimeError("设置权限/替换文件失败: %s (%s)" % (remote, out[-200:]))

    def md5(self, remote):
        rc, out = self.run("md5sum %s 2>/dev/null" % shlex.quote(remote))
        if rc != 0:
            return None
        m = re.search(r"\b([0-9a-fA-F]{32})\b", out)
        return m.group(1).lower() if m else None


class NetworkTransport:
    def __init__(self, host, telnet_port=23, http_port=8080):
        self.host = host
        self.telnet_port = telnet_port
        self.http_port = http_port
        self.sock = None
        self.connect()

    def _enable_telnet_via_xwebd(self):
        """xwebd 在线但 Telnet 未开启时，尝试通过 xwebd 接口临时开启 Telnet。"""
        if not self._check_http():
            return False
        try:
            body = json.dumps({"service": "telnet", "action": "enable"}).encode("utf-8")
            req = urllib.request.Request(
                "http://%s:%d/api/services/toggle" % (self.host, self.http_port),
                data=body,
                headers={"Content-Type": "application/json"},
                method="POST",
            )
            with urllib.request.urlopen(req, timeout=6) as r:
                if r.status not in (200, 201):
                    return False
        except Exception:
            return False
        time.sleep(1.0)
        return True

    def connect(self):
        s = None
        last_err = None
        try:
            s = socket.create_connection((self.host, self.telnet_port), timeout=5)
        except OSError as e:
            last_err = e
            if self._enable_telnet_via_xwebd():
                log("设备 xwebd 在线但 Telnet 未开放，已通过 xwebd 开启 Telnet 服务并重连")
                try:
                    s = socket.create_connection((self.host, self.telnet_port), timeout=5)
                except OSError as e2:
                    last_err = e2
        if s is None:
            msg = "连接设备 Telnet %s:%d 失败: %s" % (self.host, self.telnet_port, last_err)
            if self._check_http():
                msg += (
                    "\n设备 xwebd (http://%s:%d) 可以访问，但 Telnet:%d 仍无法连接。"
                    "\n请在设备 Web 控制页确认 Telnet 服务已启用，或改用 USB ADB 安装。"
                    % (self.host, self.http_port, self.telnet_port)
                )
            else:
                msg += (
                    "\n同时无法访问设备 xwebd (http://%s:%d)。请检查："
                    "\n  1) 设备 IP 是否正确、电脑与设备是否在同一局域网（IP 可能已变化）；"
                    "\n  2) 设备是否已安装并运行 xwebd；首次安装（还没有 xwebd）必须使用 USB ADB 连接电脑。"
                    % (self.host, self.http_port)
                )
            raise RuntimeError(msg)
        s.settimeout(0.25)
        deadline = time.time() + 1.0
        while time.time() < deadline:
            try:
                b = s.recv(4096)
                if not b:
                    break
                if b"# " in b or b"$ " in b:
                    break
            except socket.timeout:
                break
            except Exception:
                break
        self.sock = s

    def _check_http(self):
        try:
            req = urllib.request.Request("http://%s:%d/" % (self.host, self.http_port))
            with urllib.request.urlopen(req, timeout=3) as r:
                return r.status < 500
        except Exception:
            try:
                urllib.request.urlopen("http://%s:%d/api/status" % (self.host, self.http_port), timeout=3)
                return True
            except urllib.error.HTTPError:
                return True
            except Exception:
                return False

    def run(self, cmd, timeout=25, strict=False):
        if not self.sock:
            self.connect()
        marker = "__INST_M%d__" % (int(time.time() * 1000) % 1000000)
        payload = ("%s; echo %s:$?\n" % (cmd, marker)).encode("utf-8", "replace")
        try:
            self.sock.sendall(payload)
        except OSError as e:
            if strict:
                raise ConnectionError("Telnet 发送失败（设备可能正在重启）: %s" % e)
            raise RuntimeError("Telnet 发送失败: %s" % e)
        buf = b""
        end = time.time() + timeout
        pat = re.compile(re.escape(marker) + r":(\d+)")
        m = None
        while time.time() < end:
            try:
                b = self.sock.recv(4096)
            except socket.timeout:
                continue
            except OSError:
                break
            if not b:
                break
            buf += b
            m = pat.search(buf.decode("utf-8", "replace"))
            if m:
                break
        out = buf.decode("utf-8", "replace")
        if not m:
            m = pat.search(out)
        if not m:
            if strict:
                raise ConnectionError("Telnet 连接中断（设备可能正在重启）")
            return 1, out
        return int(m.group(1)), out[:m.start()]

    def upload(self, local, remote, mode=755):
        if not remote.startswith(UPGRADE + "/"):
            raise RuntimeError("无线模式只支持上传到 %s 下: %s" % (UPGRADE, remote))
        if not self._check_http():
            raise RuntimeError("无法访问设备 xwebd (http://%s:%d)，请确认 xwebd 正在运行；首次安装请使用 USB ADB。"
                               % (self.host, self.http_port))
        rel = remote[len(UPGRADE) + 1:]
        tmp_rel = rel + ".new"
        rc, _ = self.run("mkdir -p %s" % shlex.quote(remote.rsplit("/", 1)[0]))
        if rc != 0:
            raise RuntimeError("创建远程目录失败: %s" % remote)
        data = local.read_bytes()
        req = urllib.request.Request(
            "http://%s:%d/api/upload" % (self.host, self.http_port),
            data=data,
            headers={
                "Content-Type": "application/octet-stream",
                "X-Filename": tmp_rel,
            },
            method="POST",
        )
        try:
            with urllib.request.urlopen(req, timeout=60) as r:
                if r.status not in (200, 201):
                    raise RuntimeError("HTTP %d" % r.status)
        except urllib.error.HTTPError as e:
            raise RuntimeError("上传失败 %s: HTTP %d %s" % (local.name, e.code, e.read()[:200]))
        except Exception as e:
            raise RuntimeError("上传失败 %s: %s" % (local.name, e))
        rc, out = self.run("chmod %s %s && mv -f %s %s" % (
            mode, shlex.quote(UPGRADE + "/" + tmp_rel),
            shlex.quote(UPGRADE + "/" + tmp_rel), shlex.quote(remote)))
        if rc != 0:
            raise RuntimeError("设置权限/替换文件失败: %s (%s)" % (remote, out[-200:]))

    def md5(self, remote):
        rc, out = self.run("md5sum %s 2>/dev/null" % shlex.quote(remote))
        if rc != 0:
            return None
        m = re.search(r"\b([0-9a-fA-F]{32})\b", out)
        return m.group(1).lower() if m else None

    def close(self):
        if self.sock:
            try:
                self.sock.close()
            except Exception:
                pass


PRE_SCRIPT = r'''#!/bin/sh
TS="$1"
BK="/var/upgrade/install_backup_$TS"
mkdir -p "$BK" 2>/dev/null
AVAIL=$(df -k /var/upgrade 2>/dev/null | awk 'NR==2{print $4}')
[ -n "$AVAIL" ] || AVAIL=0
for f in test.sh clock/xclock.conf menu_plugin_apply.sh; do
  [ -f "/var/upgrade/$f" ] && cp -f "/var/upgrade/$f" "$BK/" 2>/dev/null || true
done
if [ "$AVAIL" -gt 3500 ]; then
  for f in xwebd sair clock/xclock; do
    [ -f "/var/upgrade/$f" ] && cp -f "/var/upgrade/$f" "$BK/" 2>/dev/null || true
  done
  echo "backup=$BK full"
else
  echo "backup=$BK config_only"
fi
'''

POST_SCRIPT = r'''#!/bin/sh
TSH=/var/upgrade/test.sh
if [ ! -f "$TSH" ]; then
  printf '#!/bin/sh\n' > "$TSH"
fi
if ! grep -qF 'telnetd -p 23' "$TSH" 2>/dev/null; then
  printf '\n# Telnet 服务（远程调试 / 无线安装）\nif [ -x /bin/busybox ]; then busybox telnetd -p 23 -l /bin/sh; fi\n' >> "$TSH"
fi
if [ -x /usr/bin/usb.sh ] && ! grep -qF '/usr/bin/usb.sh ADD_FUNCTIONS' "$TSH" 2>/dev/null; then
  printf '\n# 保持 USB ADB 调试可用\n/usr/bin/usb.sh ADD_FUNCTIONS adb\n' >> "$TSH"
fi
if ! grep -qF 'saveprofile.txt /tmp/saveprofile.txt' "$TSH" 2>/dev/null; then
  printf '\n# DUI 授权 profile 复制\n[ -f /var/upgrade/saveprofile.txt ] && cp -f /var/upgrade/saveprofile.txt /tmp/saveprofile.txt\n' >> "$TSH"
fi
if ! grep -qF '/var/upgrade/xwebd' "$TSH" 2>/dev/null; then
  printf '\nif [ -x /var/upgrade/xwebd ]; then cd /var/upgrade && ./xwebd -d; fi\n' >> "$TSH"
fi
if ! grep -qF '/var/upgrade/boot_watchdog.sh' "$TSH" 2>/dev/null; then
  printf '\n/var/upgrade/boot_watchdog.sh\n' >> "$TSH"
fi
if ! grep -qF '/var/upgrade/eventlogd_init.sh' "$TSH" 2>/dev/null; then
  printf '\n# persistent critical-event logger\nif [ -x /var/upgrade/eventlogd_init.sh ]; then /var/upgrade/eventlogd_init.sh; fi\n' >> "$TSH"
fi
if ! grep -qF '/var/upgrade/clock/xclock_supervisor.sh' "$TSH" 2>/dev/null; then
  grep -vF '/var/upgrade/clock/xclock' "$TSH" > "$TSH.tmp" 2>/dev/null || true
  cat "$TSH.tmp" > "$TSH" 2>/dev/null || true
  rm -f "$TSH.tmp"
  printf '\n# xclock standby clock (supervised)\nif [ -x /var/upgrade/clock/xclock_supervisor.sh ]; then (cd /var/upgrade/clock && ./xclock_supervisor.sh </dev/null >/dev/null 2>&1 &); elif [ -x /var/upgrade/clock/xclock ]; then (cd /var/upgrade/clock && ./xclock -d </dev/null >> /var/upgrade/clock/clock.log 2>&1 &); fi\n' >> "$TSH"
fi
if [ -x /var/upgrade/menu_plugin_apply.sh ]; then
  if ! grep -qF 'menu_plugin_apply.sh' "$TSH" 2>/dev/null; then
    printf '\n/var/upgrade/menu_plugin_apply.sh\n' >> "$TSH"
  fi
fi
if ! grep -qF '/var/upgrade/memwatch.sh' "$TSH" 2>/dev/null; then
  printf '\n# lightweight memory / launcher monitor\nif [ -x /var/upgrade/memwatch.sh ]; then /var/upgrade/memwatch.sh </dev/null >/dev/null 2>&1 & fi\n' >> "$TSH"
fi
if [ -x /var/upgrade/say_hi_mute.sh ]; then
  if ! grep -qF '/var/upgrade/say_hi_mute.sh' "$TSH" 2>/dev/null; then
    printf '\n# mute native say_hi wake prompt; cloud wake reply via sair\n/var/upgrade/say_hi_mute.sh\n' >> "$TSH"
  fi
  /var/upgrade/say_hi_mute.sh >/dev/null 2>&1
fi
chmod 755 "$TSH" 2>/dev/null || true
# 预置与 143 验证版本一致的默认配置（仅缺失时创建，不覆盖用户已有设置）
[ -f /var/upgrade/xwplug_eyes.conf ] || printf 'style=oled\n' > /var/upgrade/xwplug_eyes.conf
[ -f /var/upgrade/xwplug_lights.conf ] || printf 'backlight_value=360\nbacklight_enable=1\n' > /var/upgrade/xwplug_lights.conf
[ -f /var/upgrade/xwplug_battery.conf ] || printf 'full_prompt_enable=1\nfull_notified=0\nlast_low_ts=0\n' > /var/upgrade/xwplug_battery.conf
if [ ! -f /var/upgrade/xwebd_persist.conf ]; then
  printf 'usb_lun=0\ntelnet=1\nled=1\nprecache=1\ncustom_ws_url=\ngithub_proxy_mode=direct\ngithub_proxy_custom=\n' > /var/upgrade/xwebd_persist.conf
fi
# 首次安装直接预置菜单插件确认标记，让新设备刷完即与 143 一样显示改造后的菜单入口
if [ -x /var/upgrade/menu_plugin_apply.sh ]; then
  touch /var/upgrade/menu_plugin2_clock.ok /var/upgrade/menu_plugin2_assistant.ok /var/upgrade/menu_plugin3_show.ok /var/upgrade/menu_plugin3_style.ok
  rm -f /var/upgrade/menu_plugin2.disabled /var/upgrade/menu_plugin3.disabled /var/upgrade/menu_plugin2.try /var/upgrade/menu_plugin3.try
fi
for f in /var/upgrade/xwebd /var/upgrade/sair /var/upgrade/clock/xclock /var/upgrade/clock/xclock_supervisor.sh /var/upgrade/eventlogd /var/upgrade/eventlogd_init.sh /var/upgrade/wakecfg /var/upgrade/boot_watchdog.sh /var/upgrade/watchdog_guard.sh /var/upgrade/memwatch.sh /var/upgrade/menu_plugin_apply.sh /var/upgrade/dui_auth_patch.sh; do
  [ -f "$f" ] && chmod 755 "$f" 2>/dev/null || true
done
# 唱歌：本地兼容目录（无 HAOS 放 MP3）+ HA 单曲下载缓存目录
mkdir -p /var/upgrade/music /var/upgrade/music_cache 2>/dev/null || true
echo "test_sh_ok"
'''


# DUI ASR 兼容补丁：旧固件原厂 /usr/lib/libsair_asr.so 的授权检查会失败，
# 现场复制并按 4 字节 NOP 补丁生成 /var/upgrade/libsair_asr.so（不随仓库分发厂商库）。
ASR_PATCH_SCRIPT = r'''#!/bin/sh
STOCK=/usr/lib/libsair_asr.so
DST=/var/upgrade/libsair_asr.so
TSH=/var/upgrade/test.sh
if [ -f "$STOCK" ]; then
  H=$(dd if="$STOCK" bs=1 skip=8816 count=4 2>/dev/null | md5sum | awk '{print $1}')
  if [ "$H" = "8eb8bd958345bd33bb8b4b0d5a5a9d8d" ]; then
    cp -f "$STOCK" "$DST" || { echo "asr_copy_failed"; exit 1; }
    chmod 755 "$DST"
    printf '\000\000\240\341' | dd of="$DST" bs=1 seek=8816 conv=notrunc 2>/dev/null || { echo "asr_patch_failed"; exit 1; }
    echo "asr_patched:$(md5sum "$DST" | awk '{print $1}')"
  else
    echo "asr_lib_pattern_mismatch:$H"
  fi
else
  echo "asr_stock_lib_missing"
fi
if [ -f "$TSH" ] && ! grep -qF 'saveprofile.txt /tmp/saveprofile.txt' "$TSH" 2>/dev/null; then
  printf '\n# DUI auth profile copy\n[ -f /var/upgrade/saveprofile.txt ] && cp -f /var/upgrade/saveprofile.txt /tmp/saveprofile.txt\n' >> "$TSH"
  chmod 755 "$TSH" 2>/dev/null || true
fi
[ -f /var/upgrade/saveprofile.txt ] && cp -f /var/upgrade/saveprofile.txt /tmp/saveprofile.txt 2>/dev/null || true
# 缺失的默认配置与菜单确认标记（已有配置不覆盖）
[ -f /var/upgrade/xwplug_eyes.conf ] || printf 'style=oled\n' > /var/upgrade/xwplug_eyes.conf
[ -f /var/upgrade/xwplug_lights.conf ] || printf 'backlight_value=360\nbacklight_enable=1\n' > /var/upgrade/xwplug_lights.conf
[ -f /var/upgrade/xwplug_battery.conf ] || printf 'full_prompt_enable=1\nfull_notified=0\nlast_low_ts=0\n' > /var/upgrade/xwplug_battery.conf
if [ ! -f /var/upgrade/xwebd_persist.conf ]; then
  printf 'usb_lun=0\ntelnet=1\nled=1\nprecache=1\ncustom_ws_url=\ngithub_proxy_mode=direct\ngithub_proxy_custom=\n' > /var/upgrade/xwebd_persist.conf
fi
if [ -x /var/upgrade/menu_plugin_apply.sh ]; then
  touch /var/upgrade/menu_plugin2_clock.ok /var/upgrade/menu_plugin2_assistant.ok /var/upgrade/menu_plugin3_show.ok /var/upgrade/menu_plugin3_style.ok
  rm -f /var/upgrade/menu_plugin2.disabled /var/upgrade/menu_plugin3.disabled /var/upgrade/menu_plugin2.try /var/upgrade/menu_plugin3.try
fi
exit 0
'''


def find_running_adb():
    """Windows 下如果 adb server 已在运行，从进程路径定位 adb.exe（无需加入 PATH）"""
    if os.name != "nt":
        return None
    try:
        r = subprocess.run(
            ["powershell", "-NoProfile", "-Command",
             "(Get-Process adb -ErrorAction SilentlyContinue | Where-Object { $_.Path } | Select-Object -First 1).Path"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=12)
        for line in r.stdout.decode("utf-8", "replace").splitlines():
            line = line.strip().strip('"')
            if line and os.path.isfile(line):
                return line
    except Exception:
        pass
    try:
        r = subprocess.run(["wmic", "process", "where", "name='adb.exe'", "get", "ExecutablePath", "/value"],
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=12)
        for line in r.stdout.decode("utf-8", "replace").splitlines():
            if line.lower().startswith("executablepath="):
                p = line.split("=", 1)[1].strip()
                if p and os.path.isfile(p):
                    return p
    except Exception:
        pass
    return None


def find_adb(arg):
    candidates = []
    if arg:
        candidates.append(arg)
    # 优先使用仓库自带的 platform-tools（Windows 一键安装无需另装 ADB）
    candidates += [
        str(ROOT / "platform-tools" / "adb.exe"),
        str(ROOT / "platform-tools" / "adb"),
        str(ROOT.parent / "platform-tools" / "adb.exe"),
        str(ROOT.parent / "platform-tools" / "adb"),
    ]
    candidates += ["adb", "adb.exe"]
    la = os.environ.get("LOCALAPPDATA", "")
    if la:
        candidates.append(str(Path(la) / "Android" / "Sdk" / "platform-tools" / "adb.exe"))
    up = os.environ.get("USERPROFILE", "")
    if up:
        candidates.append(str(Path(up) / "platform-tools" / "adb.exe"))
    for c in candidates:
        if not c:
            continue
        if os.path.isfile(c):
            return c
        for d in os.environ.get("PATH", "").split(os.pathsep):
            d = d.strip().strip('"')
            if not d:
                continue
            for name in (c, c + ".exe"):
                cand = os.path.join(d, name)
                if os.path.isfile(cand):
                    return cand
    # 如果 adb server 已在运行（例如从其他目录启动的 adb），直接从进程定位
    return find_running_adb()


def adb_first_device(adb):
    try:
        r = subprocess.run([adb, "devices"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=10)
    except Exception:
        return None
    out = r.stdout.decode("utf-8", "replace")
    for line in out.splitlines()[1:]:
        parts = line.strip().split()
        if len(parts) >= 2 and parts[1] == "device":
            return parts[0]
    return None


def adb_wlan_ip(adb, serial=None):
    """通过 ADB 读取设备 wlan0 的局域网 IPv4；未联网时返回 None。"""
    base = [adb] + (["-s", serial] if serial else [])
    for cmd in ("ip -4 addr show wlan0 2>/dev/null", "ifconfig wlan0 2>/dev/null"):
        try:
            r = subprocess.run(base + ["shell", cmd], stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=10)
        except Exception:
            continue
        out = (r.stdout + r.stderr).decode("utf-8", "replace")
        m = re.search(r"inet (?:addr:)?(\d{1,3}(?:\.\d{1,3}){3})", out)
        if m and not m.group(1).startswith("127."):
            return m.group(1)
    return None


def log_adb_help():
    log("ADB 排查：Windows 已内置 platform-tools 31.0.3（兼容 Win7），请确认 platform-tools 目录完整；换支持数据传输的 USB 线并优先 USB 2.0 口；执行 adb kill-server && adb start-server && adb devices；旧固件先通过官方途径升级固件。")
    log("若设备固件未默认开启 ADB，可在设备 shell 执行 /usr/bin/usb.sh ADD_FUNCTIONS adb（或 mass_adb），或写入 /var/upgrade/test.sh 后重启，再确认 adbd 与 /sys/class/android_usb/android0/functions 包含 adb。")


def upload_file(tr, local, remote, mode=755, dry=False, quiet=False):
    if not local.exists():
        if not quiet:
            log("跳过（文件不存在）: %s" % local.relative_to(ROOT))
        return False
    lmd5 = md5_file(local)
    if not dry:
        rmd5 = tr.md5(remote)
        if rmd5 == lmd5:
            if not quiet:
                log("已是最新，跳过: %s" % remote)
            return True
    if dry:
        if not quiet:
            log("将上传: %s -> %s (mode %s)" % (local.relative_to(ROOT), remote, mode))
        return True
    tr.upload(local, remote, mode)
    if not quiet:
        log("已上传: %s -> %s" % (local.relative_to(ROOT), remote))
    return True


def main():
    ap = argparse.ArgumentParser(description="小智·智伴一键安装/更新脚本")
    ap.add_argument("--host", help="设备 IP（无线模式，需要设备已运行 xwebd；不填则优先使用 ADB）")
    ap.add_argument("--adb", help="adb 可执行文件路径（默认从 PATH 查找）")
    ap.add_argument("--telnet-port", type=int, default=23)
    ap.add_argument("--http-port", type=int, default=8080)
    ap.add_argument("--no-reboot", action="store_true", help="安装完成后不自动重启")
    ap.add_argument("--enable-wxbridge", action="store_true",
                    help="部署/启用自定义 mqtt_handle 外壳（默认关闭；该外壳曾触发 mqtt_handle 看门狗重启）")
    ap.add_argument("--no-menu", action="store_true", help="不安装 launcher 菜单插件")
    ap.add_argument("--no-backup", action="store_true", help="跳过安装前备份")
    ap.add_argument("--dry-run", action="store_true", help="只显示将执行的操作，不修改设备")
    ap.add_argument("--no-open", action="store_true", help="安装/重启完成后不自动打开 Web 控制页面")
    args = ap.parse_args()

    # 检查安装包文件
    required = [
        ROOT / "device" / "xwebd" / "prebuilt" / "xwebd",
        ROOT / "device" / "assistant" / "prebuilt" / "sair",
        ROOT / "device" / "xclock" / "prebuilt" / "xclock",
        ROOT / "device" / "xclock" / "xclock.conf",
        ROOT / "device" / "xclock" / "web" / "index.html",
    ]
    missing = [str(p) for p in required if not p.exists()]
    if missing:
        print("安装包不完整，缺少文件：")
        for m in missing:
            print("  " + m)
        print("请从仓库根目录或解压后的 xiaozhi-zhiban-contrib 目录运行本脚本。")
        return 2

    host = args.host
    transport = None
    serial = None
    adb = None
    device_ip = None
    if host:
        try:
            transport = NetworkTransport(host, args.telnet_port, args.http_port)
            log("使用无线模式: %s (Telnet:%d, xwebd:%d)" % (host, args.telnet_port, args.http_port))
        except Exception as e:
            log("无线连接失败: %s" % e)
            return 1
    else:
        adb = find_adb(args.adb)
        if adb:
            serial = adb_first_device(adb)
        if adb and serial:
            transport = AdbTransport(adb, serial)
            log("使用 ADB 模式: %s" % adb)
            device_ip = adb_wlan_ip(adb, serial)
        else:
            if adb:
                try:
                    r = subprocess.run([adb, "devices"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=10)
                    lines = r.stdout.decode("utf-8", "replace").strip().splitlines()
                    states = []
                    for line in lines[1:]:
                        parts = line.strip().split()
                        if len(parts) >= 2:
                            states.append(parts[1])
                    devout = "online=%d states=%s" % (sum(1 for s in states if s == "device"), ",".join(states) or "none")
                except Exception as e:
                    devout = type(e).__name__
                log("已找到 adb: %s，但未检测到在线设备（%s）" % (adb, devout[:120]))
            else:
                log("未找到 adb（请确认仓库 platform-tools 目录完整，或使用 --adb 指定 adb.exe 路径）")
            log_adb_help()
            if not sys.stdin.isatty():
                log("未找到 ADB 设备；请连接 USB 或使用 --host <设备IP>")
                return 1
            try:
                host = input("未找到 ADB 设备。请输入设备 IP 进行无线安装（直接回车退出）: ").strip()
            except EOFError:
                host = ""
            if not host:
                log("已取消。首次安装请先安装 ADB 并连接设备 USB。")
                return 1
            try:
                transport = NetworkTransport(host, args.telnet_port, args.http_port)
                log("使用无线模式: %s" % host)
            except Exception as e:
                log("无线连接失败: %s" % e)
                return 1

    ts = datetime.now().strftime("%Y%m%d-%H%M%S")
    # 目录准备
    dirs = [
        UPGRADE,
        UPGRADE + "/clock",
        UPGRADE + "/clock/web",
        UPGRADE + "/clock/previews",
        UPGRADE + "/menu_plugin",
        UPGRADE + "/plugins",
        UPGRADE + "/eyes",
        UPGRADE + "/wxbridge",
    ]
    for d in dirs:
        if not args.dry_run:
            rc, out = transport.run("mkdir -p %s" % shlex.quote(d))
            if rc != 0:
                log("创建目录失败 %s: %s" % (d, out[-200:]))
                return 1

    # 备份
    if not args.no_backup:
        tmp = ROOT / ".install_pre.sh"
        try:
            write_text_lf(tmp, PRE_SCRIPT)
            if args.dry_run:
                log("将执行备份（预脚本 -> /var/upgrade/install_backup_%s）" % ts)
            else:
                transport.upload(tmp, UPGRADE + "/.install_pre.sh", 755)
                rc, out = transport.run("sh /var/upgrade/.install_pre.sh %s" % ts)
                transport.run("rm -f /var/upgrade/.install_pre.sh")
                log("备份完成: %s" % (out.strip().splitlines()[-1] if out.strip() else "ok"))
        finally:
            try:
                tmp.unlink()
            except OSError:
                pass

    # 1. xwebd + watchdog
    upload_file(transport, ROOT / "device" / "xwebd" / "prebuilt" / "xwebd",
                UPGRADE + "/xwebd", 755, args.dry_run)
    for script in ("boot_watchdog.sh", "watchdog_guard.sh", "restore_stock.sh"):
        p = ROOT / "device" / "xwebd" / "scripts" / script
        if p.exists():
            upload_file(transport, p, UPGRADE + "/" + script, 755, args.dry_run)
    # 1b. persistent critical-event logger + memory monitor (protect smart_player/launcher)
    upload_file(transport, ROOT / "device" / "bootlog" / "prebuilt" / "eventlogd",
                UPGRADE + "/eventlogd", 755, args.dry_run)
    upload_file(transport, ROOT / "device" / "bootlog" / "eventlogd_init.sh",
                UPGRADE + "/eventlogd_init.sh", 755, args.dry_run)
    upload_file(transport, ROOT / "device" / "bootlog" / "memwatch.sh",
                UPGRADE + "/memwatch.sh", 755, args.dry_run)
    # 1c. built-in xwebd plugins + wakecfg plugin (fresh install must include them)
    builtin_dir = ROOT / "plugins" / "builtin"
    if builtin_dir.is_dir():
        for p in sorted(builtin_dir.glob("xwplug-*")):
            upload_file(transport, p, UPGRADE + "/plugins/" + p.name, 755, args.dry_run)
        for p in sorted(builtin_dir.glob("*.json")):
            upload_file(transport, p, UPGRADE + "/plugins/" + p.name, 644, args.dry_run)
    wk_plugin = ROOT / "plugins" / "wakecfg" / "xwplug-wakecfg"
    if wk_plugin.exists():
        upload_file(transport, wk_plugin, UPGRADE + "/plugins/xwplug-wakecfg", 755, args.dry_run)
    wk_meta = ROOT / "plugins" / "wakecfg" / "manifest.json"
    if wk_meta.exists():
        upload_file(transport, wk_meta, UPGRADE + "/plugins/wakecfg.json", 644, args.dry_run, quiet=True)
    # 1d. eyes plugin + all built-in eye style packs (karen / oled)
    eyes_bin = ROOT / "plugins" / "eyes-karen" / "xwplug-eyes"
    if not eyes_bin.exists():
        eyes_bin = ROOT / "plugins" / "eyes-oled" / "xwplug-eyes"
    if eyes_bin.exists():
        upload_file(transport, eyes_bin, UPGRADE + "/plugins/xwplug-eyes", 755, args.dry_run)
    for eye_dir in ("eyes-karen", "eyes-oled"):
        pdir = ROOT / "plugins" / eye_dir
        mf_path = pdir / "manifest.json"
        if not mf_path.exists():
            continue
        upload_file(transport, mf_path, UPGRADE + "/plugins/" + eye_dir + ".json", 644, args.dry_run, quiet=True)
        try:
            mf = json.loads(mf_path.read_text(encoding="utf-8"))
        except Exception as e:
            log("读取表情包清单失败 %s: %s" % (mf_path, e))
            continue
        styles = mf.get("styles") or []
        if not styles and mf.get("files"):
            styles = [{"id": mf.get("style_id") or eye_dir, "files": mf.get("files", [])}]
        for st in styles:
            sid = st.get("id") or mf.get("style_id")
            files = st.get("files") or []
            if not sid or not files:
                continue
            targets = []
            for f in files:
                rel_src = f.get("path", "")
                target = f.get("target") or os.path.basename(rel_src)
                src = pdir / rel_src
                if not src.exists():
                    log("跳过缺失表情包文件: %s" % src)
                    continue
                upload_file(transport, src, UPGRADE + "/eyes/" + sid + "/" + target,
                            644, args.dry_run, quiet=True)
                targets.append(target)
            list_text = "\n".join(targets) + ("\n" if targets else "")
            tmp_list = None
            try:
                fd, tmp_list = tempfile.mkstemp(prefix=".eyes_", suffix=".list", dir=str(ROOT))
                with os.fdopen(fd, "w", encoding="utf-8", newline="\n") as lf:
                    lf.write(list_text)
                upload_file(transport, Path(tmp_list), UPGRADE + "/eyes/" + sid + "/files.list",
                            644, args.dry_run, quiet=True)
            finally:
                if tmp_list:
                    try:
                        os.unlink(tmp_list)
                    except OSError:
                        pass
            log("%s表情包: %s (%d 个文件)" % ("将内置" if args.dry_run else "已内置", sid, len(targets)))

    # 2. sair + resource
    upload_file(transport, ROOT / "device" / "assistant" / "prebuilt" / "sair",
                UPGRADE + "/sair", 755, args.dry_run)
    # 2a. optional DUI device profile (needed by old firmware auth path)
    saveprofile_path = next((p for p in SAVEPROFILE_CANDIDATES if p.exists()), None)
    if saveprofile_path is not None:
        upload_file(transport, saveprofile_path, UPGRADE + "/saveprofile.txt", 644, args.dry_run)
    else:
        log("未发现本地 saveprofile.txt（可选；旧固件 DUI 授权需要，放到安装包根目录即可自动上传）")
    # 2b. DUI libsair_asr compatibility patch (old firmware auth check workaround)
    tmp_asr = ROOT / ".install_asr_patch.sh"
    try:
        write_text_lf(tmp_asr, ASR_PATCH_SCRIPT)
        if args.dry_run:
            log("将应用 DUI libsair_asr.so 兼容补丁 -> /var/upgrade/libsair_asr.so")
        else:
            transport.upload(tmp_asr, UPGRADE + "/.install_asr_patch.sh", 755)
            rc, out = transport.run("sh /var/upgrade/.install_asr_patch.sh")
            transport.run("rm -f /var/upgrade/.install_asr_patch.sh")
            tail = out.strip().splitlines()[-1] if out.strip() else ("rc=%d" % rc)
            log("DUI 兼容补丁: %s" % tail)
    finally:
        try:
            tmp_asr.unlink()
        except OSError:
            pass
    dui_helper = ROOT / "device" / "assistant" / "dui_auth_patch.sh"
    if dui_helper.exists():
        upload_file(transport, dui_helper, UPGRADE + "/dui_auth_patch.sh", 755, args.dry_run)
    mp3 = ROOT / "device" / "assistant" / "resources" / "use_limit_exhausted.mp3"
    if mp3.exists():
        upload_file(transport, mp3, UPGRADE + "/use_limit_exhausted.mp3", 644, args.dry_run)
    say_hi_sh = ROOT / "device" / "assistant" / "say_hi_mute.sh"
    if say_hi_sh.exists():
        upload_file(transport, say_hi_sh, UPGRADE + "/say_hi_mute.sh", 755, args.dry_run)
    silent_hi = ROOT / "device" / "assistant" / "resources" / "silent_hi.wav"
    if silent_hi.exists():
        upload_file(transport, silent_hi, UPGRADE + "/silent_hi.wav", 644, args.dry_run)
    greet_dir = ROOT / "device" / "assistant" / "resources" / "greeting_variants"
    if greet_dir.is_dir():
        for i in range(5):
            gp = greet_dir / ("greeting_%d.bin" % i)
            if gp.exists():
                upload_file(transport, gp, UPGRADE + "/greeting_cache_%d.bin" % i, 644, args.dry_run)

    # 2b. battery voice reminders (low battery / full charge)
    batt_dir = ROOT / "device" / "battery_reminder"
    bp = batt_dir / "prebuilt" / "batt_prompt"
    if bp.exists():
        upload_file(transport, bp, UPGRADE + "/batt_prompt", 755, args.dry_run)
    for mp3_name in ("battery_low.mp3", "battery_full.mp3"):
        wp = batt_dir / mp3_name
        if wp.exists():
            upload_file(transport, wp, UPGRADE + "/" + mp3_name, 644, args.dry_run)
    chime_mp3 = ROOT / "device" / "alarm_reminder" / "alarm_chime.mp3"
    if chime_mp3.exists():
        upload_file(transport, chime_mp3, UPGRADE + "/alarm_chime.mp3", 644, args.dry_run)
    for voice_name in ("alarm_voice_alarm.mp3", "alarm_voice_countdown.mp3",
                       "alarm_voice_reminder.mp3", "alarm_voice_annual.mp3"):
        vp = ROOT / "device" / "alarm_reminder" / voice_name
        if vp.exists():
            upload_file(transport, vp, UPGRADE + "/" + voice_name, 644, args.dry_run)

    # 3. wakecfg
    wk = ROOT / "device" / "wakecfg" / "prebuilt" / "wakecfg"
    if wk.exists():
        upload_file(transport, wk, UPGRADE + "/wakecfg", 755, args.dry_run)

    # 4. xclock
    upload_file(transport, ROOT / "device" / "xclock" / "prebuilt" / "xclock",
                UPGRADE + "/clock/xclock", 755, args.dry_run)
    upload_file(transport, ROOT / "device" / "xclock" / "xclock_supervisor.sh",
                UPGRADE + "/clock/xclock_supervisor.sh", 755, args.dry_run)
    xclock_meta = ROOT / "plugins" / "xclock" / "manifest.json"
    if xclock_meta.exists():
        upload_file(transport, xclock_meta, UPGRADE + "/plugins/xclock.json", 644, args.dry_run, quiet=True)
    # 4b. local wechat bridge (keeps original wechat.so UI, replaces dead vendor cloud)
    # 注意：自定义 mqtt_handle 外壳曾触发 mqtt_handle 看门狗超时重启，默认不再自动安装。
    wxh = ROOT / "device" / "wxbridge" / "prebuilt" / "mqtt_handle"
    wxs = ROOT / "device" / "wxbridge" / "prebuilt" / "mqtt_handle_supervisor"
    if not getattr(args, "enable_wxbridge", False):
        log("跳过 wxbridge 自定义 mqtt_handle（默认关闭；需要时加 --enable-wxbridge）")
    elif wxh.exists():
        if wxs.exists():
            upload_file(transport, wxs, UPGRADE + "/mqtt_handle", 755, args.dry_run)
            upload_file(transport, wxh, UPGRADE + "/mqtt_handle.bin", 755, args.dry_run)
        else:
            upload_file(transport, wxh, UPGRADE + "/mqtt_handle", 755, args.dry_run)
        wxi = ROOT / "device" / "wxbridge" / "index.html"
        if wxi.exists():
            upload_file(transport, wxi, UPGRADE + "/wxbridge/index.html", 644, args.dry_run)
        if not args.dry_run:
            transport.run("touch /var/upgrade/wxbridge.enabled")
            log("已启用本地微聊 wxbridge")
    conf_remote = UPGRADE + "/clock/xclock.conf"
    conf_local = ROOT / "device" / "xclock" / "xclock.conf"
    if args.dry_run:
        log("检查配置: %s（不存在才写入默认配置）" % conf_remote)
    elif transport.md5(conf_remote) is None:
        transport.upload(conf_local, conf_remote, 644)
        log("已写入默认配置: %s" % conf_remote)
    else:
        log("保留现有配置: %s" % conf_remote)
    web_index = ROOT / "device" / "xclock" / "web" / "index.html"
    upload_file(transport, web_index, UPGRADE + "/clock/web/index.html", 644, args.dry_run)
    pv_dir = ROOT / "device" / "xclock" / "web" / "previews"
    if pv_dir.is_dir():
        for p in sorted(pv_dir.glob("*.png")):
            upload_file(transport, p, UPGRADE + "/clock/previews/" + p.name, 644, args.dry_run)

    # 5. menu plugins
    menu_root = ROOT / "device" / "menu_plugin"
    menu_enabled = (not args.no_menu) and menu_root.is_dir()
    if menu_enabled:
        pre = menu_root / "prebuilt"
        for p in sorted(pre.glob("*.so")) if pre.is_dir() else []:
            upload_file(transport, p, UPGRADE + "/menu_plugin/" + p.name, 755, args.dry_run)
        for name in ("launcher_zh_CN.alarm.str", "launcher_zh_CN.alarm.stage3.str"):
            p = pre / name
            if p.exists():
                upload_file(transport, p, UPGRADE + "/menu_plugin/" + name, 644, args.dry_run)
        apply_sh = menu_root / "menu_plugin_apply.sh"
        if apply_sh.exists():
            upload_file(transport, apply_sh, UPGRADE + "/menu_plugin_apply.sh", 755, args.dry_run)
    elif args.no_menu:
        log("已跳过 launcher 菜单插件（--no-menu）")

    # 6. 修补 test.sh 启动项
    tmp_post = ROOT / ".install_post.sh"
    try:
        write_text_lf(tmp_post, POST_SCRIPT)
        if args.dry_run:
            log("将修补 /var/upgrade/test.sh 启动项（telnetd / USB ADB / xwebd / boot_watchdog / xclock / menu_plugin_apply）")
        else:
            transport.upload(tmp_post, UPGRADE + "/.install_post.sh", 755)
            rc, out = transport.run("sh /var/upgrade/.install_post.sh")
            transport.run("rm -f /var/upgrade/.install_post.sh")
            if rc != 0:
                log("修补 test.sh 失败: %s" % out[-300:])
                return 1
            log("启动项已检查/补齐")
    finally:
        try:
            tmp_post.unlink()
        except OSError:
            pass

    if args.dry_run:
        stop_adb_server(adb)
        log("dry-run 完成，未修改设备。")
        return 0

    web_host = host or device_ip
    if web_host:
        log("安装完成。设备管理: http://%s:%d/  待机时钟: http://%s:8090/" % (
            web_host, args.http_port, web_host))
    else:
        log("安装完成，但暂未读取到设备 WiFi IP。请确认设备已连接 WiFi 且与电脑同一局域网，再用设备当前 IP 访问 http://<设备IP>:%d/ 与 http://<设备IP>:8090/。" % args.http_port)
    if isinstance(transport, AdbTransport):
        log("USB 直连访问：%s forward tcp:%d tcp:%d 后打开 http://127.0.0.1:%d/（待机时钟同理转发 tcp:8090）。" % (
            os.path.basename(adb), args.http_port, args.http_port, args.http_port))
    if menu_enabled:
        log("提示：首次安装菜单插件后，请依次点击 时钟、AI助手、待机、风格 确认一次，否则下次启动会自动回滚。")
    if args.no_reboot:
        log("已指定 --no-reboot，请手动重启设备使新文件生效。")
    else:
        log("设备即将重启使安装生效...")
        try:
            transport.run("sync", timeout=10)
        except Exception:
            pass
        try:
            transport.run("reboot", timeout=3)
        except Exception:
            pass
        log("已发送重启命令，请等待设备重启。")
    if isinstance(transport, NetworkTransport):
        transport.close()

    # 刷机/安装完成后自动打开 Web 控制页面
    if not args.no_open:
        wait_reboot = not args.no_reboot
        if web_host:
            auto_open_control_page(web_host, args.http_port, no_open=args.no_open, wait_reboot=wait_reboot)
        elif adb and isinstance(transport, AdbTransport):
            log("未读取到设备 WiFi IP，等待设备重启后尝试通过 USB ADB 转发打开 Web 控制页面...")
            ok = adb_forward_web_open(
                adb, serial, args.http_port,
                timeout=(120 if wait_reboot else 15),
                delay=(4.0 if wait_reboot else 0.0))
            local_url = "http://127.0.0.1:%d/" % args.http_port
            if ok:
                if _open_url_in_browser(local_url):
                    log("已自动打开 Web 控制页面: %s" % local_url)
                else:
                    log("请打开 Web 控制页面: %s" % local_url)
            else:
                log("未能自动打开 Web 控制页面，请稍后手动执行 adb forward tcp:%d tcp:%d 后访问 %s" % (
                    args.http_port, args.http_port, local_url))
        else:
            log("未获取到设备 IP，无法自动打开 Web 控制页面；请联网后手动访问 http://<设备IP>:%d/" % args.http_port)
    stop_adb_server(adb)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print("\n已取消。")
        sys.exit(130)
    except Exception as e:
        print("[install] 安装失败: %s" % e)
        sys.exit(1)
