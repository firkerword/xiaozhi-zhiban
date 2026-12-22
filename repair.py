#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""小智·智伴 异常修复工具

支持两类问题：
  A. 语音唤醒没反应（旧固件 DUI 授权兼容）
     - asr_engine_init失败
     - decrypt device profile failed / deviceProfile or productKey is needed
     - 缺少 /var/upgrade/libsair_asr.so 或 /var/upgrade/saveprofile.txt
  B. 固件反复重启 / 开机循环（进入安全模式恢复）
     - 自动检查 boot_watchdog 恢复记录、短命启动计数、启动脚本和异常日志
     - 确认后停用自定义 sair / mqtt_handle，重置为最小安全启动脚本，
       保留 xwebd / telnetd / USB ADB / memwatch，重启后不再循环
     - 恢复后再用一键工具「安装/更新」刷回最新版即可

用法：
  python repair.py --mode wake --host <设备IP>
  python repair.py --mode reboot --host <设备IP>
  python repair.py --mode wake --host <设备IP> --dry-run   # 只诊断，不修改设备
  python repair.py --mode wake --host <设备IP> --yes       # 不询问，直接修复
  python repair.py --mode reboot --host <设备IP> --yes --reboot
  python repair.py --mode reboot --host <设备IP> --wait 120   # 重启循环时等待重新上线秒数
  python tool.py repair --host <设备IP>
  python tool.py fix-wake --host <设备IP>    # 旧命令，等价于 --mode wake

固件反复重启模式说明：
  - 断线后自动等待设备重新上线（默认最多 90 秒，可调 --wait）并重试
  - 安全模式恢复直接通过 Telnet/ADB 发送 shell 指令，不依赖 xwebd 上传
  - test.sh 采用临时文件原子替换，失败/重启后可重复执行（幂等）
