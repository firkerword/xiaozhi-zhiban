#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""合并加载项入口：同容器运行 Panel 后端(:3000) 与 xclock-hub(:8091 入口/代理)，启动时自动扫描设备"""
import importlib.util
import json
import os
import signal
import subprocess
import sys
import time

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
OPTIONS_PATH = os.environ.get("XCLOCK_OPTIONS_PATH", "/data/options.json")


def load_options():
    try:
        if os.path.exists(OPTIONS_PATH):
            with open(OPTIONS_PATH, "r", encoding="utf-8") as f:
                data = json.load(f)
            if isinstance(data, dict):
                return data
    except Exception:
        pass
    return {}


def discover_device(opts):
    preferred = str(os.environ.get("XIAOZHI_DEVICE_HOST_OVERRIDE")
                    or os.environ.get("XIAOZHI_DEVICE_HOST")
                    or opts.get("device_host") or "192.168.1.143")
    try:
        spec = importlib.util.spec_from_file_location(
            "xclock_hub_scan", os.path.join(BASE_DIR, "hub", "xclock_hub.py"))
        hubmod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(hubmod)
        if hubmod.probe_xclock(preferred, 8090, timeout=2.0):
            print("[combined] device reachable at %s" % preferred, flush=True)
            return preferred, True
        if hubmod.AUTO_DISCOVER:
            print("[combined] scanning LAN (%s) for xclock device..." % hubmod.resolve_scan_subnet(), flush=True)
            found = hubmod.scan_xclock_subnet()
            if found:
                ip = found[0]["ip"]
                print("[combined] discovered xclock device at %s" % ip, flush=True)
                return ip, True
        print("[combined] no device discovered, fallback host %s" % preferred, flush=True)
    except Exception as e:
        print("[combined] discovery error: %s" % e, flush=True)
    return preferred, False


def main():
    os.environ["XCLOCK_OPTIONS_PATH"] = OPTIONS_PATH
    opts = load_options()
    host, found = discover_device(opts)

    env = os.environ.copy()
    env["XCLOCK_OPTIONS_PATH"] = OPTIONS_PATH
    env["XCLOCK_PANEL_OPTIONS_PATH"] = OPTIONS_PATH
    env.setdefault("HUB_PORT", "8091")
    env["XIAOZHI_DEVICE_HOST_OVERRIDE"] = host
    env["XIAOZHI_DEVICE_HOST"] = host
    if found:
        env["XCLOCK_DEVICE_HOST"] = host
        env["XCLOCK_URL"] = "http://%s:8090" % host

    procs = []

    def spawn(name, args, cwd):
        print("[combined] starting %s" % name, flush=True)
        p = subprocess.Popen(args, cwd=cwd, env=env)
        procs.append((name, p))
        return p

    def stop_all(*_args):
        for _, p in procs:
            if p.poll() is None:
                try:
                    p.terminate()
                except Exception:
                    pass
        for _, p in procs:
            try:
                p.wait(timeout=5)
            except Exception:
                try:
                    p.kill()
                except Exception:
                    pass
        sys.exit(0)

    signal.signal(signal.SIGTERM, stop_all)
    signal.signal(signal.SIGINT, stop_all)

    panel = spawn("panel", [sys.executable, "-u", os.path.join(BASE_DIR, "addon_entry.py")], BASE_DIR)
    hub = spawn("hub", [sys.executable, "-u", os.path.join(BASE_DIR, "hub", "xclock_hub.py")],
                os.path.join(BASE_DIR, "hub"))

    while True:
        if panel.poll() is not None or hub.poll() is not None:
            print("[combined] child exited, stopping both", flush=True)
            stop_all()
        time.sleep(1)


if __name__ == "__main__":
    main()
