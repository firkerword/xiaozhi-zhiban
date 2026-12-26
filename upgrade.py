#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""小智·智伴无线一键热升级脚本

只升级仓库中变更的组件（按 MD5 跳过相同文件），无需电脑刷机；xclock/sair/xwebd 热更新，launcher 更新后下次重启生效：
  xclock（二进制 + web 页面/预览图）
  launcher（replacement launcher，替换后下次重启生效）
  sair（上传 sair_new 后热更新，PID 不变）
  xwebd（最后替换并自动重启，插件自动拉起）
以及可选的小型资源（wakecfg、电量提示音、时长限制提示音）。

日常设备端也可直接在 Web 控制台「系统 → 检查更新 / 更新全部」或 :8090「时钟内核更新」完成同样的在线更新。

用法：
  python upgrade.py --host 192.168.1.143
  python upgrade.py 192.168.1.143
  python upgrade.py --host 192.168.1.143 --dry-run   # 只检查会更新哪些文件
  python upgrade.py --host 192.168.1.143 --force     # 忽略 MD5 强制重传

首次安装（设备还没有 xwebd）请仍使用 install.py；本脚本用于已安装设备的日常升级。
"""

import argparse
import hashlib
import json
import os
import shlex
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

from install import (NetworkTransport, md5_file, ROOT, UPGRADE,
                     auto_open_control_page, ASR_PATCH_SCRIPT, SAVEPROFILE_CANDIDATES,
                     POST_SCRIPT)

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass


def log(msg):
    print("[upgrade] " + msg, flush=True)


def http_json(host, port, method, path, obj=None, timeout=8):
    data = None
    headers = {}
    if obj is not None:
        data = json.dumps(obj).encode("utf-8")
        headers["Content-Type"] = "application/json"
        headers["Content-Length"] = str(len(data))
    req = urllib.request.Request(
        "http://%s:%d%s" % (host, port, path),
        data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            raw = r.read().decode("utf-8", "replace")
            return json.loads(raw) if raw else {}
    except urllib.error.HTTPError as e:
        try:
            body = e.read().decode("utf-8", "replace")
            return json.loads(body)
        except Exception:
            return {"ok": False, "error": "HTTP %d" % e.code}


def http_upload(host, port, local_path, remote_rel):
    data = Path(local_path).read_bytes()
    req = urllib.request.Request(
        "http://%s:%d/api/upload" % (host, port),
        data=data, method="POST",
        headers={
            "Content-Type": "application/octet-stream",
            "X-Filename": remote_rel,
            "Content-Length": str(len(data)),
        })
    try:
        with urllib.request.urlopen(req, timeout=90) as r:
            if r.status not in (200, 201):
                raise RuntimeError("HTTP %d" % r.status)
    except urllib.error.HTTPError as e:
        raise RuntimeError("上传失败 %s: HTTP %d %s" % (
            Path(local_path).name, e.code, e.read()[:200]))
    except Exception as e:
        raise RuntimeError("上传失败 %s: %s" % (Path(local_path).name, e))


def wait_until(fn, timeout, interval=0.5):
    end = time.time() + timeout
    last = None
    while time.time() < end:
        try:
            last = fn()
            if last:
                return True, last
        except Exception as e:
            last = str(e)
        time.sleep(interval)
    return False, last


def assistant_state(host, port):
    d = http_json(host, port, "GET", "/api/assistant/status")
    return d


def stop_xwebd_and_wait(tr, timeout=6.0):
    """停止 xwebd 并等待端口释放，避免旧进程尚未退出时新进程绑定 8080 失败。"""
    tr.run("kill $(pidof xwebd) 2>/dev/null; true")
    deadline = time.time() + timeout
    while time.time() < deadline:
        rc, out = tr.run("pidof xwebd", timeout=5)
        if rc != 0 or not out.strip():
            return
        time.sleep(0.4)
    tr.run("kill -9 $(pidof xwebd) 2>/dev/null; true")
    time.sleep(0.5)


def main():
    ap = argparse.ArgumentParser(description="小智·智伴无线一键热升级（无需重启）")
    ap.add_argument("host_pos", nargs="?", help="设备 IP")
    ap.add_argument("--host", dest="host_opt", help="设备 IP")
    ap.add_argument("--telnet-port", type=int, default=23)
    ap.add_argument("--http-port", type=int, default=8080)
    ap.add_argument("--clock-port", type=int, default=8090)
    ap.add_argument("--dry-run", action="store_true", help="只检查/对比 MD5，不修改设备")
    ap.add_argument("--force", action="store_true", help="忽略 MD5，强制重传所有组件")
    ap.add_argument("--enable-wxbridge", action="store_true",
                    help="部署/启用自定义 mqtt_handle 外壳（默认关闭；该外壳曾触发 mqtt_handle 看门狗重启）")
    ap.add_argument("--no-open", action="store_true", help="升级完成后不自动打开 Web 控制页面")
    args = ap.parse_args()

    host = (args.host_opt or args.host_pos or "").strip()
    if not host:
        host = os.environ.get("XIAOZHI_HOST", "").strip()
    if not host and sys.stdin.isatty():
        try:
            host = input("请输入设备 IP（直接回车退出）: ").strip()
        except EOFError:
            host = ""
    if not host:
        log("缺少设备地址，请使用：python upgrade.py --host <设备IP>")
        return 2

    # 检查本地仓库文件
    p_xwebd = ROOT / "device" / "xwebd" / "prebuilt" / "xwebd"
    p_sair = ROOT / "device" / "assistant" / "prebuilt" / "sair"
    p_xclock = ROOT / "device" / "xclock" / "prebuilt" / "xclock"
    p_xclock_web = ROOT / "device" / "xclock" / "web" / "index.html"
    p_launcher = ROOT / "device" / "launcher" / "prebuilt" / "launcher"
    for p in (p_xwebd, p_sair, p_xclock, p_xclock_web, p_launcher):
        if not p.exists():
            log("安装包不完整，缺少: %s" % p.relative_to(ROOT))
            return 2
    try:
        sair_ver = (ROOT / "device" / "assistant" / ".version").read_text(encoding="utf-8").strip()
    except Exception:
        sair_ver = ""

    log("连接设备 %s ..." % host)
    try:
        tr = NetworkTransport(host, args.telnet_port, args.http_port)
    except Exception as e:
        log("连接失败: %s" % e)
        return 1

    restore_sleep = None
    changed_any = False
    launcher_updated = False
    try:
        # 1) 检查休眠模式：休眠时 sair/launcher 被暂停，先临时退出休眠
        try:
            xst = http_json(host, args.clock_port, "GET", "/api/status", timeout=5)
        except Exception:
            xst = {}
        if xst.get("ok") and xst.get("low_power") == 1:
            if args.dry_run:
                log("设备当前处于休眠模式（dry-run：不修改设备）")
            else:
                log("设备当前处于休眠模式，临时关闭休眠以执行热升级")
                http_json(host, args.clock_port, "POST", "/api/config", {"sleep_mode": 0})
                ok, _ = wait_until(
                    lambda: http_json(host, args.clock_port, "GET", "/api/status", timeout=4).get("low_power") == 0,
                    6, 0.5)
                if not ok:
                    log("无法退出休眠模式，请手动点击屏幕或按唤醒键后重试")
                    return 1
            restore_sleep = 1

        # 2) 等待 sair Idle
        a = assistant_state(host, args.http_port)
        if a.get("state") != "Idle":
            log("sair 当前状态=%s，发送中止命令并等待 Idle ..." % a.get("state"))
            if not args.dry_run:
                http_json(host, args.http_port, "POST", "/api/assistant/abort", {}, timeout=5)
                wait_until(lambda: assistant_state(host, args.http_port).get("state") == "Idle", 10, 0.5)
                a = assistant_state(host, args.http_port)
            if a.get("state") != "Idle" and not args.dry_run:
                log("sair 未能回到 Idle（当前=%s），升级中止" % a.get("state"))
                return 1

        # 3) 检查可用空间（最大单文件为 xclock ~1.5MB，上传时 xwebd 会在 /var/upgrade 建临时文件）
        rc, out = tr.run("df -k /var/upgrade | tail -n 1")
        avail_kb = 0
        try:
            avail_kb = int(out.strip().split()[-3])
        except Exception:
            pass
        log("设备 /var/upgrade 可用空间约 %d KB" % avail_kb)
        if avail_kb and avail_kb < 1600 and not args.dry_run:
            log("可用空间不足 1600KB，请先清理 /var/upgrade/sair_backup 或旧文件")
            return 1

        def upload_if_changed(local_path, remote, mode=755, label=None, quiet=False):
            nonlocal changed_any
            local_path = Path(local_path)
            if not local_path.exists():
                return False
            name = label or str(local_path.relative_to(ROOT))
            lmd5 = md5_file(local_path)
            rmd5 = tr.md5(remote)
            if not args.force and rmd5 == lmd5:
                if not quiet:
                    log("跳过未变化: %s" % name)
                return False
            if args.dry_run:
                if not quiet:
                    log("将更新: %s -> %s" % (name, remote))
                changed_any = True
                return True
            parent = remote.rsplit("/", 1)[0]
            tr.run("mkdir -p %s" % shlex.quote(parent))
            remote_rel = remote[len(UPGRADE) + 1:]
            http_upload(host, args.http_port, local_path, remote_rel)
            tr.run("chmod %s %s" % (mode, shlex.quote(remote)))
            got = tr.md5(remote)
            if got != lmd5:
                raise RuntimeError("上传校验失败 %s: %s != %s" % (remote, got, lmd5))
            if not quiet:
                log("已更新: %s" % name)
            changed_any = True
            return True

        def upload_inplace_if_changed(local_path, remote, mode=755, label=None):
            """覆盖被 bind mount 的文件（直接 rename 会 EBUSY）：先上传 .new 再原地写入。"""
            nonlocal changed_any
            local_path = Path(local_path)
            if not local_path.exists():
                return False
            name = label or str(local_path.relative_to(ROOT))
            lmd5 = md5_file(local_path)
            rmd5 = tr.md5(remote)
            if not args.force and rmd5 == lmd5:
                log("跳过未变化: %s" % name)
                return False
            if args.dry_run:
                log("将原地更新: %s -> %s" % (name, remote))
                changed_any = True
                return True
            q = shlex.quote(remote)
            http_upload(host, args.http_port, local_path, remote[len(UPGRADE) + 1:] + ".new")
            rc, _ = tr.run("cat %s.new > %s" % (q, q))
            if rc != 0:
                raise RuntimeError("原地写入失败 %s" % remote)
            tr.run("chmod %s %s; rm -f %s.new" % (mode, q, q))
            got = tr.md5(remote)
            if got != lmd5:
                raise RuntimeError("上传校验失败 %s: %s != %s" % (remote, got, lmd5))
            log("已更新(原地): %s" % name)
            changed_any = True
            return True

        # ---------------- 4) xclock 网页与预览图 ----------------
        upload_if_changed(p_xclock_web, UPGRADE + "/clock/web/index.html", 644)
        pv_dir = ROOT / "device" / "xclock" / "web" / "previews"
        if pv_dir.is_dir():
            for p in sorted(pv_dir.glob("*.png")):
                upload_if_changed(p, UPGRADE + "/clock/previews/" + p.name, 644)

        # ---------------- 5) xclock 二进制 ----------------
        xclock_remote = UPGRADE + "/clock/xclock"
        need_xclock = args.force or (tr.md5(xclock_remote) != md5_file(p_xclock))
        if not need_xclock:
            log("跳过未变化: device/xclock/prebuilt/xclock")
        elif args.dry_run:
            log("将更新: device/xclock/prebuilt/xclock -> %s 并重启 xclock" % xclock_remote)
            changed_any = True
        else:
            log("更新 xclock（上传 -> 替换 -> supervisor 自动重启）...")
            tr.run("mkdir -p /var/upgrade/clock")
            # 唱歌本地兼容目录（无 HAOS 用户放 MP3）；HAOS 用户的单曲下载缓存目录
            tr.run("mkdir -p /var/upgrade/music /var/upgrade/music_cache")
            http_upload(host, args.http_port, p_xclock, "clock/xclock_new")
            tr.run("chmod 755 /var/upgrade/clock/xclock_new")
            lmd5 = md5_file(p_xclock)
            if tr.md5("/var/upgrade/clock/xclock_new") != lmd5:
                raise RuntimeError("xclock_new 上传校验失败")
            rc, pidout = tr.run("pidof xclock")
            old_pid = pidout.strip().splitlines()[-1].strip() if pidout.strip() else ""
            tr.run("mv -f /var/upgrade/clock/xclock_new /var/upgrade/clock/xclock && "
                   "chmod 755 /var/upgrade/clock/xclock && kill -TERM $(pidof xclock) 2>/dev/null; true")
            time.sleep(2.5)
            ok, _ = wait_until(
                lambda: http_json(host, args.clock_port, "GET", "/api/status", timeout=3).get("ok") is True,
                10, 0.5)
            if not ok:
                raise RuntimeError("xclock 重启后未能访问 :%d/api/status，请检查 clock.log" % args.clock_port)
            log("xclock 已升级并重启")
            changed_any = True

        # ---------------- 5b) replacement launcher（下次重启生效） ----------------
        launcher_remote = UPGRADE + "/launcher"
        need_launcher = args.force or (tr.md5(launcher_remote) != md5_file(p_launcher))
        if not need_launcher:
            log("跳过未变化: device/launcher/prebuilt/launcher")
        elif args.dry_run:
            log("将更新: device/launcher/prebuilt/launcher -> %s（下次重启后生效）" % launcher_remote)
            changed_any = True
        else:
            log("更新 launcher（上传 -> 备份 -> 替换，重启后生效）...")
            http_upload(host, args.http_port, p_launcher, "launcher.new")
            tr.run("chmod 755 /var/upgrade/launcher.new")
            lmd5 = md5_file(p_launcher)
            if tr.md5("/var/upgrade/launcher.new") != lmd5:
                raise RuntimeError("launcher.new 上传校验失败")
            tr.run("cp -f /var/upgrade/launcher /var/upgrade/launcher.bak 2>/dev/null; "
                   "mv -f /var/upgrade/launcher.new /var/upgrade/launcher && "
                   "chmod 755 /var/upgrade/launcher")
            launcher_updated = True
            changed_any = True
            log("launcher 已更新（下次重启设备后生效；当前桌面/官方应用仍由旧进程使用）")

        # ---------------- 6) sair 热更新 ----------------
        sair_remote = UPGRADE + "/sair"
        need_sair = args.force or (tr.md5(sair_remote) != md5_file(p_sair))
        if not need_sair:
            log("跳过未变化: device/assistant/prebuilt/sair" + ((" (v%s)" % sair_ver) if sair_ver else ""))
        elif args.dry_run:
            log("将更新: device/assistant/prebuilt/sair v%s（热更新，不换 PID）" % sair_ver)
            changed_any = True
        else:
            log("更新 sair%s（上传 sair_new -> 热更新）..." % ((" v" + sair_ver) if sair_ver else ""))
            http_upload(host, args.http_port, p_sair, "sair_new")
            tr.run("chmod 755 /var/upgrade/sair_new")
            lmd5 = md5_file(p_sair)
            if tr.md5("/var/upgrade/sair_new") != lmd5:
                raise RuntimeError("sair_new 上传校验失败")
            r = http_json(host, args.http_port, "POST", "/api/assistant/upgrade", {}, timeout=15)
            if not r.get("ok"):
                raise RuntimeError("触发 sair 热更新失败: %s" % (r.get("error") or r))

            def sair_ok():
                s = assistant_state(host, args.http_port)
                if not s.get("running"):
                    return False
                if sair_ver and s.get("version") != sair_ver:
                    return False
                if s.get("state") != "Idle":
                    return False
                return tr.md5("/var/upgrade/sair") == lmd5

            ok, last = wait_until(sair_ok, 30, 0.6)
            if not ok:
                raise RuntimeError("sair 热更新未确认（保留 /var/upgrade/sair_backup 以便回滚）")
            tr.run("rm -f /var/upgrade/sair_backup")
            log("sair 已升级: %s" % (sair_ver or "ok"))
            changed_any = True

        # ---------------- 7) xwebd 最后升级并重启 ----------------
        xwebd_remote = UPGRADE + "/xwebd"
        need_xwebd = args.force or (tr.md5(xwebd_remote) != md5_file(p_xwebd))
        if not need_xwebd:
            log("跳过未变化: device/xwebd/prebuilt/xwebd")
        elif args.dry_run:
            log("将更新: device/xwebd/prebuilt/xwebd -> %s 并重启 xwebd" % xwebd_remote)
            changed_any = True
        else:
            log("更新 xwebd（上传 -> 备份 -> 替换 -> 重启）...")
            http_upload(host, args.http_port, p_xwebd, "xwebd_new")
            tr.run("chmod 755 /var/upgrade/xwebd_new")
            lmd5 = md5_file(p_xwebd)
            if tr.md5("/var/upgrade/xwebd_new") != lmd5:
                raise RuntimeError("xwebd_new 上传校验失败")
            tr.run("cp -f /var/upgrade/xwebd /var/upgrade/xwebd.bak 2>/dev/null || true")
            tr.run("mv -f /var/upgrade/xwebd_new /var/upgrade/xwebd && chmod 755 /var/upgrade/xwebd")
            stop_xwebd_and_wait(tr)
            tr.run("cd /var/upgrade && ./xwebd -d")
            ok, _ = wait_until(
                lambda: urllib.request.urlopen(
                    "http://%s:%d/api/assistant/status" % (host, args.http_port), timeout=3).status == 200,
                15, 0.5)
            if not ok:
                log("xwebd 启动未确认，尝试恢复 xwebd.bak ...")
                stop_xwebd_and_wait(tr)
                tr.run("cd /var/upgrade && mv -f xwebd.bak xwebd && chmod 755 xwebd")
                tr.run("cd /var/upgrade && ./xwebd -d")
                raise RuntimeError("xwebd 重启失败，已尝试回滚，请检查 /var/upgrade/xwebd.log")
            tr.run("rm -f /var/upgrade/xwebd.bak")
            log("xwebd 已升级并重启（插件自动拉起，eyes 最慢约 30 秒上线）")
            changed_any = True

        # ---------------- 8) 小型辅助资源（按 MD5 跳过） ----------------
        extras = [
            (ROOT / "device" / "wakecfg" / "prebuilt" / "wakecfg", UPGRADE + "/wakecfg", 755),
            (ROOT / "device" / "battery_reminder" / "prebuilt" / "batt_prompt", UPGRADE + "/batt_prompt", 755),
            (ROOT / "device" / "battery_reminder" / "battery_low.mp3", UPGRADE + "/battery_low.mp3", 644),
            (ROOT / "device" / "battery_reminder" / "battery_full.mp3", UPGRADE + "/battery_full.mp3", 644),
            (ROOT / "device" / "alarm_reminder" / "alarm_chime.mp3", UPGRADE + "/alarm_chime.mp3", 644),
            (ROOT / "device" / "alarm_reminder" / "alarm_voice_alarm.mp3", UPGRADE + "/alarm_voice_alarm.mp3", 644),
            (ROOT / "device" / "alarm_reminder" / "alarm_voice_countdown.mp3", UPGRADE + "/alarm_voice_countdown.mp3", 644),
            (ROOT / "device" / "alarm_reminder" / "alarm_voice_reminder.mp3", UPGRADE + "/alarm_voice_reminder.mp3", 644),
            (ROOT / "device" / "alarm_reminder" / "alarm_voice_annual.mp3", UPGRADE + "/alarm_voice_annual.mp3", 644),
            (ROOT / "device" / "alarm_reminder" / "alarm.wav", UPGRADE + "/alarm.wav", 644),
            (ROOT / "device" / "assistant" / "resources" / "use_limit_exhausted.mp3",
             UPGRADE + "/use_limit_exhausted.mp3", 644),
            (ROOT / "device" / "assistant" / "say_hi_mute.sh", UPGRADE + "/say_hi_mute.sh", 755),
            (ROOT / "device" / "assistant" / "resources" / "silent_hi.wav",
             UPGRADE + "/silent_hi.wav", 644),
            (ROOT / "device" / "assistant" / "resources" / "net_connected.mp3",
             UPGRADE + "/net_connected.mp3", 644),
        ]
        wake_tone_dir = ROOT / "device" / "assistant" / "resources" / "wake_tones"
        if wake_tone_dir.is_dir():
            for tp in sorted(wake_tone_dir.glob("tone_*")):
                if tp.is_file():
                    extras.append((tp, UPGRADE + "/wake_tones/" + tp.name, 644))
        # 不预置/不覆盖 greeting_cache_*.bin：首次唤醒回复由设备按当前小智音色自动采集
        for local_p, remote_p, mode in extras:
            upload_if_changed(local_p, remote_p, mode)

        # 8a0) 清理废弃/残留文件并裁剪超大日志，释放 /var/upgrade 空间
        # 注意：设备 Telnet 单行输入长度有限（约 240 字节），命令必须拆短，否则会被截断导致 shell 卡在续行提示
        if not args.dry_run:
            tr.run("rm -f /var/upgrade/alarm_voice_*.wav /var/upgrade/battery_*.wav /var/upgrade/xwebd_old /var/upgrade/xwebd.bak 2>/dev/null; true")
            tr.run("rm -f /var/upgrade/xwplug-usb /var/upgrade/charge_log.csv.old /var/upgrade/*.new /var/upgrade/menu_plugin/*.new 2>/dev/null; true")
            tr.run("_f=/var/upgrade/clock/clock.log; [ $(wc -c < $_f 2>/dev/null || echo 0) -gt 262144 ] && "
                   "tail -c 65536 $_f > $_f.tmp && mv $_f.tmp $_f; true")

        # ---------------- 8a) 启动脚本 / 菜单插件 / 事件日志 / DUI 辅助脚本 ----------------
        infra = [
            (ROOT / "device" / "xwebd" / "scripts" / "boot_watchdog.sh", UPGRADE + "/boot_watchdog.sh", 755),
            (ROOT / "device" / "xwebd" / "scripts" / "watchdog_guard.sh", UPGRADE + "/watchdog_guard.sh", 755),
            (ROOT / "device" / "xwebd" / "scripts" / "restore_stock.sh", UPGRADE + "/restore_stock.sh", 755),
            (ROOT / "device" / "bootlog" / "prebuilt" / "eventlogd", UPGRADE + "/eventlogd", 755),
            (ROOT / "device" / "bootlog" / "eventlogd_init.sh", UPGRADE + "/eventlogd_init.sh", 755),
            (ROOT / "device" / "bootlog" / "memwatch.sh", UPGRADE + "/memwatch.sh", 755),
            (ROOT / "device" / "bootlog" / "boot_diag.sh", UPGRADE + "/boot_diag.sh", 755),
            (ROOT / "device" / "bootlog" / "power_evt.sh", UPGRADE + "/power_evt.sh", 755),
            (ROOT / "device" / "assistant" / "say_hi_mute.sh", UPGRADE + "/say_hi_mute.sh", 755),
            (ROOT / "device" / "assistant" / "resources" / "silent_hi.wav", UPGRADE + "/silent_hi.wav", 644),
            (ROOT / "device" / "xclock" / "xclock_supervisor.sh", UPGRADE + "/clock/xclock_supervisor.sh", 755),
            (ROOT / "device" / "menu_plugin" / "menu_plugin_apply.sh", UPGRADE + "/menu_plugin_apply.sh", 755),
            (ROOT / "device" / "assistant" / "dui_auth_patch.sh", UPGRADE + "/dui_auth_patch.sh", 755),
        ]
        menu_pre = ROOT / "device" / "menu_plugin" / "prebuilt"
        menu_mounted = []
        if menu_pre.is_dir():
            for p in sorted(menu_pre.glob("*.so")):
                menu_mounted.append((p, UPGRADE + "/menu_plugin/" + p.name, 755))
            for nm in ("launcher_zh_CN.alarm.str", "launcher_zh_CN.alarm.stage3.str"):
                p = menu_pre / nm
                if p.exists():
                    menu_mounted.append((p, UPGRADE + "/menu_plugin/" + nm, 644))
        builtin_dir = ROOT / "plugins" / "builtin"
        if builtin_dir.is_dir():
            for p in sorted(builtin_dir.glob("*.json")):
                infra.append((p, UPGRADE + "/plugins/" + p.name, 644))
        for src_rel, dst_name in (
            ("wakecfg/manifest.json", "wakecfg.json"),
            ("eyes-karen/manifest.json", "eyes-karen.json"),
            ("eyes-oled/manifest.json", "eyes-oled.json"),
            ("xclock/manifest.json", "xclock.json"),
        ):
            p = ROOT / "plugins" / src_rel
            if p.exists():
                infra.append((p, UPGRADE + "/plugins/" + dst_name, 644))
        for local_p, remote_p, mode in infra:
            upload_if_changed(local_p, remote_p, mode)
        for local_p, remote_p, mode in menu_mounted:
            upload_inplace_if_changed(local_p, remote_p, mode)

        # xclock.conf 缺失时写入默认配置（已有配置不覆盖）
        if tr.md5(UPGRADE + "/clock/xclock.conf") is None:
            upload_if_changed(ROOT / "device" / "xclock" / "xclock.conf",
                              UPGRADE + "/clock/xclock.conf", 644)

        # ---------------- 8b) wxbridge（本地微聊后端，仅显式 --enable-wxbridge 时部署/更新） ----------------
        # 注意：自定义 mqtt_handle 外壳曾触发 mqtt_handle 看门狗超时重启，默认不再自动安装。
        p_wx_bin = ROOT / "device" / "wxbridge" / "prebuilt" / "mqtt_handle"
        p_wx_sup = ROOT / "device" / "wxbridge" / "prebuilt" / "mqtt_handle_supervisor"
        p_wx_html = ROOT / "device" / "wxbridge" / "index.html"
        if not getattr(args, "enable_wxbridge", False):
            log("跳过 wxbridge 自定义 mqtt_handle（默认关闭；需要时加 --enable-wxbridge）")
        elif p_wx_bin.exists() or p_wx_sup.exists() or p_wx_html.exists():
            if p_wx_html.exists():
                upload_if_changed(p_wx_html, UPGRADE + "/wxbridge/index.html", 644)
            rc_chk, out_chk = tr.run(
                "test -f /var/upgrade/mqtt_handle.bin && test -f /var/upgrade/mqtt_handle && echo ok")
            has_sup = (rc_chk == 0 and "ok" in out_chk)
            if not has_sup:
                # 旧安装可能还是单文件布局：补齐 supervisor + bin，重启后由 manager 拉起
                if p_wx_sup.exists():
                    upload_if_changed(p_wx_sup, UPGRADE + "/mqtt_handle", 755)
                if p_wx_bin.exists():
                    upload_if_changed(p_wx_bin, UPGRADE + "/mqtt_handle.bin", 755)
                if args.dry_run:
                    log("将部署 wxbridge supervisor 布局（mqtt_handle + mqtt_handle.bin）")
                else:
                    tr.run("touch /var/upgrade/wxbridge.enabled")
                    log("wxbridge 已部署 supervisor 布局（重启后生效；旧进程可继续运行到下次重启）")
            else:
                if p_wx_sup.exists():
                    upload_if_changed(p_wx_sup, UPGRADE + "/mqtt_handle", 755)
                if p_wx_bin.exists():
                    wmd5 = md5_file(p_wx_bin)
                    need_wx = args.force or (tr.md5(UPGRADE + "/mqtt_handle.bin") != wmd5)
                    if not need_wx:
                        log("跳过未变化: device/wxbridge/prebuilt/mqtt_handle")
                    elif args.dry_run:
                        log("将更新: device/wxbridge/prebuilt/mqtt_handle -> %s/mqtt_handle.bin 并重启 wxbridge" % UPGRADE)
                        changed_any = True
                    else:
                        log("更新 wxbridge（上传 -> 替换 -> 重启子进程）...")
                        http_upload(host, args.http_port, p_wx_bin, "mqtt_handle_new")
                        tr.run("chmod 755 /var/upgrade/mqtt_handle_new")
                        if tr.md5("/var/upgrade/mqtt_handle_new") != wmd5:
                            raise RuntimeError("mqtt_handle_new 上传校验失败")
                        tr.run("mv -f /var/upgrade/mqtt_handle_new /var/upgrade/mqtt_handle.bin && "
                               "chmod 755 /var/upgrade/mqtt_handle.bin")
                        tr.run("kill -9 $(ps w | grep 'mqtt_handle.bin' | grep -v grep | awk '{print $1}') 2>/dev/null; true")
                        ok_wx, _ = wait_until(
                            lambda: urllib.request.urlopen("http://%s:8095/api/status" % host, timeout=3).status == 200,
                            12, 0.5)
                        if not ok_wx:
                            log("wxbridge 重启未确认，请检查 /var/upgrade/wxbridge.log")
                        else:
                            log("wxbridge 已升级并重启")
                        changed_any = True

        # ---------------- 8a2) DUI libsair_asr 兼容补丁 + saveprofile 开机复制 ----------------
        saveprofile_path = next((p for p in SAVEPROFILE_CANDIDATES if p.exists()), None)
        if saveprofile_path is not None:
            upload_if_changed(saveprofile_path, UPGRADE + "/saveprofile.txt", 644)
        if args.dry_run:
            log("将应用 DUI libsair_asr.so 兼容补丁并检查 test.sh profile 复制")
        else:
            tmp_asr = ROOT / ".upgrade_asr_patch.sh"
            try:
                with open(str(tmp_asr), "w", encoding="utf-8", newline="\n") as _f:
                    _f.write(ASR_PATCH_SCRIPT)
                http_upload(host, args.http_port, tmp_asr, ".upgrade_asr_patch.sh")
                tr.run("chmod 755 /var/upgrade/.upgrade_asr_patch.sh")
                rc, out = tr.run("sh /var/upgrade/.upgrade_asr_patch.sh; rm -f /var/upgrade/.upgrade_asr_patch.sh")
                tail = out.strip().splitlines()[-1] if out.strip() else ("rc=%d" % rc)
                log("DUI 兼容补丁: %s" % tail)
            finally:
                try:
                    tmp_asr.unlink()
                except OSError:
                    pass

        # ---------------- 8b2) 内置插件二进制：只更新设备上已安装的插件 ----------------
        # 用户主动卸载的插件不自动装回，需要时可在控制台「插件」页或重新运行 install.py 安装。
        plugin_bins = [
            (ROOT / "plugins" / "builtin" / "xwplug-battery", UPGRADE + "/plugins/xwplug-battery"),
            (ROOT / "plugins" / "builtin" / "xwplug-files", UPGRADE + "/plugins/xwplug-files"),
            (ROOT / "plugins" / "builtin" / "xwplug-lights", UPGRADE + "/plugins/xwplug-lights"),
            (ROOT / "plugins" / "builtin" / "xwplug-procs", UPGRADE + "/plugins/xwplug-procs"),
            (ROOT / "plugins" / "builtin" / "xwplug-alarm", UPGRADE + "/plugins/xwplug-alarm"),
            (ROOT / "plugins" / "builtin" / "xwplug-radio", UPGRADE + "/plugins/xwplug-radio"),
            (ROOT / "plugins" / "builtin" / "xwplug-wake_reply", UPGRADE + "/plugins/xwplug-wake_reply"),
            (ROOT / "plugins" / "wakecfg" / "xwplug-wakecfg", UPGRADE + "/plugins/xwplug-wakecfg"),
            (ROOT / "plugins" / "eyes-karen" / "xwplug-eyes", UPGRADE + "/plugins/xwplug-eyes"),
        ]
        updated_plugins = []
        new_installed_plugins = []
        for local_p, remote_p in plugin_bins:
            if not local_p.exists():
                continue
            rc_e, out_e = tr.run("test -f %s && echo ok" % shlex.quote(remote_p))
            if rc_e == 0 and "ok" in out_e:
                if upload_if_changed(local_p, remote_p, 755):
                    pname = os.path.basename(remote_p)[len("xwplug-"):]
                    updated_plugins.append(pname)
            elif os.path.basename(remote_p) in ("xwplug-alarm", "xwplug-radio", "xwplug-wake_reply"):
                # New builtin plugin: install once on upgrade; if user later uninstalls it,
                # the marker keeps it uninstalled.
                pname = os.path.basename(remote_p)[len("xwplug-"):]
                marker = "/var/upgrade/.%s_plugin_initialized" % pname
                rc_m, out_m = tr.run("test -f %s && echo ok" % marker)
                if rc_m == 0 and "ok" in out_m:
                    continue
                if args.dry_run:
                    log("will install new builtin plugin: %s" % pname)
                    continue
                if upload_if_changed(local_p, remote_p, 755):
                    tr.run("touch %s" % marker)
                    new_installed_plugins.append(pname)
        if new_installed_plugins and not args.dry_run:
            log("new builtin plugin uploaded: %s (auto-start within a few seconds)" % ",".join(new_installed_plugins))
        if not args.dry_run:
            for pname in updated_plugins:
                try:
                    rpl = http_json(host, args.http_port, "POST", "/api/plugins/restart",
                                    {"name": pname}, timeout=8)
                    if rpl.get("ok"):
                        log("插件已重启: %s" % pname)
                    else:
                        log("插件重启未确认: %s (%s)" % (pname, rpl.get("error") or rpl))
                except Exception as e:
                    log("插件重启失败: %s (%s)" % (pname, e))

        # eyes 插件已安装时，补齐/同步内置表情包风格文件；未安装 eyes 插件则跳过
        rc_eyes, out_eyes = tr.run("test -f /var/upgrade/plugins/xwplug-eyes && echo ok")
        if rc_eyes == 0 and "ok" in out_eyes:
            for eye_dir in ("eyes-karen", "eyes-oled"):
                pdir = ROOT / "plugins" / eye_dir
                mf_path = pdir / "manifest.json"
                if not mf_path.exists():
                    continue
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
                    style_hash = hashlib.sha256(
                        json.dumps(files, sort_keys=True, ensure_ascii=False).encode("utf-8")
                    ).hexdigest()
                    marker_remote = UPGRADE + "/eyes/" + sid + "/.manifest_sha"
                    rc_m, out_m = tr.run("cat %s 2>/dev/null" % shlex.quote(marker_remote))
                    if rc_m == 0 and style_hash in out_m and not args.force:
                        log("跳过未变化: eyes 风格 %s" % sid)
                        continue
                    if args.dry_run:
                        log("将同步眼睛风格包: %s (%d 个文件)" % (sid, len(files)))
                        changed_any = True
                        continue
                    targets = []
                    for f in files:
                        rel_src = f.get("path", "")
                        target = f.get("target") or os.path.basename(rel_src)
                        src = pdir / rel_src
                        if not src.exists():
                            log("跳过缺失表情包文件: %s" % src)
                            continue
                        upload_if_changed(src, UPGRADE + "/eyes/" + sid + "/" + target,
                                          644, quiet=True)
                        targets.append(target)
                    list_text = "\n".join(targets) + ("\n" if targets else "")
                    tmp_list = None
                    try:
                        fd, tmp_list = tempfile.mkstemp(prefix=".eyes_", suffix=".list", dir=str(ROOT))
                        with os.fdopen(fd, "w", encoding="utf-8", newline="\n") as lf:
                            lf.write(list_text)
                        upload_if_changed(Path(tmp_list), UPGRADE + "/eyes/" + sid + "/files.list",
                                          644, quiet=True)
                    finally:
                        if tmp_list:
                            try:
                                os.unlink(tmp_list)
                            except OSError:
                                pass
                    tr.run("mkdir -p %s && echo %s > %s" % (
                        shlex.quote(UPGRADE + "/eyes/" + sid),
                        shlex.quote(style_hash), shlex.quote(marker_remote)))
                    log("眼睛风格包已同步: %s (%d 个文件)" % (sid, len(targets)))
                    changed_any = True

        # ---------------- 8c) 兼容旧安装：补齐 wxbridge 启用标记与 memwatch 内存守护 ----------------
        if not args.dry_run:
            tr.run(
                "if [ -x /var/upgrade/say_hi_mute.sh ]; then /var/upgrade/say_hi_mute.sh >/dev/null 2>&1; fi; "
                "touch /var/upgrade/wxbridge.enabled && "
                "if [ -x /var/upgrade/memwatch.sh ]; then "
                "( /var/upgrade/memwatch.sh </dev/null >/dev/null 2>&1 & ) ; fi")

        # ---------------- 8d) 启动项 / 默认配置 / 菜单确认标记（与首次安装保持一致）----------------
        tmp_post = ROOT / ".upgrade_post.sh"
        try:
            with open(str(tmp_post), "w", encoding="utf-8", newline="\n") as _f:
                _f.write(POST_SCRIPT)
            if args.dry_run:
                log("将同步 /var/upgrade/test.sh 启动项、默认配置与菜单确认标记")
            else:
                http_upload(host, args.http_port, tmp_post, ".upgrade_post.sh")
                tr.run("chmod 755 /var/upgrade/.upgrade_post.sh")
                rc, out = tr.run(
                    "sh /var/upgrade/.upgrade_post.sh; _rc=$?; "
                    "rm -f /var/upgrade/.upgrade_post.sh; [ $_rc -eq 0 ]")
                if rc != 0:
                    raise RuntimeError("同步启动项/默认配置失败: %s" % out[-200:])
                tr.run(
                    "if [ -x /var/upgrade/eventlogd_init.sh ]; then /var/upgrade/eventlogd_init.sh; fi; "
                    "if [ -x /var/upgrade/menu_plugin_apply.sh ]; then /var/upgrade/menu_plugin_apply.sh; fi; "
                    "true")
                log("启动项、默认配置与菜单确认标记已同步")
        finally:
            try:
                tmp_post.unlink()
            except OSError:
                pass

        # 9) 恢复休眠模式开关
        if restore_sleep and not args.dry_run:
            r = http_json(host, args.clock_port, "POST", "/api/config", {"sleep_mode": restore_sleep})
            if r.get("ok"):
                log("已恢复休眠模式开关")
            else:
                log("恢复休眠模式开关失败: %s" % (r.get("error") or r))

        if args.dry_run:
            log("dry-run 完成，未修改设备%s" % ("（有可更新项）" if changed_any else "（全部已是最新）"))
        else:
            log("升级完成%s。设备页面：http://%s:%d/  时钟：http://%s:%d/" % (
                "" if changed_any else "（无变化）", host, args.http_port, host, args.clock_port))
            if launcher_updated:
                log("提示：launcher 已更新，请择机重启设备（约 20-40 秒恢复）后生效；不重启不影响当前使用。")
            if not args.no_open:
                auto_open_control_page(host, args.http_port, no_open=args.no_open, wait_reboot=False)
        return 0
    except Exception as e:
        log("升级失败: %s" % e)
        if restore_sleep:
            try:
                http_json(host, args.clock_port, "POST", "/api/config", {"sleep_mode": restore_sleep})
                log("已恢复休眠模式开关")
            except Exception:
                pass
        return 1
    finally:
        tr.close()


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print("\n已取消。")
        sys.exit(130)
