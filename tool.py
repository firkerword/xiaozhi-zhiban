#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""小智·智伴 一键工具（交互菜单）

用法：
  Windows: 双击 tool.bat，或 python tool.py
  Linux/macOS: python3 tool.py
  命令行直达:
    python tool.py install [install.py 的参数...]
    python tool.py update --host <设备IP> [--dry-run] [--force]
    python tool.py check --host <设备IP>
    python tool.py repair --host <设备IP> [--mode wake|reboot] [--dry-run] [--yes] [--reboot] [--wait 90]
    python tool.py fix-wake --host <设备IP> [--dry-run] [--yes] [--reboot]
    python tool.py help

菜单功能：
  1. 一键刷机（新手推荐）：首次安装 / 完整重装（调用 install.py，支持 USB ADB 或无线）
  2. 一键更新：日常无线热升级（调用 upgrade.py，无需重启设备）
  3. 异常修复：语音唤醒没反应 / 固件反复重启（调用 repair.py）
  4. 设备检查 / 诊断：只读检查连接、版本、空间、语音唤醒条件等
  5. 设置设备 IP：保存默认设备地址，下次自动使用
  6. 帮助：使用说明与常见问题
  0. 退出
"""

import json
import os
import re
import socket
import subprocess
import sys
import tempfile
import urllib.request
from pathlib import Path

from install import (
    ROOT,
    UPGRADE,
    NetworkTransport,
    adb_first_device,
    adb_wlan_ip,
    find_adb,
    md5_file,
)

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass

# 不要把工具所在目录作为当前工作目录，否则 Windows 下无法删除/重命名旧版本文件夹
try:
    os.chdir(tempfile.gettempdir())
except Exception:
    pass

HTTP_PORT = 8080
CLOCK_PORT = 8090
TELNET_PORT = 23


# ---------------------------------------------------------------------------
# 基础工具
# ---------------------------------------------------------------------------

def config_path():
    override = os.environ.get("XIAOZHI_TOOL_CONFIG", "").strip()
    if override:
        return Path(override)
    return Path.home() / ".xiaozhi_tool.json"


def load_saved_host():
    p = config_path()
    try:
        data = json.loads(p.read_text(encoding="utf-8"))
        host = str(data.get("host", "")).strip()
        return clean_host(host) if host else ""
    except Exception:
        return ""


def save_host(host):
    host = clean_host(host)
    if not host:
        return False
    p = config_path()
    try:
        # Path.write_text(newline=...) 仅 Python 3.10+ 支持，使用 open 兼容旧版 Python
        with open(str(p), "w", encoding="utf-8", newline="\n") as f:
            f.write(json.dumps({"host": host}, ensure_ascii=False, indent=2) + "\n")
        return True
    except Exception:
        return False


def clean_host(value):
    """接受 192.168.1.10 / http://192.168.1.10:8080/ 等写法，统一提取 IP/主机名。"""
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


def pause_return():
    try:
        input("\n按回车返回主菜单...")
    except (EOFError, KeyboardInterrupt):
        print()


def http_get_json(host, port, path, timeout=5):
    url = "http://%s:%d%s" % (host, port, path)
    try:
        with urllib.request.urlopen(url, timeout=timeout) as r:
            raw = r.read().decode("utf-8", "replace")
        return (json.loads(raw) if raw else {}), None
    except Exception as e:
        return None, str(e)


def port_open(host, port, timeout=2.5):
    try:
        s = socket.create_connection((host, port), timeout=timeout)
        s.close()
        return True
    except Exception:
        return False


def run_child(script, extra_args=None):
    cmd = [sys.executable, str(ROOT / script)] + list(extra_args or [])
    print("")
    try:
        rc = subprocess.call(cmd)
    except KeyboardInterrupt:
        print("\n已取消。")
        return 130
    except Exception as e:
        print("[一键工具] 启动 %s 失败: %s" % (script, e))
        return 1
    return rc


def try_adb_host():
    adb = find_adb(None)
    if not adb:
        return "", None, None
    serial = adb_first_device(adb)
    if not serial:
        return adb, None, None
    ip = adb_wlan_ip(adb, serial)
    return adb, serial, ip


def resolve_host(explicit=None, allow_prompt=True, save_prompted=True):
    """按 --host > 环境变量 > 已保存配置 > USB ADB 检测 > 手动输入 的顺序解析设备地址。"""
    if explicit:
        return clean_host(explicit)
    env_host = clean_host(os.environ.get("XIAOZHI_HOST", ""))
    if env_host:
        return env_host
    saved = load_saved_host()
    if saved:
        return saved
    _adb, serial, ip = try_adb_host()
    if serial and ip:
        print("已通过 USB ADB 检测到设备 IP: %s" % ip)
        save_host(ip)
        return ip
    if not allow_prompt:
        return ""
    print("尚未设置设备 IP。")
    host = prompt_for_host()
    if host and save_prompted:
        save_host(host)
        print("已保存默认设备 IP: %s" % host)
    return host


