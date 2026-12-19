#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""小智·智伴 语音唤醒修复工具（旧固件 DUI 授权兼容）

适用现象：
  - 安装后语音唤醒没反应 / 一直唤醒不了
  - 日志出现 asr_engine_init失败
  - 日志出现 decrypt device profile failed / deviceProfile or productKey is needed
  - 旧固件缺少 /var/upgrade/libsair_asr.so 或 /var/upgrade/saveprofile.txt

工具会只读检查：
  - 设备端 /var/upgrade/libsair_asr.so 是否已打补丁（MD5）
  - 原厂 /usr/lib/libsair_asr.so 是否匹配已知补丁模式
  - /var/upgrade/saveprofile.txt 与 /tmp/saveprofile.txt
  - /var/upgrade/test.sh 是否包含开机复制 saveprofile 的启动行
  - 设备端 sair 是否与分享包一致
  - /var/upgrade/xiaozhi.log 最近 100 行里的相关错误

确认后自动修复：
  - 上传分享包根目录的 saveprofile.txt 到 /var/upgrade/saveprofile.txt
  - 运行 /var/upgrade/dui_auth_patch.sh 生成补丁版 libsair_asr.so
  - 复制授权文件到 /tmp/saveprofile.txt
  - 在 /var/upgrade/test.sh 补齐开机复制行
  - 可选重启设备使语音唤醒生效

用法：
  python fix_wake.py --host <设备IP>
  python fix_wake.py                 # 自动检测 USB ADB；没有则提示输入设备 IP
  python fix_wake.py --host <设备IP> --dry-run   # 只诊断，不修改设备
  python fix_wake.py --host <设备IP> --yes       # 不询问，直接执行修复（默认不自动重启）
  python fix_wake.py --host <设备IP> --yes --reboot
  python tool.py fix-wake --host <设备IP>
"""

import argparse
import json
import os
import re
import subprocess
import sys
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
    print("[语音唤醒修复] " + msg, flush=True)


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


def get_log_evidence(tr):
    """只读查看 xiaozhi.log 最近 100 行里与语音唤醒/ASR 相关的记录。"""
    cmd = ("tail -n 100 /var/upgrade/xiaozhi.log 2>/dev/null "
           "| grep -E 'asr_engine_init|decrypt device profile|deviceProfile|productKey|libsair_asr' "
           "| tail -n 5")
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
        log("已发送重启命令，设备约 30-60 秒后重新上线，请稍候测试唤醒词。")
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

    return (0 if ok else 1), ok


def main():
    ap = argparse.ArgumentParser(description="小智·智伴语音唤醒修复工具（旧固件 DUI 授权兼容）")
    ap.add_argument("--host", help="设备 IP（不填则优先尝试 USB ADB，其次提示输入 IP）")
    ap.add_argument("--adb", help="adb 可执行文件路径（默认从 PATH/仓库 platform-tools 查找）")
    ap.add_argument("--telnet-port", type=int, default=23)
    ap.add_argument("--http-port", type=int, default=8080)
    ap.add_argument("--dry-run", action="store_true", help="只诊断并显示结果，不修改设备")
    ap.add_argument("--yes", action="store_true", help="不询问确认，直接执行修复（默认不自动重启）")
    ap.add_argument("--reboot", action="store_true", help="修复完成后自动重启设备")
    ap.add_argument("--no-update", action="store_true", help="检测到 sair 过旧时不自动调用无线更新")
    args = ap.parse_args()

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
            log("未发现需要修复的 DUI 授权/补丁问题。")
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


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print("\n已取消。")
        sys.exit(130)
    except Exception as e:
        print("[语音唤醒修复] 运行失败: %s" % e)
        sys.exit(1)