"""

import argparse
import json
import os
import re
import shlex
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

from install import (
    ROOT,
    UPGRADE,
    NetworkTransport,
    AdbTransport,
    find_adb,
    adb_first_device,
    adb_wlan_ip,
    md5_file,
    SAVEPROFILE_CANDIDATES,
)

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass

EXPECTED_LIB_MD5 = "abd002f7a873d03860933588f6e08572"
EXPECTED_STOCK_PATTERN_MD5 = "8eb8bd958345bd33bb8b4b0d5a5a9d8d"
SAIR_MIN_COMPAT = (4, 2, 33)

FAIL_MARKERS = (
    "asr_engine_init失败",
    "decrypt device profile failed",
    "deviceProfile or productKey is needed",
    "dlopen libsair_asr.so失败",
    "ASR引擎函数符号解析失败",
)
OK_MARKERS = (
    "asr_engine_init成功",
    "唤醒检测已启动",
)


def log(msg):
    print("[异常修复] " + msg, flush=True)


def _tr_true(tr, tag, cond):
    """执行条件并输出拆分标记，避免 Telnet 回显命令造成误判。"""
    try:
        rc, out = tr.run("if %s; then printf 'XZ'; printf '_%s\\n'; fi" % (cond, tag))
    except Exception:
        return False
    want = "XZ_" + tag
    return any(l.strip() == want for l in (out or "").replace("\r", "").splitlines())


def clean_host(value):
    s = (value or "").strip()
    if not s:
        return ""
    if "://" in s:
        s = s.split("://", 1)[1]
    s = s.split("/", 1)[0]
    if s.startswith("[") and "]" in s:
        s = s[1:s.index("]")]
    elif s.count(":") == 1:
        s = s.split(":", 1)[0]
    return s.strip()


def ask_yes_no(prompt, default=True):
    suffix = " [Y/n]: " if default else " [y/N]: "
    try:
        ans = input(prompt + suffix).strip().lower()
    except (EOFError, KeyboardInterrupt):
        print()
        return None
    if not ans:
        return default
    return ans in ("y", "yes", "1", "是", "好", "确认")


def find_local_profile():
    for p in SAVEPROFILE_CANDIDATES:
        try:
            if p.exists() and p.stat().st_size > 0:
                return p
        except OSError:
            continue
    return None


def read_local_sair_version():
    p = ROOT / "device" / "assistant" / ".version"
    try:
        return p.read_text(encoding="utf-8").strip()
    except Exception:
        return ""


def parse_version(text):
    try:
        parts = re.findall(r"\d+", str(text))
        return tuple(int(x) for x in parts[:3])
    except Exception:
        return (0, 0, 0)


def http_assistant(host, port):
    if not host:
        return None
    try:
        url = "http://%s:%d/api/assistant/status" % (host, port)
        raw = urllib.request.urlopen(url, timeout=5).read().decode("utf-8", "replace")
        d = json.loads(raw) if raw else {}
        return {
            "running": bool(d.get("running")),
            "state": d.get("state") or "未知",
            "version": d.get("version") or "",
        }
    except Exception:
        return None


def connect_transport(args):
    """返回 (transport, host, via_adb, adb_info)。host 可能为空（仅 ADB 且未取到 IP）。"""
    if args.host:
        host = clean_host(args.host)
        if not host:
            raise RuntimeError("设备 IP 格式无效")
        tr = NetworkTransport(host, args.telnet_port, args.http_port)
        return tr, host, False, None

    adb = find_adb(args.adb)
    if adb:
        serial = adb_first_device(adb)
        if serial:
            tr = AdbTransport(adb, serial)
            ip = adb_wlan_ip(adb, serial) or ""
            return tr, ip, True, (adb, serial)

    if not sys.stdin.isatty():
        raise RuntimeError("未检测到 USB ADB 设备，且未指定 --host <设备IP>")
    print("未检测到已连接的 USB ADB 设备。")
    try:
        raw = input("请输入设备 IP（例如 192.168.1.100，直接回车退出）: ").strip()
    except (EOFError, KeyboardInterrupt):
        print()
        raw = ""
    host = clean_host(raw)
    if not host:
        raise RuntimeError("已取消：没有设备连接方式")
    tr = NetworkTransport(host, args.telnet_port, args.http_port)
    return tr, host, False, None


def resolve_connection_target(args):
    """只解析连接方式，不立即要求连接成功；返回 (host, via_adb, adb_info)。"""
    if args.host:
        host = clean_host(args.host)
        if not host:
            raise RuntimeError("设备 IP 格式无效")
        return host, False, None
    adb = find_adb(args.adb)
    if adb:
        serial = adb_first_device(adb)
        if serial:
            ip = adb_wlan_ip(adb, serial) or ""
            return ip, True, (adb, serial)
        # 设备可能正好在重启；有 adb 且无常驻 IP 时等待它重新枚举
        wait = max(5, int(getattr(args, "wait", 90) or 90))
        if sys.stdin.isatty():
            print("检测到 adb，但当前没有在线 USB 设备（设备可能正在重启），等待上线，最多 %d 秒..." % wait)
            deadline = time.time() + wait
            while time.time() < deadline:
                time.sleep(0.7)
                serial = adb_first_device(adb)
                if serial:
                    ip = adb_wlan_ip(adb, serial) or ""
                    print("USB ADB 设备已上线。")
                    return ip, True, (adb, serial)
    if not sys.stdin.isatty():
        raise RuntimeError("未检测到 USB ADB 设备，且未指定 --host <设备IP>")
    print("未检测到已连接的 USB ADB 设备。")
    try:
        raw = input("请输入设备 IP（例如 192.168.1.100，直接回车退出）: ").strip()
    except (EOFError, KeyboardInterrupt):
        print()
        raw = ""
    host = clean_host(raw)
    if not host:
        raise RuntimeError("已取消：没有设备连接方式")
    return host, False, None


class ResilientTransport:
    """设备反复重启时自动等待上线/断线重连/重试的传输包装。"""

    def __init__(self, args, host, via_adb, adb_info, wait_seconds=90):
        self.args = args
        self.host = host
        self.via_adb = via_adb
        self.adb_info = adb_info
        self.wait_seconds = max(5, int(wait_seconds or 90))
        self.tr = None

    def _open_once(self):
        if self.via_adb:
            adb = self.adb_info[0] if self.adb_info else find_adb(self.args.adb)
            if not adb:
                return None
            try:
                serial = adb_first_device(adb)
            except Exception:
                serial = None
            if not serial:
                return None
            try:
                return AdbTransport(adb, serial)
            except Exception:
                return None
        if not self.host:
            return None
        try:
            return NetworkTransport(self.host, self.args.telnet_port, self.args.http_port)
        except Exception:
            return None

    def ensure(self, wait=None):
        if self.tr is not None:
            return self.tr
        wait = self.wait_seconds if wait is None else wait
        deadline = time.time() + max(0, wait)
        announced = False
        while True:
            t = self._open_once()
            if t is not None:
                self.tr = t
                if announced:
                    log("设备已重新上线，继续执行...")
                return t
            if time.time() >= deadline:
                return None
            if not announced:
                log("设备暂时未上线（可能正在重启），等待重新连接，最多 %d 秒..." % int(wait))
                announced = True
            time.sleep(0.7)

    def close(self):
        if self.tr is not None:
            try:
                self.tr.close()
            except Exception:
                pass
            self.tr = None

    def run(self, cmd, timeout=25, strict=True, retries=4):
        last = None
        for attempt in range(max(1, retries)):
            t = self.ensure()
            if t is None:
                raise RuntimeError("等待设备重新上线超时")
            try:
                # NetworkTransport/AdbTransport 新增 strict=True：无响应/连接中断时抛异常
                return t.run(cmd, timeout=timeout, strict=True)
            except Exception as e:
                last = e
                log("连接中断，等待设备重新上线后重试（%d/%d）..." % (attempt + 1, max(1, retries)))
                self.close()
                time.sleep(0.5)
        raise RuntimeError("设备连接反复中断: %s" % last)

    def md5(self, remote, retries=4):
        cmd = "md5sum %s 2>/dev/null" % shlex.quote(remote)
        rc, out = self.run(cmd, timeout=10, retries=retries)
        if rc != 0:
            return None
        m = re.search(r"\b([0-9a-fA-F]{32})\b", out or "")
        return m.group(1).lower() if m else None

    def upload(self, local, remote, mode=755, retries=5):
        last = None
        for attempt in range(max(1, retries)):
            t = self.ensure()
            if t is None:
                raise RuntimeError("等待设备重新上线超时")
            try:
                t.upload(local, remote, mode)
                return
            except Exception as e:
                last = e
                log("上传被重启打断，等待重新上线后重试（%d/%d）..." % (attempt + 1, max(1, retries)))
                self.close()
                time.sleep(0.5)
        raise RuntimeError("上传反复中断: %s" % last)


def get_log_evidence(tr):
    """只读查看 xiaozhi.log 里与语音唤醒/ASR 相关的最近记录（不读取整段无关日志）。"""
    cmd = ("grep -a -E 'asr_engine_init|decrypt device profile|deviceProfile|productKey|libsair_asr|唤醒检测' "
           "/var/upgrade/xiaozhi.log 2>/dev/null | tail -n 8")
    rc, out = tr.run(cmd)
    lines = []
    for line in out.splitlines():
        s = line.strip()
        if not s:
            continue
        # telnet 模式会回显命令本身（可能被终端折行），过滤掉
        if ("tail -n" in s or "grep -E" in s or "productKey|libsair_asr" in s
                or "__INST" in s or "_INST_" in s or "echo _" in s):
            continue
        if s.startswith("#") or s.startswith("$"):
            continue
        s = re.sub(r"\s+", " ", s)
        lines.append(s[:200])
    return lines


def diagnose(tr, host, http_port, via_adb):
    info = {
        "issues": [],
        "warnings": [],
        "checks": [],
    }
    mode_cn = "USB ADB" if via_adb else ("无线 %s" % host if host else "无线")

    # 1) 关键文件
    lib_md5 = tr.md5(UPGRADE + "/libsair_asr.so")
    lib_ok = (lib_md5 == EXPECTED_LIB_MD5)

    stock_present = tr.run("test -f /usr/lib/libsair_asr.so")[0] == 0
    stock_pattern = None
    if stock_present:
        rc, out = tr.run("dd if=/usr/lib/libsair_asr.so bs=1 skip=8816 count=4 2>/dev/null | md5sum")
        m = re.search(r"\b([0-9a-f]{32})\b", out or "")
        if m:
            stock_pattern = m.group(1)
    stock_ok = (stock_pattern == EXPECTED_STOCK_PATTERN_MD5)

    profile_present = tr.run("test -s /var/upgrade/saveprofile.txt")[0] == 0
    profile_md5 = tr.md5(UPGRADE + "/saveprofile.txt") if profile_present else None
    local_profile = find_local_profile()

    tmp_present = tr.run("test -s /tmp/saveprofile.txt")[0] == 0
    tmp_md5 = tr.md5("/tmp/saveprofile.txt") if tmp_present else None
    tmp_ok = bool(tmp_present and profile_present and tmp_md5 and tmp_md5 == profile_md5)

    testsh_present = tr.run("test -f /var/upgrade/test.sh")[0] == 0
    copy_line_ok = tr.run(
        "grep -qF 'saveprofile.txt /tmp/saveprofile.txt' /var/upgrade/test.sh 2>/dev/null"
    )[0] == 0

    # 2) sair 版本 / 文件
    remote_sair_md5 = tr.md5(UPGRADE + "/sair")
    local_sair = ROOT / "device" / "assistant" / "prebuilt" / "sair"
    local_sair_md5 = md5_file(local_sair) if local_sair.exists() else None
    local_sair_ver = read_local_sair_version()
    sair_match = bool(remote_sair_md5 and local_sair_md5 and remote_sair_md5 == local_sair_md5)
    status = http_assistant(host, http_port)
    remote_sair_ver = (status or {}).get("version") or ""
    sair_outdated = False
    if local_sair_md5 and remote_sair_md5 and not sair_match:
        sair_outdated = True
    if remote_sair_ver and parse_version(remote_sair_ver) < SAIR_MIN_COMPAT:
        sair_outdated = True
    if not remote_sair_md5:
        info["issues"].append("sair_missing")

    # 3) 日志线索
    log_lines = get_log_evidence(tr)
    log_fail = any(any(k in l for k in FAIL_MARKERS) for l in log_lines)
    log_ok = any(any(k in l for k in OK_MARKERS) for l in log_lines)

    # 3b) 唤醒词配置 / 唤醒模型资源 / 旧插件冲突
    wakecfg_path = ROOT / "device" / "wakecfg" / "prebuilt" / "wakecfg"
    wakecfg_present = _tr_true(tr, "WC", "test -x /var/upgrade/wakecfg")
    rc_w, wout = tr.run("/var/upgrade/wakecfg show 2>/dev/null")
    main_wake, custom_wake = "", ""
    for ln in (wout or "").splitlines():
        m = re.search(r"MAIN_WAKE_WORD\s*=\s*\[([^\]]*)\]", ln)
        if m:
            main_wake = m.group(1).strip()
        m = re.search(r"CUSTOM_WAKE_WORD\s*=\s*\[([^\]]*)\]", ln)
        if m:
            custom_wake = m.group(1).strip()
    if not wakecfg_present:
        info["issues"].append("wakecfg_missing")
    elif not main_wake:
        info["issues"].append("wakecfg_main_empty")

    wake_res_ok = _tr_true(tr, "WAKER", "test -f /usr/local/resource/duilite/wakeup.bin")
    if not wake_res_ok:
        info["warnings"].append("wake_resource_missing")

    _rc_m, mout = tr.run("awk '($1==\"/dev/nand0p5\" || $1 ~ /^\\/var\\/upgrade\\// || $1 ~ /^\\/tmp\\//) && ($2==\"/usr/lib/libsair_asr.so\" || $2 ~ /^\\/usr\\/local\\/resource\\/duilite/) {printf \"%s%s\\n\", \"MNT\", \"LINE:\"$0}' /proc/mounts 2>/dev/null | head -n 5")
    conflict_mounts = []
    for ln in (mout or "").replace("\r", "").splitlines():
        if not ln.startswith("MNTLINE:"):
            continue
        s = ln[len("MNTLINE:"):].strip()
        parts = s.split()
        if len(parts) >= 3:
            conflict_mounts.append("%s -> %s" % (parts[1], parts[2]))
    if conflict_mounts:
        info["warnings"].append("conflict_mount")

    # 4) 汇总
    if not lib_ok:
        if stock_ok or (not stock_present and lib_md5):
            info["issues"].append("missing_patched_lib")
        elif lib_md5 and lib_md5 != EXPECTED_LIB_MD5:
            info["warnings"].append("lib_md5_unknown")
            if not stock_ok:
                info["issues"].append("stock_pattern_unknown")
        else:
            info["issues"].append("missing_patched_lib")
            if stock_present and not stock_ok:
                info["issues"].append("stock_pattern_unknown")
            elif not stock_present:
                info["issues"].append("stock_lib_missing")
    if not profile_present and local_profile is None:
        info["issues"].append("profile_missing_both")
    elif not profile_present:
        info["issues"].append("missing_profile")
    if not tmp_ok:
        info["issues"].append("tmp_profile_bad")
    if not copy_line_ok:
        info["issues"].append("testsh_line_missing")
    if testsh_present is False:
        info["issues"].append("testsh_missing")

    info.update({
        "mode_cn": mode_cn,
        "lib_md5": lib_md5,
        "lib_ok": lib_ok,
        "stock_present": stock_present,
        "stock_pattern": stock_pattern,
        "stock_ok": stock_ok,
        "profile_present": profile_present,
        "profile_md5": profile_md5,
        "local_profile": str(local_profile) if local_profile else "",
        "tmp_present": tmp_present,
        "tmp_md5": tmp_md5,
        "tmp_ok": tmp_ok,
        "copy_line_ok": copy_line_ok,
        "testsh_present": testsh_present,
        "sair_match": sair_match,
        "sair_outdated": sair_outdated,
        "remote_sair_ver": remote_sair_ver,
        "local_sair_ver": local_sair_ver,
        "status": status,
        "log_lines": log_lines,
        "log_fail": log_fail,
        "log_ok": log_ok,
        "wakecfg_present": wakecfg_present,
        "main_wake": main_wake,
        "custom_wake": custom_wake,
        "wake_res_ok": wake_res_ok,
        "conflict_mounts": conflict_mounts,
    })
    return info


def print_diagnosis(info):
    print("\n================ 语音唤醒诊断 ================")
    print("连接方式: %s" % info["mode_cn"])
    st = info.get("status")
    if st:
        print("语音助手: %s | 状态 %s | 版本 %s" % (
            "运行中" if st.get("running") else "未运行",
            st.get("state"),
            info.get("remote_sair_ver") or "未知",
        ))

    def mark(ok, text, warn=False):
        tag = "通过" if ok else ("警告" if warn else "需修复")
        print("  [%s] %s" % (tag, text))

    # sair
    if info["sair_match"]:
        mark(True, "sair 与分享包版本一致%s" % (
            (" (v%s)" % info["local_sair_ver"]) if info["local_sair_ver"] else ""))
    else:
        warn = not info["sair_outdated"]
        mark(False, "sair 与分享包不一致（设备 %s，分享包 %s）；旧版 sair 不会优先加载 /var/upgrade/libsair_asr.so" % (
            info["remote_sair_ver"] or "未知版本",
            info["local_sair_ver"] or "未知版本",
        ), warn=warn)

    # patched lib
    if info["lib_ok"]:
        mark(True, "/var/upgrade/libsair_asr.so 补丁校验通过")
    else:
        mark(False, "/var/upgrade/libsair_asr.so 缺失或 MD5 不符（当前 %s）" % (
            info["lib_md5"] or "不存在"))

    # stock pattern
    if info["stock_pattern"] == EXPECTED_STOCK_PATTERN_MD5:
        mark(True, "原厂 /usr/lib/libsair_asr.so 匹配已知补丁模式，可现场生成补丁库")
    elif info["stock_pattern"]:
        mark(False, "原厂 /usr/lib/libsair_asr.so 字节模式与已知版本不同（%s），无法自动打补丁" % info["stock_pattern"], warn=True)
    else:
        mark(False, "未找到可读的原厂 /usr/lib/libsair_asr.so", warn=True)

    # saveprofile
    if info["profile_present"]:
        mark(True, "/var/upgrade/saveprofile.txt 存在")
    elif info["local_profile"]:
        mark(False, "/var/upgrade/saveprofile.txt 不存在，但本地分享包已有 saveprofile.txt，可自动上传")
    else:
        mark(False, "/var/upgrade/saveprofile.txt 不存在，本地分享包也没有 saveprofile.txt（请换最新 xiaozhi-zhiban.zip）")

    # tmp profile
    if info["tmp_ok"]:
        mark(True, "/tmp/saveprofile.txt 已就绪且与保存文件一致")
    else:
        mark(False, "/tmp/saveprofile.txt 缺失或与 /var/upgrade/saveprofile.txt 不一致")

    # test.sh
    if info["copy_line_ok"]:
        mark(True, "/var/upgrade/test.sh 已包含开机复制 saveprofile 启动项")
    else:
        mark(False, "/var/upgrade/test.sh 缺少开机复制 saveprofile 的启动行")

    # wakecfg / resources / conflicts
    if info.get("wakecfg_present") and info.get("main_wake"):
        extra_w = ("；自定义唤醒词 %s" % info.get("custom_wake")) if info.get("custom_wake") else ""
        mark(True, "唤醒词配置正常：主唤醒词 [%s]%s" % (info.get("main_wake"), extra_w))
    elif info.get("wakecfg_present"):
        mark(False, "主唤醒词配置为空（语音唤醒会无反应，可自动恢复默认“智伴智伴”）")
    else:
        mark(False, "缺少 /var/upgrade/wakecfg 唤醒词配置工具")
    if info.get("wake_res_ok"):
        mark(True, "本地唤醒模型资源 /usr/local/resource/duilite/wakeup.bin 存在")
    else:
        mark(False, "未找到 /usr/local/resource/duilite/wakeup.bin（固件资源与标准版不同，可能无法本地唤醒）", warn=True)
    if info.get("conflict_mounts"):
        mark(False, "检测到旧插件绑定挂载，可能覆盖了原厂唤醒库/资源：", warn=True)
        for cm in info["conflict_mounts"][:3]:
            print("         " + cm[:160])
        print("         建议重新运行“一键刷机”覆盖标准组件并重启清理旧挂载。")
    elif "conflict_mount" in info.get("warnings", []):
        mark(False, "检测到旧插件绑定挂载（可能来自之前安装的类似插件），建议重装/重启清理", warn=True)

    # logs
    if info["log_lines"]:
        print("  [日志] 最近相关记录:")
        for line in info["log_lines"][-3:]:
            print("         " + line)
    else:
        print("  [日志] 最近 100 行未找到相关 ASR/DUI 记录（日志可能已轮转或设备刚重启）")
    if info["log_ok"] and not info["issues"]:
        print("  [提示] 日志显示 ASR 引擎已初始化成功；若仍无法唤醒，请检查唤醒词、麦克风和音量。")

    print("-" * 46)
    if not info["issues"]:
        print("诊断结果：未发现 DUI 授权/补丁缺失问题。")
    else:
        labels = {
            "sair_missing": "设备端缺少 /var/upgrade/sair",
            "missing_patched_lib": "缺少补丁版 libsair_asr.so",
            "stock_pattern_unknown": "原厂 libsair_asr.so 版本未知，无法自动打补丁",
            "stock_lib_missing": "原厂 /usr/lib/libsair_asr.so 不存在",
            "missing_profile": "缺少 /var/upgrade/saveprofile.txt",
            "profile_missing_both": "设备端和本地分享包都缺少 saveprofile.txt",
            "tmp_profile_bad": "/tmp/saveprofile.txt 缺失或不一致",
            "testsh_line_missing": "test.sh 缺少开机复制 saveprofile 启动行",
            "testsh_missing": "/var/upgrade/test.sh 不存在",
            "wakecfg_missing": "缺少 /var/upgrade/wakecfg 唤醒词工具",
            "wakecfg_main_empty": "主唤醒词配置为空（将恢复默认“智伴智伴”）",
        }
        print("诊断结果：发现 %d 项需要修复" % len(info["issues"]))
        for key in info["issues"]:
            print("  - %s" % labels.get(key, key))
        if info["sair_outdated"]:
            print("  注意：设备 sair 不是最新兼容版，请先更新到分享包版本（4.2.33+）。")
    return info


def filter_helper_output(out):
    keep = []
    for line in out.splitlines():
        s = line.strip()
        if not s or "sh /var/upgrade/dui_auth_patch.sh" in s or "__INST" in s:
            continue
        if any(k in s for k in ("===", "libsair_asr.so", "saveprofile.txt", "test.sh", "WARN", "ERROR", "done")):
            keep.append(re.sub(r"\s+", " ", s)[:200])
    return keep


def run_upgrade_and_reboot(host, args, tr):
    log("设备 sair 不是最新兼容版，先执行无线更新（upgrade.py）...")
    try:
        tr.close()
    except Exception:
        pass
    cmd = [sys.executable, str(ROOT / "upgrade.py"), "--host", host, "--no-open"]
    rc = subprocess.call(cmd)
    if rc != 0:
        log("无线更新未完成（退出码 %s），请根据上方提示处理后重试。" % rc)
        return rc
    log("无线更新完成（已包含 saveprofile 与 DUI 补丁）。")
    log("需要重启一次设备使 sair 使用新的授权文件生效。")
    if args.reboot or (not args.yes and ask_yes_no("是否立即重启设备？", True)):
        reboot_device(host, None, args)
    else:
        log("请手动重启设备后测试语音唤醒。")
    return 0


def reboot_device(host, adb_info, args):
    tr = None
    try:
        if adb_info:
            adb, serial = adb_info
            tr = AdbTransport(adb, serial)
        elif host:
            tr = NetworkTransport(host, args.telnet_port, args.http_port)
        else:
            log("缺少连接方式，无法自动重启，请手动重启设备。")
            return
        tr.run("(sleep 1; reboot) >/dev/null 2>&1 & echo REBOOTING", timeout=4)
        log("已发送重启命令，设备约 30-60 秒后重新上线。")
    except Exception as e:
        log("自动重启失败（%s），请手动重启设备。" % e)
    finally:
        if tr is not None:
            try:
                tr.close()
            except Exception:
                pass


def apply_fix(tr, info, args):
    local_profile = find_local_profile()
    if not info["profile_present"] and not local_profile:
        log("修复中止：找不到 saveprofile.txt。请使用最新干净分享包 xiaozhi-zhiban.zip（根目录自带 saveprofile.txt）。")
        return 1, False

    # 1) 上传 saveprofile（仅在本地有且与设备不一致/缺失时）
    if local_profile:
        local_md5 = md5_file(local_profile)
        if info["profile_md5"] != local_md5:
            log("上传 saveprofile.txt -> /var/upgrade/saveprofile.txt ...")
            tr.upload(local_profile, UPGRADE + "/saveprofile.txt", 644)
            got = tr.md5(UPGRADE + "/saveprofile.txt")
            if got != local_md5:
                log("上传校验失败：设备端 MD5 %s != 本地 %s" % (got, local_md5))
                return 1, False
            log("saveprofile.txt 已上传。")
        else:
            log("/var/upgrade/saveprofile.txt 与本地一致，跳过上传。")
    else:
        log("使用设备上已有的 /var/upgrade/saveprofile.txt。")

    # 2) 上传并执行 DUI 兼容补丁脚本
    helper = ROOT / "device" / "assistant" / "dui_auth_patch.sh"
    if not helper.exists():
        log("修复中止：分享包缺少 device/assistant/dui_auth_patch.sh。")
        return 1, False
    if tr.run("test -f /var/upgrade/test.sh")[0] != 0:
        tr.run("printf '#!/bin/sh\\n' > /var/upgrade/test.sh && chmod 755 /var/upgrade/test.sh")
    log("部署并运行 dui_auth_patch.sh ...")
    tr.upload(helper, UPGRADE + "/dui_auth_patch.sh", 755)
    rc, out = tr.run("sh /var/upgrade/dui_auth_patch.sh", timeout=30)
    for line in filter_helper_output(out):
        print("    " + line)
    if rc != 0:
        log("DUI 兼容补丁脚本执行失败（rc=%s）。" % rc)
        return 1, False

    # 3) 验证
    ok = True
    lib_md5 = tr.md5(UPGRADE + "/libsair_asr.so")
    if lib_md5 == EXPECTED_LIB_MD5:
        log("[通过] /var/upgrade/libsair_asr.so 补丁校验通过")
    else:
        log("[失败] /var/upgrade/libsair_asr.so 校验失败（当前 %s），可能该机原厂库版本不同，需要单独适配。" % (lib_md5 or "不存在"))
        ok = False

    profile_present = tr.run("test -s /var/upgrade/saveprofile.txt")[0] == 0
    tmp_present = tr.run("test -s /tmp/saveprofile.txt")[0] == 0
    if tmp_present and profile_present:
        pmd5 = tr.md5(UPGRADE + "/saveprofile.txt")
        tmd5 = tr.md5("/tmp/saveprofile.txt")
        if pmd5 and tmd5 == pmd5:
            log("[通过] /tmp/saveprofile.txt 已就绪")
        else:
            tr.run("cp -f /var/upgrade/saveprofile.txt /tmp/saveprofile.txt && chmod 644 /tmp/saveprofile.txt")
            tmd5 = tr.md5("/tmp/saveprofile.txt")
            if pmd5 and tmd5 == pmd5:
                log("[通过] /tmp/saveprofile.txt 已补齐")
            else:
                log("[失败] /tmp/saveprofile.txt 与 /var/upgrade/saveprofile.txt 不一致")
                ok = False
    else:
        log("[失败] /tmp/saveprofile.txt 或 /var/upgrade/saveprofile.txt 不存在")
        ok = False

    if tr.run("grep -qF 'saveprofile.txt /tmp/saveprofile.txt' /var/upgrade/test.sh 2>/dev/null")[0] == 0:
        log("[通过] /var/upgrade/test.sh 开机复制行已存在")
    else:
        log("[失败] /var/upgrade/test.sh 仍缺少开机复制行")
        ok = False

    # 4) 唤醒词配置缺失/为空时补齐
    if not info.get("wakecfg_present") or not info.get("main_wake"):
        wc = ROOT / "device" / "wakecfg" / "prebuilt" / "wakecfg"
        if not info.get("wakecfg_present") and wc.exists():
            log("上传 /var/upgrade/wakecfg ...")
            tr.upload(wc, UPGRADE + "/wakecfg", 755)
        if _tr_true(tr, "WC", "test -x /var/upgrade/wakecfg"):
            if not info.get("main_wake"):
                log("主唤醒词为空，恢复默认唤醒词“智伴智伴”(zhi ban zhi ban / 0.28) ...")
                rc_w, out_w = tr.run("/var/upgrade/wakecfg set 'zhi ban zhi ban' '0.28'")
                if "MAIN_WAKE_WORD = [zhi ban zhi ban]" in (out_w or ""):
                    log("[通过] 唤醒词已恢复默认")
                else:
                    log("[失败] 唤醒词恢复失败：%s" % (out_w or "无输出")[:160])
                    ok = False
            else:
                log("[通过] /var/upgrade/wakecfg 已补齐")
        else:
            log("[失败] 无法部署 /var/upgrade/wakecfg")
            ok = False

    if info.get("conflict_mounts"):
        log("注意：检测到旧插件绑定挂载（%s）；本修复已覆盖授权/补丁，建议重启后如仍异常，重新运行一键刷机覆盖标准组件。" % ("; ".join(info["conflict_mounts"])[:120]))
    if not info.get("wake_res_ok", True):
        log("注意：未找到 /usr/local/resource/duilite/wakeup.bin（固件资源与标准版不同），若仍无法唤醒请反馈设备固件版本。")

    return (0 if ok else 1), ok


def read_uptime(tr):
    rc, out = tr.run("awk '{print $1}' /proc/uptime 2>/dev/null")
    for line in (out or "").splitlines():
        s = line.strip()
        if s.startswith("awk") or "__INST" in s:
            continue
        m = re.match(r"^(\d+(?:\.\d+)?)$", s)
        if m:
            return float(m.group(1))
    m = re.search(r"\b(\d+\.\d+)\b", out or "")
    return float(m.group(1)) if m else None


def read_int_file(tr, path):
    rc, out = tr.run("cat %s 2>/dev/null" % path)
    for line in (out or "").splitlines():
        s = line.strip()
        if s.isdigit():
            return int(s)
    return None


def filter_remote_lines(out, skip_tokens=()):
    lines = []
    for line in (out or "").splitlines():
        s = line.strip()
        if not s:
            continue
        if ("tail -n" in s or "grep -E" in s or "grep -q" in s or "_INST_" in s
                or "__INST" in s or "echo _" in s or "$?" in s):
            continue
        if any(tok in s for tok in skip_tokens):
            continue
        if s.startswith("#") or s.startswith("$"):
            continue
        lines.append(re.sub(r"\s+", " ", s)[:200])
    return lines


def get_recovery_lines(tr):
    rc, out = tr.run("tail -n 5 /var/upgrade/.boot_recovery_log 2>/dev/null")
    return filter_remote_lines(out, ("/var/upgrade/.boot_recovery_log",))


def get_boot_log_evidence(tr):
    cmd = ("tail -n 100 /var/upgrade/boot_events.log 2>/dev/null "
           "| grep -Ei 'watchdog|reboot|crash|panic|restart|sair|mqtt_handle|smart_player|launcher|oom|soft' "
           "| tail -n 5")
    rc, out = tr.run(cmd)
    return filter_remote_lines(out, ("boot_events.log", "watchdog|reboot|crash"))


def diagnose_reboot(tr, host, http_port, via_adb):
    mode_cn = "USB ADB" if via_adb else ("无线 %s" % host if host else "无线")
    uptime = read_uptime(tr)
    crash_count = read_int_file(tr, "/var/upgrade/.boot_crash_count")
    if crash_count is None:
        crash_count = 0
    triggered = tr.run("test -f /var/upgrade/.watchdog_triggered")[0] == 0
    testsh_safe = tr.run("grep -q 'Safe fallback mode' /var/upgrade/test.sh 2>/dev/null")[0] == 0
    sair_present = tr.run("test -f /var/upgrade/sair")[0] == 0
    mqtt_present = tr.run("test -f /var/upgrade/mqtt_handle")[0] == 0
    mqtt_disabled = tr.run("test -f /var/upgrade/mqtt_handle.disabled")[0] == 0
    wx_enabled = tr.run("test -f /var/upgrade/wxbridge.enabled")[0] == 0
    bootwd_present = tr.run("test -x /var/upgrade/boot_watchdog.sh")[0] == 0
    bootwd_safe = tr.run("grep -q 'Safe fallback mode' /var/upgrade/boot_watchdog.sh 2>/dev/null")[0] == 0
    alive_marker = tr.run("test -f /var/upgrade/.boot_alive_marker")[0] == 0
    recovery_lines = get_recovery_lines(tr)
    log_lines = get_boot_log_evidence(tr)
    recovery_seen = any(("RECOVERY:" in l or "MANUAL_REPAIR" in l) for l in recovery_lines)
    # 历史恢复标记不等同于当前仍在循环重启：结合本次启动存活时间与短命计数判断
    still_early_boot = (uptime is None or uptime < 120) and not alive_marker
    current_risk = bool(
        not testsh_safe and (
            crash_count >= 2
            or (crash_count >= 1 and still_early_boot)
        )
    )
    boot_healthy = bool(not still_early_boot and (alive_marker or (uptime is not None and uptime >= 150)))
    return {
        "mode_cn": mode_cn,
        "uptime": uptime,
        "crash_count": crash_count,
        "triggered": triggered,
        "alive_marker": alive_marker,
        "testsh_safe": testsh_safe,
        "sair_present": sair_present,
        "mqtt_present": mqtt_present,
        "mqtt_disabled": mqtt_disabled,
        "wx_enabled": wx_enabled,
        "bootwd_present": bootwd_present,
        "bootwd_safe": bootwd_safe,
        "recovery_lines": recovery_lines,
        "recovery_seen": recovery_seen,
        "log_lines": log_lines,
        "still_early_boot": still_early_boot,
        "boot_healthy": boot_healthy,
        "risk": current_risk,
        "status": http_assistant(host, http_port),
    }


def print_reboot_diagnosis(info):
    print("\n================ 固件反复重启诊断 ================")
    print("连接方式: %s" % info["mode_cn"])
    if info["uptime"] is not None:
        print("设备本次已运行: %.0f 秒（约 %.1f 分钟）" % (info["uptime"], info["uptime"] / 60.0))
    else:
        print("设备本次已运行: 无法读取 /proc/uptime（可能正在重启窗口）")
    print("短命启动计数: %d / 3" % info["crash_count"])

    def mark(ok, text, warn=False):
        tag = "通过" if ok else ("警告" if warn else "需修复")
        print("  [%s] %s" % (tag, text))

    if info["testsh_safe"]:
        mark(True, "启动脚本 test.sh: 已是安全模式")
    elif info["risk"]:
        mark(False, "启动脚本 test.sh: 完整模式（当前存在循环重启风险）")
    else:
        print("  [信息] 启动脚本 test.sh: 完整模式")
    if info["bootwd_present"]:
        if info["bootwd_safe"]:
            mark(True, "boot_watchdog.sh: 已部署且包含最小安全回退逻辑")
        else:
            mark(False, "boot_watchdog.sh: 已部署但旧版，缺少最小安全回退逻辑（修复时会同步最新版）")
    else:
        mark(False, "boot_watchdog.sh: 未部署（无自动回退保护）")

    if info["triggered"] or info["recovery_seen"]:
        print("  [信息] 历史恢复记录: 曾触发自动回退或手动安全模式（历史记录；当前如稳定可忽略）")
    else:
        print("  [信息] 历史恢复记录: 无")
    if info["still_early_boot"]:
        print("  [信息] 当前启动状态: 启动不足 120 秒 / 尚未生成存活标记")
    elif info["boot_healthy"]:
        print("  [信息] 当前启动状态: 已稳定运行，存活标记正常")
    else:
        print("  [信息] 当前启动状态: 尚未确认（存活标记未生成）")

    print("  [信息] 自定义 sair: %s" % ("存在" if info["sair_present"] else "未启用/已停用"))
    if info["mqtt_present"]:
        if info["wx_enabled"]:
            print("  [信息] 自定义 mqtt_handle: 存在（wxbridge 已启用）")
        else:
            print("  [提示] 自定义 mqtt_handle: 存在（wxbridge 未启用，旧固件上可能影响原厂服务）")
    elif info["mqtt_disabled"]:
        print("  [信息] 自定义 mqtt_handle: 已停用（保留 .disabled 备份）")
    else:
        print("  [信息] 自定义 mqtt_handle: 不存在")

    if info["recovery_lines"]:
        print("  [记录] 历史恢复日志:")
        for line in info["recovery_lines"][-5:]:
            print("         " + line)
    if info["log_lines"]:
        print("  [日志] 最近重启/看门狗相关记录:")
        for line in info["log_lines"][-5:]:
            print("         " + line)
    else:
        print("  [日志] boot_events.log 最近 100 行未找到相关记录")

    print("-" * 46)
    if info["testsh_safe"]:
        print("诊断结果：设备当前已处于安全模式（扩展功能未启动）。")
        print("          可重启后运行一键工具「1. 安装」或「2. 更新」刷回最新版恢复完整功能。")
    elif info["risk"]:
        print("诊断结果：检测到当前仍存在短命启动 / 循环重启风险，建议立即执行安全模式恢复。")
    elif info["triggered"] or info["recovery_seen"]:
        print("诊断结果：当前启动已稳定，但历史上曾触发过自动回退 / 安全模式。")
        print("          如果现在仍反复重启，可执行安全模式恢复；否则建议直接运行「1. 安装」或「2. 更新」升级到最新版。")
    else:
        print("诊断结果：未发现明显循环重启记录；如设备确实在重启间隙连接，仍可执行安全模式恢复。")


def sh_single_quote(s):
    return "'" + s.replace("'", "'\"'\"'") + "'"


def apply_safe_mode(tr, args):
    """直接通过当前 shell 连接写最小安全启动脚本，不依赖 HTTP/xwebd 上传。

    操作全部幂等；连接因设备重启中断时由 ResilientTransport 等待重新上线并重试。
    """
    safe_lines = [
        "#!/bin/sh",
        "# Safe fallback mode generated by abnormal repair",
        "if [ -x /bin/busybox ]; then busybox telnetd -p 23 -l /bin/sh; fi",
        "[ -f /var/upgrade/saveprofile.txt ] && cp -f /var/upgrade/saveprofile.txt /tmp/saveprofile.txt",
        "if [ -x /var/upgrade/xwebd ]; then cd /var/upgrade && ./xwebd -d; fi",
        "if [ -x /usr/bin/usb.sh ]; then /usr/bin/usb.sh ADD_FUNCTIONS adb; fi",
        "if [ -x /var/upgrade/memwatch.sh ]; then /var/upgrade/memwatch.sh </dev/null >/dev/null 2>&1 & fi",
        "if [ -x /var/upgrade/boot_watchdog.sh ]; then /var/upgrade/boot_watchdog.sh; fi",
    ]
    printf_cmd = "printf '%s\\n' " + " ".join(sh_single_quote(x) for x in safe_lines) \
                 + " > /var/upgrade/test.sh.safe_tmp"
    script_cmd = "\n".join([
        "[ -f /var/upgrade/test.sh ] && cp -f /var/upgrade/test.sh /var/upgrade/test.sh.before_safe 2>/dev/null",
        "rm -f /var/upgrade/sair /var/upgrade/sair_backup /var/upgrade/sair_old /var/upgrade/sair_new /var/upgrade/xwebd_old /var/upgrade/xwebd_new /var/upgrade/sair_boot.log 2>/dev/null",
        "rm -rf /dev/shm/sair* 2>/dev/null",
        "[ -f /var/upgrade/mqtt_handle ] && mv -f /var/upgrade/mqtt_handle /var/upgrade/mqtt_handle.disabled 2>/dev/null",
        "[ -f /var/upgrade/mqtt_handle.bin ] && mv -f /var/upgrade/mqtt_handle.bin /var/upgrade/mqtt_handle.bin.disabled 2>/dev/null",
        printf_cmd,
        "chmod 755 /var/upgrade/test.sh.safe_tmp 2>/dev/null",
        "mv -f /var/upgrade/test.sh.safe_tmp /var/upgrade/test.sh",
        "chmod 755 /var/upgrade/test.sh 2>/dev/null",
        "echo 0 > /var/upgrade/.boot_crash_count",
        "rm -f /var/upgrade/.boot_alive_marker /var/upgrade/.boot_happened /var/upgrade/.watchdog_triggered",
        "echo 'MANUAL_REPAIR: safe mode applied by abnormal repair tool' >> /var/upgrade/.boot_recovery_log",
        "echo SAFE_MODE_OK",
    ])
    log("写入最小安全启动脚本并停用自定义 sair / mqtt_handle（断线会自动重试）...")
    try:
        tr.run(script_cmd, timeout=30, retries=5)
    except Exception as e:
        log("执行安全模式指令失败：%s" % e)
        return False

    ok = True
    try:
        if tr.run("grep -q 'Safe fallback mode' /var/upgrade/test.sh 2>/dev/null")[0] == 0:
            log("[通过] test.sh 已重置为最小安全启动")
        else:
            log("[失败] test.sh 未写入安全模式")
            ok = False
        if tr.run("test -f /var/upgrade/sair")[0] != 0:
            log("[通过] 已停用自定义 sair（重启后使用原厂语音）")
        else:
            log("[失败] 自定义 sair 仍存在")
            ok = False
        if tr.run("test -f /var/upgrade/mqtt_handle")[0] != 0:
            log("[通过] 已停用自定义 mqtt_handle")
        else:
            log("[失败] 自定义 mqtt_handle 仍存在")
            ok = False
        cc = read_int_file(tr, "/var/upgrade/.boot_crash_count")
        if cc == 0:
            log("[通过] 启动异常计数已清零")
        else:
            log("[失败] 启动异常计数未清零（当前 %s）" % cc)
            ok = False
    except Exception as e:
        log("验证安全模式状态失败：%s（设备再次重启后会自动进入安全模式，可重新运行本工具确认）" % e)
        return False
    return ok


def ask_repair_mode():
    print("\n================ 异常修复 ================")
    print("  1. 语音唤醒没反应 / asr_engine_init失败（旧固件 DUI 授权）")
    print("  2. 固件反复重启 / 开机循环（进入安全模式恢复）")
    print("  0. 返回")
    try:
        sel = input("请选择 [1]: ").strip()
    except (EOFError, KeyboardInterrupt):
        print()
        return ""
    if sel in ("", "1"):
        return "wake"
    if sel == "2":
        return "reboot"
    if sel in ("0", "q", "Q"):
        return ""
    print("无效选项，已取消。")
    return ""


def run_wake_mode(args):
    try:
        tr, host, via_adb, adb_info = connect_transport(args)
    except Exception as e:
        log("连接设备失败：%s" % e)
        return 1

    try:
        log("连接成功：%s" % ("USB ADB" if via_adb else ("%s" % host)))
        info = diagnose(tr, host, args.http_port, via_adb)
        print_diagnosis(info)

        if args.dry_run:
            if info["issues"] or info["sair_outdated"]:
                log("dry-run 完成：未修改设备。")
            else:
                log("dry-run 完成：设备不需要修复。")
            return 0

        # sair 过旧：优先自动执行无线更新（仅无线模式可用）
        if info["sair_outdated"] and host and not via_adb and not args.no_update:
            ans = True if args.yes else ask_yes_no(
                "检测到设备 sair 过旧，旧版不会优先加载 /var/upgrade/libsair_asr.so。是否先执行无线更新到最新版并完成修复？",
                True)
            if ans is None:
                return 0
            if ans:
                return run_upgrade_and_reboot(host, args, tr)
            log("已跳过无线更新，继续仅应用 DUI 授权补丁（更新 sair 后才保证生效）。")
        elif info["sair_outdated"]:
            log("警告：设备 sair 过旧。当前连接方式下无法自动更新，请之后通过工具“更新/安装”升级到最新版；先应用 DUI 授权补丁。")

        if not info["issues"]:
            if info["sair_outdated"]:
                log("未发现 DUI 授权/补丁缺失，但 sair 过旧，请先升级设备。")
                return 1
            log("未发现需要修复的 DUI 授权/补丁/唤醒词问题。")
            if info.get("conflict_mounts"):
                log("仍检测到旧插件绑定挂载，建议重新运行一键刷机覆盖标准组件并重启后再测。")
                return 1
            if info["log_fail"]:
                log("日志仍出现 ASR 初始化失败线索，请把日志反馈进一步排查。")
                return 1
            return 0

        if not args.yes:
            ans = ask_yes_no("是否立即自动修复以上问题？", True)
            if ans is None:
                return 0
            if not ans:
                log("已取消，未修改设备。")
                return 0

        rc, ok = apply_fix(tr, info, args)
        if not ok:
            log("修复未完全成功，请根据上方标注检查。")
            return 1

        if info["sair_outdated"]:
            log("DUI 授权修复已完成，但设备 sair 仍较旧；请运行一键工具“更新”后再重启测试唤醒。")
        else:
            log("语音唤醒修复完成。")

        if args.reboot or (not args.yes and ask_yes_no("是否立即重启设备使语音唤醒生效？", True)):
            try:
                tr.close()
            except Exception:
                pass
            reboot_device(host, adb_info, args)
        else:
            log("请手动重启设备后测试唤醒词（智伴智伴 / 小智小智 / 你好小智）。")
        return 0
    finally:
        try:
            tr.close()
        except Exception:
            pass


def run_reboot_mode(args):
    try:
        host, via_adb, adb_info = resolve_connection_target(args)
    except Exception as e:
        log("连接参数解析失败：%s" % e)
        return 1

    tr = ResilientTransport(args, host, via_adb, adb_info, wait_seconds=args.wait)
    try:
        if tr.ensure(args.wait) is None:
            log("等待设备上线超时（%d 秒）。" % args.wait)
            log("请优先使用 USB 数据线连接设备（ADB 通常比无线更早可用），确认设备已开机后再重试；也可加大 --wait。")
            return 1
        log("连接成功：%s" % ("USB ADB" if via_adb else ("%s" % host)))
        try:
            info = diagnose_reboot(tr, host, args.http_port, via_adb)
        except Exception as e:
            log("诊断过程中连接中断：%s" % e)
            log("请用 USB 数据线连接设备后重试；工具会自动等待设备重新上线，可适当加大 --wait。")
            return 1
        print_reboot_diagnosis(info)

        if args.dry_run:
            log("dry-run 完成：未修改设备。")
            return 0

        if not args.yes:
            ans = ask_yes_no(
                "是否执行安全模式恢复？（将停用自定义 sair / mqtt_handle，重置 test.sh 为最小安全启动，保留 xwebd/telnet/ADB，不会清空个人数据；断线自动等待重连重试）",
                True)
            if ans is None:
                return 0
            if not ans:
                log("已取消，未修改设备。")
                return 0

        ok = apply_safe_mode(tr, args)
        if not ok:
            log("安全模式恢复未完全成功，请根据上方标注检查。")
            log("如果设备仍在反复重启：请用 USB 连接后重新运行；工具会等待设备重新上线再继续重试。")
            return 1
        log("安全模式恢复已完成；需要重启设备后生效。")

        if args.reboot or (not args.yes and ask_yes_no("是否立即重启设备？", True)):
            try:
                tr.run("(sleep 1; reboot) >/dev/null 2>&1 & echo REBOOTING", timeout=4, retries=2)
                log("已发送重启命令，设备约 30-60 秒后重新上线。")
            except Exception as e:
                log("发送重启命令失败（%s），请手动重启设备。" % e)
            try:
                tr.close()
            except Exception:
                pass
        else:
            log("请手动重启设备。")
        log("重启后设备处于安全模式：原厂语音/桌面可用，xwebd/telnet/ADB/memwatch 保留。")
        log("确认稳定后，用一键工具「1. 安装」或「2. 更新」重新刷入最新版即可恢复完整功能。")
        return 0
    finally:
        try:
            tr.close()
        except Exception:
            pass


def main(argv=None):
    ap = argparse.ArgumentParser(description="小智·智伴 异常修复工具（语音唤醒 / 固件反复重启）")
    ap.add_argument("--mode", choices=("ask", "wake", "reboot"), default="ask",
                    help="修复类型：wake=语音唤醒，reboot=固件反复重启，ask=交互选择（默认）")
    ap.add_argument("--host", help="设备 IP（不填则优先尝试 USB ADB，其次提示输入 IP）")
    ap.add_argument("--adb", help="adb 可执行文件路径（默认从 PATH/仓库 platform-tools 查找）")
    ap.add_argument("--telnet-port", type=int, default=23)
    ap.add_argument("--http-port", type=int, default=8080)
    ap.add_argument("--dry-run", action="store_true", help="只诊断并显示结果，不修改设备")
    ap.add_argument("--yes", action="store_true", help="不询问确认，直接执行修复（默认不自动重启）")
    ap.add_argument("--reboot", action="store_true", help="修复完成后自动重启设备")
    ap.add_argument("--wait", type=int, default=90, help="设备重启时等待重新上线的最长秒数（默认 90）")
    ap.add_argument("--no-update", action="store_true", help="检测到 sair 过旧时不自动调用无线更新")
    args = ap.parse_args(argv)

    mode = args.mode
    if mode == "ask":
        mode = ask_repair_mode()
        if not mode:
            print("已取消。")
            return 0
    if mode == "wake":
        return run_wake_mode(args)
    return run_reboot_mode(args)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print("\n已取消。")
        sys.exit(130)
    except Exception as e:
        print("[异常修复] 运行失败: %s" % e)
        sys.exit(1)