def prompt_for_host():
    try:
        raw = input("请输入设备 IP（例如 192.168.1.100，直接回车取消）: ").strip()
    except (EOFError, KeyboardInterrupt):
        print()
        return ""
    host = clean_host(raw)
    if raw and not host:
        print("IP 格式无效，已取消。")
    return host


# ---------------------------------------------------------------------------
# 设备检查（只读）
# ---------------------------------------------------------------------------

def _fmt_mb(kb):
    try:
        return "%.1f MB" % (float(kb) / 1024.0)
    except Exception:
        return "?"


def _tr_token(tr, tag, cond):
    """执行条件并输出拆分标记，避免 Telnet 回显命令造成误判。"""
    try:
        rc, out = tr.run("if %s; then printf 'XZ'; printf '_%s\\n'; fi" % (cond, tag))
    except Exception:
        return False
    want = "XZ_" + tag
    return any(l.strip() == want for l in (out or "").replace("\r", "").splitlines())


def _tr_count(tr, tag, expr):
    try:
        cmd = "N=$(" + expr + "); printf 'XZ'; printf '_" + tag + "=%s\\n' \"$N\""
        rc, out = tr.run(cmd)
    except Exception:
        return 0
    m = re.search(r"XZ_%s=(\d+)" % re.escape(tag), out or "")
    return int(m.group(1)) if m else 0


