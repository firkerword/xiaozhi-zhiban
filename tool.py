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
  1. 安装：首次安装 / 完整重装（调用 install.py，支持 USB ADB 或无线）
  2. 更新：日常无线热升级（调用 upgrade.py，无需重启设备）
  3. 设备检查：只读检查连接、版本、运行状态、插件、空间等
  4. 帮助：使用说明与常见问题
  5. 设置设备 IP：保存默认设备地址，下次自动使用
  6. 异常修复：语音唤醒没反应 / 固件反复重启（调用 repair.py）
  0. 退出
"""

import json
import os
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


def check_device(host):
    host = clean_host(host)
    if not host:
        print("[设备检查] 缺少设备 IP。")
        return 2

    print("\n================ 设备检查 ================")
    print("设备 IP: %s" % host)
    fails = 0
    warns = 0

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

    # 5) Telnet 只读对比（版本/空间）
    if port_open(host, TELNET_PORT, 2.5):
        print("  [通过] Telnet :%d 可连接" % TELNET_PORT)
        tr = None
        try:
            tr = NetworkTransport(host, TELNET_PORT, HTTP_PORT)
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
                elif rmd5 == lmd5:
                    print("  [通过] %-6s 与本地仓库版本一致" % label)
                else:
                    print("  [提示] %-6s 设备与本地仓库不一致，可执行“更新”" % label)
            rc, out = tr.run("df -k /var/upgrade | tail -n 1")
            try:
                parts = out.strip().split()
                avail_kb = int(parts[-3])
                if avail_kb >= 1600:
                    print("  [通过] /var/upgrade 可用空间约 %d KB" % avail_kb)
                else:
                    print("  [警告] /var/upgrade 可用空间仅 %d KB（不足 1600KB，更新前请清理）" % avail_kb)
                    warns += 1
            except Exception:
                pass
        except Exception as e:
            print("  [警告] Telnet 只读检查失败: %s" % e)
            warns += 1
        finally:
            if tr is not None:
                tr.close()
    else:
        print("  [提示] Telnet :%d 未开放，跳过版本/空间对比（不影响日常使用）" % TELNET_PORT)

    print("-" * 42)
    if fails == 0:
        if warns:
            print("检查结果：设备基本正常（有 %d 项提示，请留意上面标注）。" % warns)
        else:
            print("检查结果：设备正常（建议定期检查可用空间和版本）。")
        return 0
    print("检查结果：发现 %d 项异常，请根据上面提示排查。" % fails)
    return 1


# ---------------------------------------------------------------------------
# 安装 / 更新
# ---------------------------------------------------------------------------

def interactive_install():
    print("\n[安装] 首次安装 / 完整重装")
    print("将部署或覆盖 xwebd、sair、xclock、本地微聊、菜单插件及启动项。")
    print("首次安装（设备还没有 xwebd）必须使用 USB ADB；已装 xwebd 可无线安装。\n")

    adb, serial, adb_ip = try_adb_host()
    use_adb = False
    host = None

    if adb and serial:
        print("检测到已连接的 USB ADB 设备，安装速度更快、更稳定。")
        ans = ask_yes_no("使用 USB ADB 安装？", True)
        if ans is None:
            return
        use_adb = bool(ans)
    else:
        if adb:
            print("已找到 adb，但当前没有在线 USB 设备。")
            print("若这是首次安装（设备还没有 xwebd），请检查 USB 数据线/驱动，并在设备上允许 USB 调试。")
        else:
            print("未找到 adb（请确认仓库 platform-tools 目录完整）。")
        print("将尝试无线安装（要求设备已运行 xwebd）。\n")

    if not use_adb:
        host = resolve_host()
        if not host:
            print("已取消安装：需要输入设备 IP，或连接 USB ADB 后重试。")
            return
        for attempt in range(3):
            print("目标设备 IP: %s（无线安装要求设备已运行 xwebd，端口 %d）" % (host, HTTP_PORT))
            if port_open(host, HTTP_PORT, 2.5):
                break
            print("无法连接设备 xwebd: http://%s:%d/" % (host, HTTP_PORT))
            print("可能原因：使用了上次保存的旧 IP / 设备 IP 已变化、电脑与设备不在同一局域网，")
            print("          或设备尚未安装 xwebd（首次安装必须使用 USB ADB）。")
            if attempt >= 2:
                print("无线安装已取消：请先设置正确的设备 IP，或改用 USB ADB 连接。")
                return
            if not ask_yes_no("是否重新输入设备 IP？", True):
                print("已取消安装。")
                return
            new_host = prompt_for_host()
            if not new_host:
                print("已取消安装。")
                return
            host = new_host
            save_host(host)
        if not port_open(host, TELNET_PORT, 2.5):
            print("设备 xwebd 在线，但 Telnet :%d 未开放；安装脚本会尝试通过 xwebd 接口临时开启后重连。" % TELNET_PORT)

    want_reboot = ask_yes_no("安装完成后自动重启设备使新文件生效？", True)
    if want_reboot is None:
        return
    if not ask_yes_no("确认开始安装/重装？", True):
        print("已取消安装。")
        return

    extra = []
    if host:
        extra += ["--host", host]
    if not want_reboot:
        extra += ["--no-reboot"]
    rc = run_child("install.py", extra)
    if rc == 0:
        print("\n[一键工具] 安装流程完成。")
        if host:
            save_host(host)
    else:
        print("\n[一键工具] 安装未完成（退出码 %s）。" % rc)


def interactive_update():
    print("\n[更新] 无线热升级（无需重启设备）")
    print("流程：退出休眠 -> 等待空闲 -> 仅上传有变化的组件 -> sair 热更新 -> 重启 xwebd -> 恢复休眠。\n")
    host = resolve_host()
    if not host:
        print("已取消：没有可用的设备 IP。")
        return
    print("目标设备: %s" % host)
    print("  1. 仅检查差异（dry-run，不修改设备）")
    print("  2. 立即热升级（无线升级，不重启设备）")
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

入口：
  Windows：双击 tool.bat，或在本目录执行 python tool.py
           tool.bat 会自动检测 Python 3.8+；如果未安装，会从华为云国内镜像
           https://mirrors.huaweicloud.com/python/ 自动下载并静默安装（仅当前用户），
           安装完成后自动进入本工具。
  Linux/macOS：python3 tool.py

  安装完成（设备重启上线后）或无线更新完成后，会自动打开电脑浏览器进入 Web 控制页面；
  如不想自动弹窗，可在命令行加 --no-open 或设置环境变量 XIAOZHI_NO_OPEN=1。

菜单说明：
  1. 安装
     首次安装或完整重装。会自动备份旧文件、部署 xwebd/sair/xclock/
     本地微聊/菜单插件并修补启动项。首次安装需要 USB ADB；已装 xwebd
     的设备也可以无线安装。安装完成后会询问是否自动重启。

  2. 更新
     日常无线热升级，不需要重启设备。支持两种模式：
       - 仅检查差异：只对比 MD5，不修改设备
       - 立即热升级：只上传有变化的组件，自动处理休眠与 sair 热更新

  3. 设备检查
     只读检查，不会修改设备。包括：
       - 设备控制台、语音助手、待机时钟是否在线
       - 内存/存储/电量/CPU/WiFi 状态
       - 内置插件与眼睛风格状态
       - 设备端 sair/xclock/xwebd 是否与本地仓库一致
       - /var/upgrade 可用空间是否足够更新

  4. 帮助
     显示本说明。

  5. 设置设备 IP
     保存默认设备地址（只记录 IP），下次检查/更新自动使用。
     也可以用环境变量 XIAOZHI_HOST 指定设备 IP。

  6. 异常修复
     包含两类常见异常：
       - 语音唤醒没反应（旧固件 DUI 授权）：适用 asr_engine_init失败、
         decrypt device profile failed、deviceProfile or productKey is needed；
         自动检查 saveprofile.txt、补丁版 libsair_asr.so、/tmp 授权文件、
         test.sh 开机复制项、sair 版本和最近日志，确认后自动修复。
       - 固件反复重启 / 开机循环：检查 boot_watchdog 恢复记录、短命启动计数、
         启动脚本和日志；确认后停用自定义 sair / mqtt_handle，重置最小安全
         启动脚本（保留 xwebd/telnet/ADB/memwatch），恢复后再安装/更新最新版。
         修复过程断线会自动等待设备重新上线并重试（--wait 可调等待秒数）。

  0. 退出
     退出工具。

命令行用法（适合脚本自动化）：
  python tool.py install [install.py 的参数...]
  python tool.py update --host <设备IP> [--dry-run] [--force]
  python tool.py check  --host <设备IP>
  python tool.py repair --host <设备IP> [--mode wake|reboot] [--dry-run] [--yes] [--reboot] [--wait 90]
  python tool.py fix-wake --host <设备IP> [--dry-run] [--yes] [--reboot]
  python tool.py help

设备控制台：
  http://<设备IP>:8080/    （状态、插件、助手设置、文件、日志）
  http://<设备IP>:8090/    （时钟风格、时间、休眠等待等）
  http://<设备IP>:8095/    （本地微聊）

常见问题：
  - 连接不上设备：确认设备与电脑在同一局域网，可用浏览器打开
    http://<设备IP>:8080/ 测试；首次安装请用 USB 数据线连接。
  - 更新提示空间不足：请先清理设备 /var/upgrade 中的旧备份或临时文件。
  - 首次安装菜单插件后：请按提示依次点击菜单确认入口，避免自动回滚。
  - 升级详细说明与手动回滚：查看 docs/UPGRADE.md。
""")


def menu_loop():
    while True:
        host = load_saved_host()
        print("\n================================================")
        print("            小智·智伴 一键工具")
        print("================================================")
        print("  当前设备：%s" % (host if host else "未设置（首次操作时会提示输入）"))
        print("------------------------------------------------")
        print("  1. 安装（首次安装 / 完整重装）")
        print("  2. 更新（无线热升级，无需重启设备）")
        print("  3. 设备检查（连接、版本、运行状态）")
        print("  4. 帮助")
        print("  5. 设置设备 IP")
        print("  6. 异常修复")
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
            h = resolve_host()
            if h:
                check_device(h)
            pause_return()
        elif choice == "4":
            print_help()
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
            interactive_repair()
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
