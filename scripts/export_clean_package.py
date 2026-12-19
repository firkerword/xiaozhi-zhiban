#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成可分享的干净安装包 zip（排除个人数据/日志/运行缓存，可选附带 saveprofile.txt）。

用法（在仓库根目录或任意目录）：
  python scripts/export_clean_package.py
  python scripts/export_clean_package.py --output D:\\share\\xiaozhi-clean.zip
  python scripts/export_clean_package.py --saveprofile C:\\Users\\xxx\\Desktop\\saveprofile.txt

说明：
- saveprofile.txt 是 DUI 授权 profile，包含时请勿发到公开群/公开仓库；
- 不会打包 .client_id、.ws_config、.mcp_endpoint、.xiaozhi_sair、config_nand0p3.bak、
  日志、聊天记录、device_id、lanchat 配置、备份目录等；
- 默认附带同目录的《一键安装使用教程.html》《hassbian分享帖.txt》（如果存在）。
"""
import argparse
import fnmatch
import os
import sys
import time
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SAVEPROFILE_CANDIDATES = [
    ROOT / "saveprofile.txt",
    ROOT / "device" / "assistant" / "resources" / "saveprofile.txt",
    ROOT / "device" / "assistant" / "saveprofile.txt",
]

EXCLUDE_DIRS = {
    ".git", "__pycache__", "dist", "build", "toolchain", ".idea", ".vscode",
    "install_backup_20261216-231846",
}
EXCLUDE_FILE_PATTERNS = [
    "*.pyc", "*.pyo", "*.log", "*.log.old", "*.swp", "*.swo", "*~",
    "Thumbs.db", ".DS_Store",
    ".client_id", ".ws_config", ".mcp_endpoint", ".xiaozhi_sair",
    ".xiaozhi_version", ".upload_pid", ".boot_*", ".watchdog_triggered",
    "client_id", "config_nand0p3.bak", "boot_events*", "charge_log.csv",
    "lowbattery.log", "battery_reminder.log", "poweroff_guard.log",
    "crash.log", "xiaozhi.log", "xwebd.log", "wxbridge.log", "clock.log",
    "xwplug.log", "memwatch.log", "xwebd_persist.conf", "xwplug_*.conf",
    "xwplug_eyes.conf", "device_id", "lanchat.conf", "lanchat_state.conf",
    "admin_pass", "sair.pid", "saveprofile.txt",
    "menu_plugin.ok", "menu_plugin.try", "menu_plugin2.try", "menu_plugin3.try",
    "menu_plugin2_*.ok", "menu_plugin3_*.ok",
    ".eyes_*.list", ".install_*", ".upgrade_*", "test.sh.bak*",
    "*.bak", "*.bak_*",
]
EXCLUDE_PATH_PARTS = [
    "mnt/udisk/wechat", "wechat/original", "lanchat",
]


def excluded(rel: Path) -> bool:
    parts = rel.parts
    if any(p in EXCLUDE_DIRS for p in parts):
        return True
    s = rel.as_posix()
    if any(x in s for x in EXCLUDE_PATH_PARTS):
        return True
    name = rel.name
    return any(fnmatch.fnmatch(name, pat) for pat in EXCLUDE_FILE_PATTERNS)


def main():
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    ap = argparse.ArgumentParser(description="导出干净的智伴安装包 zip")
    ap.add_argument("--output", help="输出 zip 路径（默认桌面 xiaozhi-zhiban-clean-时间.zip）")
    ap.add_argument("--saveprofile", help="可选：DUI saveprofile.txt 路径（不指定则自动检测）")
    ap.add_argument("--no-docs", action="store_true", help="不附带本地教程 html / 分享帖 txt")
    ap.add_argument("--prefix", default="xiaozhi-zhiban-clean", help="压缩包内顶层目录名")
    args = ap.parse_args()

    profile = None
    if args.saveprofile:
        p = Path(args.saveprofile).expanduser()
        if not p.exists():
            print("saveprofile 文件不存在: %s" % p)
            return 2
        profile = p
    else:
        for p in SAVEPROFILE_CANDIDATES:
            if p.exists():
                profile = p
                break

    desktop = Path.home() / "Desktop"
    if not desktop.is_dir():
        desktop = ROOT / "dist"
    if args.output:
        out = Path(args.output).expanduser()
    else:
        out = desktop / ("%s-%s.zip" % (args.prefix, time.strftime("%Y%m%d-%H%M%S")))
    out.parent.mkdir(parents=True, exist_ok=True)

    files = []
    for dp, dn, fs in os.walk(ROOT):
        dn[:] = [d for d in dn if d not in EXCLUDE_DIRS]
        base = Path(dp)
        for fn in fs:
            p = base / fn
            rel = p.relative_to(ROOT)
            if excluded(rel):
                continue
            files.append((p, rel))

    docs = []
    if not args.no_docs:
        parent = ROOT.parent
        for name in ("一键安装使用教程.html", "hassbian分享帖.txt"):
            p = parent / name
            if p.exists():
                docs.append((p, Path(name)))

    tmp = out.with_suffix(out.suffix + ".tmp")
    with zipfile.ZipFile(tmp, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        for p, rel in sorted(files, key=lambda x: x[1].as_posix()):
            z.write(p, (Path(args.prefix) / rel).as_posix())
        for p, rel in docs:
            z.write(p, (Path(args.prefix) / rel).as_posix())
        if profile is not None:
            z.write(profile, (Path(args.prefix) / "saveprofile.txt").as_posix())
    tmp.replace(out)

    print("已生成干净安装包: %s" % out)
    print("文件数: %d (+docs %d%s)" % (
        len(files), len(docs), " +saveprofile" if profile is not None else ""))
    print("大小: %.2f MB" % (out.stat().st_size / 1024.0 / 1024.0))
    if profile is not None:
        print("已附带 saveprofile.txt（DUI 授权文件）：请勿上传到公开群/公开仓库，仅私下分享。")
    else:
        print("未附带 saveprofile.txt（旧固件首次安装若 asr_engine_init 失败，需要另行提供）。")


if __name__ == "__main__":
    sys.exit(main())