def check_device(host):
    host = clean_host(host)
    if not host:
        print("[设备检查] 缺少设备 IP。")
        return 2

    print("\n================ 设备检查 / 诊断 ================")
    print("设备 IP: %s" % host)
    fails = 0
    warns = 0
    wake_hint = False

    # 1) xwebd 系统接口
    sys_data, sys_err = http_get_json(host, HTTP_PORT, "/api/system", 5)
    if sys_data is None:
        print("  [失败] 设备控制台 :%d 无法连接" % HTTP_PORT)
        print("         原因: %s" % sys_err)
        print("         请确认设备已开机联网、与控制台在同一局域网，且 xwebd 正在运行。")
        fails += 1
    else:
        print("  [通过] 设备控制台 :%d 在线" % HTTP_PORT)
        model = sys_data.get("model") or "未知"
        mem_free = sys_data.get("mem_free_kb")
        mem_total = sys_data.get("mem_total_kb")
        disk_free = sys_data.get("disk_free_kb")
        disk_total = sys_data.get("disk_total_kb")
        parts = ["型号 %s" % model]
        if mem_free is not None and mem_total is not None:
            parts.append("内存可用 %s / %s" % (_fmt_mb(mem_free), _fmt_mb(mem_total)))
        if disk_free is not None and disk_total is not None:
            parts.append("存储剩余 %s / %s" % (_fmt_mb(disk_free), _fmt_mb(disk_total)))
        print("         " + " | ".join(parts))
        state_parts = []
        if sys_data.get("battery_cap") is not None:
            state_parts.append("电量 %s%%" % sys_data.get("battery_cap"))
        if sys_data.get("cpu_usage") is not None:
            state_parts.append("CPU 占用 %s%%" % sys_data.get("cpu_usage"))
        state_parts.append("WiFi %s" % ("已连接" if sys_data.get("wifi_connected") else "未连接"))
        print("         " + " | ".join(state_parts))
        if sys_data.get("wifi_connected") is False:
            warns += 1

    # 2) 语音助手
    assistant, a_err = http_get_json(host, HTTP_PORT, "/api/assistant/status", 5)
    if assistant is None:
        print("  [失败] 语音助手 sair 状态获取失败: %s" % a_err)
        fails += 1
    else:
        running = bool(assistant.get("running"))
        state = assistant.get("state") or "未知"
        ver = assistant.get("version") or "未知"
        mark = "通过" if running else "失败"
        print("  [%s] 语音助手 sair: %s | 状态 %s | 版本 %s" % (
            mark, "运行中" if running else "未运行", state, ver))
        if not running:
            fails += 1
        if assistant.get("activated") is False:
            print("  [提示] 小智尚未绑定激活：刷机后请打开 :8080「助手」页获取激活码，到 xiaozhi.me 绑定并关闭 OTA 升级。")
            warns += 1

    # 3) 待机时钟
    clock, c_err = http_get_json(host, CLOCK_PORT, "/api/status", 5)
    if clock is None:
        print("  [警告] 待机时钟 :%d 无法连接（%s）" % (CLOCK_PORT, c_err))
        warns += 1
    else:
        state_map = {
            "normal": "正常桌面",
            "clock": "显示时钟",
            "screen_off": "息屏",
            "settings": "设置界面",
            "message": "消息界面",
            "chat": "微聊界面",
        }
        st = clock.get("state") or "未知"
        st_cn = state_map.get(st, st)
        sleep_on = "开" if clock.get("sleep_mode") else "关"
        low = "是" if clock.get("low_power") else "否"
        print("  [通过] 待机时钟 xclock: 在线 | 状态 %s | 休眠开关 %s | 当前低功耗 %s" % (
            st_cn, sleep_on, low))

    # 4) 插件与眼睛风格
    plugins, _ = http_get_json(host, HTTP_PORT, "/api/plugins", 5)
    if isinstance(plugins, dict) and isinstance(plugins.get("plugins"), list):
        lst = plugins["plugins"]
        online = sum(1 for p in lst if p.get("online"))
        print("  [信息] 内置插件: %d/%d 在线" % (online, len(lst)))
    eyes, _ = http_get_json(host, HTTP_PORT, "/api/plugin/eyes/status", 5)
    if isinstance(eyes, dict) and eyes.get("ok"):
        styles = eyes.get("styles") or []
        print("  [信息] 眼睛风格: 当前 %s | 已安装 %s" % (
            eyes.get("style") or "未知", "、".join(styles) if styles else "无"))

    # 5) 只读深度检查（版本、空间、语音唤醒条件）
    telnet_was_open = port_open(host, TELNET_PORT, 2.5)
    tr = None
    try:
        tr = NetworkTransport(host, TELNET_PORT, HTTP_PORT)
    except Exception as e:
        print("  [提示] 无法建立只读检查连接（%s）；Telnet 未开启时可在 :8080 服务里临时开启，或跳过。" % str(e)[:80])
        tr = None
    if tr is not None:
        print("  [通过] 只读检查连接正常%s" % ("" if telnet_was_open else "（已临时开启 Telnet，检查后会恢复关闭）"))
        try:
            targets = [
                ("sair", "/var/upgrade/sair", ROOT / "device" / "assistant" / "prebuilt" / "sair"),
                ("xclock", "/var/upgrade/clock/xclock", ROOT / "device" / "xclock" / "prebuilt" / "xclock"),
                ("xwebd", "/var/upgrade/xwebd", ROOT / "device" / "xwebd" / "prebuilt" / "xwebd"),
            ]
            for label, remote, local in targets:
                if not local.exists():
                    continue
                rmd5 = tr.md5(remote)
                lmd5 = md5_file(local)
                if rmd5 is None:
                    print("  [警告] %-6s 设备端文件不存在: %s" % (label, remote))
                    warns += 1
                    if label == "sair":
                        fails += 1
                        wake_hint = True
                elif rmd5 == lmd5:
                    print("  [通过] %-6s 与本地包版本一致" % label)
                else:
                    print("  [提示] %-6s 设备与本地包不一致，可执行“一键更新/重装”" % label)
            avail_kb = _tr_count(tr, "AVAIL", "df -k /var/upgrade 2>/dev/null | awk 'NR==2{print $4}'")
            if avail_kb:
                if avail_kb >= 1600:
                    print("  [通过] /var/upgrade 可用空间约 %d KB" % avail_kb)
                else:
                    print("  [警告] /var/upgrade 可用空间仅 %d KB（不足 1600KB，请清理旧备份后重试）" % avail_kb)
                    warns += 1

            # --- 语音唤醒相关只读检查 ---
            prof_ok = _tr_token(tr, "PROF", "test -s /var/upgrade/saveprofile.txt")
            print("  [%s] DUI 授权文件 /var/upgrade/saveprofile.txt" % ("通过" if prof_ok else "需修复"))
            if not prof_ok:
                warns += 1
                wake_hint = True
            if prof_ok and _tr_token(tr, "TMPP", "test -s /tmp/saveprofile.txt"):
                print("  [通过] /tmp/saveprofile.txt 已就绪")
            else:
                print("  [需修复] /tmp/saveprofile.txt 缺失或未复制（旧固件语音唤醒会失败）")
                warns += 1
                wake_hint = True
            if not _tr_token(tr, "TSHP", "grep -qF 'saveprofile.txt /tmp/saveprofile.txt' /var/upgrade/test.sh 2>/dev/null"):
                print("  [需修复] /var/upgrade/test.sh 缺少开机复制 saveprofile 启动行")
                warns += 1
                wake_hint = True

            rc, out = tr.run("md5sum /var/upgrade/libsair_asr.so 2>/dev/null")
            lib_md5 = ""
            for ln in out.splitlines():
                m = re.match(r"^([0-9a-f]{32})\s+/var/upgrade/libsair_asr.so", ln.strip())
                if m:
                    lib_md5 = m.group(1)
                    break
            if lib_md5 == "abd002f7a873d03860933588f6e08572":
                print("  [通过] /var/upgrade/libsair_asr.so 兼容补丁已就绪")
            else:
                rc, pat = tr.run("dd if=/usr/lib/libsair_asr.so bs=1 skip=8816 count=4 2>/dev/null | md5sum")
                pat_md5 = ""
                for ln in pat.splitlines():
                    m = re.match(r"^([0-9a-f]{32})\b", ln.strip())
                    if m:
                        pat_md5 = m.group(1)
                        break
                if pat_md5 == "8eb8bd958345bd33bb8b4b0d5a5a9d8d":
                    print("  [需修复] /var/upgrade/libsair_asr.so 兼容补丁未生成（可运行异常修复）")
                else:
                    print("  [警告] 原厂 libsair_asr.so 与已知版本不同（无法自动打补丁），如旧固件唤醒异常请联系适配")
                warns += 1
                wake_hint = True

            rc, out = tr.run("/var/upgrade/wakecfg show 2>/dev/null")
            main_w, custom_w = "", ""
            for ln in out.splitlines():
                m = re.search(r"^\s*MAIN_WAKE_WORD\s*=\s*\[([^\]]*)\]", ln)
                if m:
                    main_w = m.group(1).strip()
                m = re.search(r"^\s*CUSTOM_WAKE_WORD\s*=\s*\[([^\]]*)\]", ln)
                if m:
                    custom_w = m.group(1).strip()
            if main_w:
                print("  [通过] 唤醒词配置: 主[%s]%s" % (main_w, (" 自定义[%s]" % custom_w) if custom_w else ""))
            else:
                print("  [需修复] 未读取到主唤醒词配置（可用异常修复恢复默认：智伴智伴）")
                warns += 1
                wake_hint = True

            if _tr_token(tr, "WAKER", "test -f /usr/local/resource/duilite/wakeup.bin"):
                print("  [通过] 本地唤醒模型 wakeup.bin 存在")
            else:
                print("  [警告] 未找到 /usr/local/resource/duilite/wakeup.bin（固件资源可能不同，语音唤醒可能不可用）")
                warns += 1
                wake_hint = True

            rc, out = tr.run("grep -a -E 'asr_engine_init|decrypt device profile|deviceProfile|productKey|启动唤醒检测|唤醒检测已启动' /var/upgrade/xiaozhi.log 2>/dev/null | tail -n 3")
            log_lines = [l.strip() for l in out.splitlines()
                         if l.strip() and "__INST" not in l and "grep -a -E" not in l
                         and "xiaozhi.log" not in l]
            if log_lines:
                for l in log_lines[-2:]:
                    print("  [日志] " + l[:140])
                if any(("asr_engine_init失败" in l or "decrypt device profile failed" in l or "deviceProfile" in l) for l in log_lines):
                    print("  [需修复] 日志显示语音唤醒/ASR 授权初始化异常")
                    warns += 1
                    wake_hint = True
            else:
                print("  [提示] 日志中未找到语音唤醒/ASR 相关记录（可刷机/重启后再看）")

            bind_n = _tr_count(tr, "BIND", "awk '($1==\"/dev/nand0p5\" || $1 ~ /^\\/var\\/upgrade\\//) && $2!=\"/var/upgrade\" && $2 !~ /^\\/usr\\/local\\/resource\\/say_hi_wav\\// && $2 !~ /^\\/usr\\/local\\/resource\\/swf\\// && $2 !~ /^\\/usr\\/local\\/resource\\/launcher\\// && $2 !~ /^\\/usr\\/lib\\/(after_sales|enshrine|recommand|evaluation)\\.so$/ {n++} END{print n+0}' /proc/mounts 2>/dev/null")
            if bind_n > 0:
                print("  [警告] 检测到 %d 个旧插件绑定挂载（可能来自之前安装的其他改造版本，建议重装/重启清理）" % bind_n)
                warns += 1
            if _tr_token(tr, "OLDWX", "[ -f /var/upgrade/mqtt_handle ] || [ -f /var/upgrade/mqtt_handle.bin ]"):
                print("  [警告] 检测到旧的自定义 mqtt_handle 外壳（可能引起看门狗重启，建议重装/异常修复）")
                warns += 1
        except Exception as e:
            print("  [警告] 只读深度检查部分失败: %s" % e)
            warns += 1
        finally:
            try:
                tr.close()
            except Exception:
                pass
    if not telnet_was_open:
        try:
            req = urllib.request.Request(
                "http://%s:%d/api/services/toggle" % (host, HTTP_PORT),
                data=json.dumps({"service": "telnet", "action": "disable"}).encode("utf-8"),
                headers={"Content-Type": "application/json"}, method="POST")
            urllib.request.urlopen(req, timeout=4).read()
        except Exception:
            pass

    print("-" * 48)
    if wake_hint:
        print("提示：语音唤醒检查发现异常，可运行一键工具「3. 异常修复 → 语音唤醒」自动诊断修复（只诊断可加 --dry-run）。")
    if fails == 0:
        if warns:
            print("检查结果：设备基本正常（有 %d 项提示，请留意上面标注）。" % warns)
        else:
            print("检查结果：设备正常（建议定期检查可用空间和版本）。")
        return 0
    print("检查结果：发现 %d 项异常，请根据上面提示排查；若无从下手，请把以上检查结果截图反馈。" % fails)
    return 1


def interactive_install():
    print("\n================ 一键刷机（新手向导） ================")
    print("适用：第一次刷机 / 完整重装 / 设备之前装过其他类似插件")
    print("流程：检查安装包 -> 连接设备 -> 清空旧改造回原厂状态 -> 刷入标准组件 -> 自动重启 -> 打开控制台\n")

    # 1) 本地安装包完整性检查
    profile = None
    try:
        from install import SAVEPROFILE_CANDIDATES
        for p in SAVEPROFILE_CANDIDATES:
            if p.exists() and p.stat().st_size > 0:
                profile = p
                break
    except Exception:
        pass
    if profile is None:
        print("[×] 安装包不完整：缺少 saveprofile.txt（旧固件语音唤醒授权必需）。")
        print("    请重新解压完整分享包 xiaozhi-zhiban.zip，不要只复制其中几个文件。")
        print("    正常解压后，根目录应同时看到 tool.bat 和 saveprofile.txt。")
        return
    required = [
        ROOT / "device" / "assistant" / "prebuilt" / "sair",
        ROOT / "device" / "xwebd" / "prebuilt" / "xwebd",
        ROOT / "device" / "xclock" / "prebuilt" / "xclock",
        ROOT / "device" / "xclock" / "xclock.conf",
    ]
    missing = [p.name for p in required if not p.exists()]
    if missing:
        print("[×] 安装包不完整，缺少：%s" % "、".join(missing))
        print("    请重新解压完整分享包后再试。")
        return
    print("[√] 本地安装包检查通过（含 saveprofile.txt）")

    # 2) 自动选择连接方式：优先 USB ADB，其次无线
    adb, serial, adb_ip = try_adb_host()
    host = None
    if adb and serial:
        print("[√] 已检测到 USB 连接的智伴设备，将使用 USB ADB 刷机（更稳定，无需输入 IP）")
    else:
        if adb:
            print("[提示] 未检测到 USB ADB 设备；如果这是首次刷机，请插好 USB 数据线并安装驱动/允许调试。")
        else:
            print("[提示] 未找到 adb；首次刷机需要完整平台工具目录。")
        print("将尝试无线刷机（要求设备已联网且运行过本工具/控制台）。")
        host = resolve_host()
        if not host:
            print("已取消：请连接 USB 数据线，或输入设备 IP 后重试。")
            return
        if not port_open(host, HTTP_PORT, 2.5):
            print("无法访问设备控制台 http://%s:%d/。" % (host, HTTP_PORT))
            print("首次刷机（设备还是原厂/没有 xwebd）必须使用 USB ADB 数据线连接电脑。")
            return
        save_host(host)

    print("\n即将执行一键刷机（原厂化清理后再刷；仅首次安装/完整重装/恢复原厂需要）：")
    print("  - 日常升级 xclock/launcher/插件请改用 2「一键更新」或设备网页「系统→检查更新」，无需刷机")
    print("  - 卸载旧插件绑定挂载、停止旧辅助服务、清空 /var/upgrade 旧改造/旧插件/旧配置/旧日志")
    print("  - 不创建备份；旧歌曲、微聊记录、旧小智/MCP 配置会被清除，刷完后按教程重新绑定和设置")
    print("  - 只清空 /var/upgrade 用户改造分区，不会重写原厂只读系统/内核")
    print("  - 完成后自动重启设备，并尝试自动打开控制台网页")
    print("  （如必须保留旧数据，可在命令行使用 install.py --host <IP> --keep-data）\n")
    if not ask_yes_no("确认开始一键刷机（将清空旧改造且不备份）？", True):
        print("已取消安装。")
        return

    extra = []
    if host:
        extra += ["--host", host]
    rc = run_child("install.py", extra)
    if rc == 0:
        print("\n[√] 一键刷机完成！")
        print("刷机后请按顺序完成（详见《一键安装使用教程》）：")
        print("  1. 打开设备控制台 http://<设备IP>:8080/ →「助手」页查看激活码")
        print("  2. 到 https://xiaozhi.me 绑定设备，并关闭 OTA 升级")
        print("  3. 在小智平台/助手页确认唤醒词与角色设置；测试说“智伴智伴/小智小智/你好小智”")
        print("  4. 如语音无法唤醒：重新打开 tool.bat，选 3「异常修复 → 语音唤醒」")
    else:
        print("\n[×] 一键刷机未完成（退出码 %s）。" % rc)
        print("请查看上方红色/英文错误提示；不要反复拔插，先保留设备连接后再试一次。")


def interactive_update():
    print("\n[更新] 无线一键更新（无需电脑刷机、无需重新刷固件）")
    print("流程：退出休眠 -> 等待空闲 -> 仅上传有变化的组件 -> xclock/launcher 更新 -> sair 热更新 -> 重启 xwebd -> 恢复休眠。")
    print("说明：xclock/sair/xwebd 热更新；launcher 更新后下次重启设备生效（不重启也能继续用）。")
    print("日常也可直接在设备网页 http://<设备IP>:8080/ →「系统」→「检查更新 / 更新全部」完成更新。\n")
    host = resolve_host()
    if not host:
        print("已取消：没有可用的设备 IP。")
        return
    print("目标设备: %s" % host)
    print("  1. 仅检查差异（dry-run，不修改设备）")
    print("  2. 立即无线更新（不刷机；launcher 更新后重启生效）")
    print("  0. 返回主菜单")
    try:
        sel = input("请选择 [2]: ").strip()
    except (EOFError, KeyboardInterrupt):
        print()
        return
    if sel in ("0", "q", "Q"):
        return
    if sel in ("1", "d", "dry", "dry-run"):
        extra = ["--host", host, "--dry-run"]
    else:
        extra = ["--host", host]
    save_host(host)
    rc = run_child("upgrade.py", extra)
    if rc == 0:
        print("\n[一键工具] 更新流程完成。")
        print("提示：如上方日志出现「launcher 已更新」，请在方便时重启一次设备（约 20-40 秒恢复）使其生效；不重启不影响当前使用。")
    else:
        print("\n[一键工具] 更新未完成（退出码 %s），请查看上方日志。" % rc)


def interactive_repair():
    print("\n================ 异常修复 ================")
    print("  1. 语音唤醒没反应 / asr_engine_init失败（旧固件 DUI 授权）")
    print("  2. 固件反复重启 / 开机循环（进入安全模式恢复）")
    print("  0. 返回")
    try:
        sel = input("请选择 [1]: ").strip()
    except (EOFError, KeyboardInterrupt):
        print()
        return
    if sel in ("0", "q", "Q"):
        return
    if sel in ("", "1"):
        mode = "wake"
        print("\n[语音唤醒修复] 旧固件 asr_engine_init失败 / DUI 授权兼容")
        print("先只读诊断 saveprofile.txt、补丁 libsair_asr.so、/tmp 授权文件、test.sh 和 sair 版本，")
        print("确认后自动修复；支持 USB ADB 或无线连接。\n")
    elif sel == "2":
        mode = "reboot"
        print("\n[固件反复重启修复] 开机循环 / 自动回退安全模式")
        print("先只读检查 boot_watchdog 恢复记录、短命启动计数、启动脚本和日志；")
        print("确认后停用自定义 sair / mqtt_handle，重置最小安全启动脚本并保留 xwebd/ADB。\n")
    else:
        print("无效选项，已返回。")
        return

    adb, serial, _adb_ip = try_adb_host()
    host = None
    if adb and serial:
        print("检测到已连接的 USB ADB 设备。")
        ans = ask_yes_no("使用 USB ADB 直接连接？（选否则输入设备 IP 无线连接）", True)
        if ans is None:
            return
        if not ans:
            host = resolve_host()
            if not host:
                print("已取消：没有可用的设备 IP。")
                return
    else:
        host = resolve_host()
        if not host:
            print("已取消：请连接 USB ADB，或输入设备 IP 后重试。")
            return

    extra = ["--mode", mode]
    if host:
        extra += ["--host", host]
        save_host(host)
    rc = run_child("repair.py", extra)
    if rc == 0:
        print("\n[一键工具] 异常修复流程完成。")
    else:
        print("\n[一键工具] 异常修复未完成（退出码 %s），请查看上方提示。" % rc)


# ---------------------------------------------------------------------------
# 帮助 / 主菜单
# ---------------------------------------------------------------------------

def print_help():
    print("""
================ 小智·智伴 一键工具 帮助 ================

新手只需要记住 3 步：
  1. 解压完整分享包（根目录应同时有 tool.bat 和 saveprofile.txt）
  2. 设备开机后用 USB 数据线连电脑（首次刷机必需），双击 tool.bat
  3. 选 1「一键刷机」，等设备自动重启并打开控制台网页
  刷完后到控制台 http://<设备IP>:8080/ →「助手」页复制激活码，
  到 https://xiaozhi.me 绑定并关闭 OTA 升级，然后测试唤醒词。

菜单说明：
  1. 一键刷机（首次安装 / 完整重装）
     自动完成：安装包检查 → 连接设备 → 检查旧改造环境 → 卸载旧插件挂载、
      清空 /var/upgrade 到原厂状态（不备份旧数据/旧插件）→ 部署 xwebd / sair / xclock /
      插件 / 启动项 → 自动重启 → 打开网页。
     首次刷机/设备没有 xwebd 必须用 USB；已装过本工具的可输入 IP 无线刷机。
     设备之前装过其他类似插件也没关系：会被清掉再刷标准组件，不会重写原厂只读系统/内核；
     旧歌曲/微聊/旧配置会被清除，刷完按教程重新绑定；如必须保留数据可命令行加 --keep-data。

  2. 一键更新（无线更新，不用刷机）
     只上传有变化的核心组件：xclock / launcher / sair / xwebd / 插件等。
     xclock、sair、xwebd 在线热更新；launcher 更新后重启设备一次生效（不重启也能继续用）。
     先选择“仅检查差异”可只读对比。
     也可以在设备网页 http://<设备IP>:8080/ →「系统」→「检查更新 / 更新全部」一键完成；
     只有首次安装、完整重装或恢复原厂时才需要选 1「一键刷机」。

  3. 异常修复
     - 1 语音唤醒没反应（asr_engine_init失败/DUI 授权）：检查并补齐 saveprofile、
       补丁 libsair_asr.so、/tmp 授权文件、test.sh 启动项、唤醒词配置与最近日志。
     - 2 固件反复重启/开机循环：检查启动日志并进入安全模式，保留控制台/ADB 后恢复稳定。

  4. 设备检查 / 诊断（只读）
     检查连接、sair/xclock/xwebd 版本、空间、插件、唤醒授权文件、唤醒词、旧绑定挂载等。
     语音唤醒异常时，把这一页或异常修复页的结果截图发给分享者即可排查；不泄露激活码。

  5. 设置设备 IP
     会记住这台设备的 IP，后续检查/更新自动使用。

  6. 帮助
     显示本说明。

  0. 退出

命令行：
  python tool.py install [install.py 参数...]           # 一键刷机
  python tool.py update --host <设备IP> [--dry-run]     # 无线更新
  python tool.py check --host <设备IP>                  # 设备检查/诊断
  python tool.py repair --host <设备IP> [--mode wake|reboot] [--dry-run] [--yes] [--reboot]
  python tool.py fix-wake --host <设备IP> --dry-run     # 旧命令，等价 wake 诊断
  python tool.py help

刷机后必做设置：
  1) 控制台 :8080 →「助手」：查看激活码（每次激活码不同，不要发到群里）
  2) 登录 xiaozhi.me → 添加设备 → 输入激活码 → 关闭 OTA 升级
  3) 助手页/平台配置唤醒词、角色与 MCP；默认唤醒词：智伴智伴 / 小智小智 / 你好小智
  4) 测试语音唤醒；无反应时运行「3. 异常修复 → 语音唤醒」再重启测试
""")


def menu_loop():
    while True:
        host = load_saved_host()
        print("\n================================================")
        print("            小智·智伴 一键工具")
        print("================================================")
        print("  当前设备：%s" % (host if host else "未设置（首次操作时会提示输入）"))
        print("------------------------------------------------")
        print("  1. 一键刷机（新手推荐：首次安装 / 完整重装）")
        print("  2. 一键更新（无线热升级，无需重启设备）")
        print("  3. 异常修复（语音唤醒没反应 / 固件反复重启）")
        print("  4. 设备检查 / 诊断（只读，查看状态与唤醒条件）")
        print("  5. 设置设备 IP")
        print("  6. 帮助")
        print("  0. 退出")
        print("------------------------------------------------")
        try:
            choice = input("请输入序号并回车: ").strip()
        except (EOFError, KeyboardInterrupt):
            print("\n已退出。")
            return 0
        if choice == "1":
            interactive_install()
            pause_return()
        elif choice == "2":
            interactive_update()
            pause_return()
        elif choice == "3":
            interactive_repair()
            pause_return()
        elif choice == "4":
            h = resolve_host()
            if h:
                check_device(h)
            pause_return()
        elif choice == "5":
            old = load_saved_host()
            if old:
                print("当前设备 IP: %s" % old)
            new_host = prompt_for_host()
            if new_host:
                if save_host(new_host):
                    print("已保存默认设备 IP: %s" % new_host)
                else:
                    print("保存失败，请检查用户目录写入权限。")
            else:
                print("未修改设备 IP。")
            pause_return()
        elif choice == "6":
            print_help()
            pause_return()
        elif choice in ("0", "q", "Q", "exit", "quit"):
            print("已退出，再见。")
            return 0
        elif choice == "":
            continue
        else:
            print("无效选项：%s，请输入 0-6 的数字。" % choice)


def extract_host_arg(argv):
    for i, a in enumerate(argv):
        if a == "--host" and i + 1 < len(argv):
            return clean_host(argv[i + 1])
        if a.startswith("--host="):
            return clean_host(a.split("=", 1)[1])
    return ""


def cli_main(argv):
    if not argv:
        return menu_loop()
    cmd = argv[0].lower()
    rest = argv[1:]
    if cmd in ("help", "-h", "--help"):
        print_help()
        return 0
    if cmd == "check":
        host = extract_host_arg(rest) or resolve_host()
        if not host:
            print("[设备检查] 缺少设备 IP，请使用：python tool.py check --host <设备IP>")
            return 2
        return check_device(host)
    if cmd == "update":
        host = extract_host_arg(rest)
        if host:
            save_host(host)
            # 统一规范 --host 参数中的地址
            for i, a in enumerate(rest):
                if a == "--host" and i + 1 < len(rest):
                    rest[i + 1] = host
                elif a.startswith("--host="):
                    rest[i] = "--host=" + host
        else:
            host = resolve_host()
            if not host:
                print("[更新] 缺少设备 IP，请使用：python tool.py update --host <设备IP>")
                return 2
            rest = ["--host", host] + rest
        return run_child("upgrade.py", rest)
    if cmd in ("repair", "abnormal"):
        host = extract_host_arg(rest)
        if host:
            save_host(host)
            for i, a in enumerate(rest):
                if a == "--host" and i + 1 < len(rest):
                    rest[i + 1] = host
                elif a.startswith("--host="):
                    rest[i] = "--host=" + host
        else:
            env_host = clean_host(os.environ.get("XIAOZHI_HOST", ""))
            saved = load_saved_host()
            auto_host = env_host or saved
            if auto_host:
                rest = ["--host", auto_host] + rest
        return run_child("repair.py", rest)
    if cmd in ("fix-wake", "fixwake", "repair-wake", "wake"):
        host = extract_host_arg(rest)
        if host:
            save_host(host)
            for i, a in enumerate(rest):
                if a == "--host" and i + 1 < len(rest):
                    rest[i + 1] = host
                elif a.startswith("--host="):
                    rest[i] = "--host=" + host
        else:
            env_host = clean_host(os.environ.get("XIAOZHI_HOST", ""))
            saved = load_saved_host()
            auto_host = env_host or saved
            if auto_host:
                rest = ["--host", auto_host] + rest
        if "--mode" not in rest and not any(a.startswith("--mode=") for a in rest):
            rest = ["--mode", "wake"] + rest
        return run_child("repair.py", rest)
    if cmd == "install":
        host = extract_host_arg(rest)
        if host:
            for i, a in enumerate(rest):
                if a == "--host" and i + 1 < len(rest):
                    rest[i + 1] = host
                elif a.startswith("--host="):
                    rest[i] = "--host=" + host
            save_host(host)
        return run_child("install.py", rest)
    if cmd in ("set-host", "host"):
        host = prompt_for_host()
        if not host:
            return 1
        if save_host(host):
            print("已保存默认设备 IP: %s" % host)
            return 0
        print("保存失败。")
        return 1
    print("未知命令：%s" % argv[0])
    print_help()
    return 2


if __name__ == "__main__":
    try:
        sys.exit(cli_main(sys.argv[1:]))
    except KeyboardInterrupt:
        print("\n已取消。")
        sys.exit(130)
    except Exception as e:
        print("[一键工具] 运行失败: %s" % e)
        sys.exit(1)
