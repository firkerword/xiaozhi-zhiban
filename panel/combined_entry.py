#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""合并加载项入口：同容器运行 Panel 后端(:3000) 与 xclock-hub(:8091 入口/代理)"""
import os
import signal
import subprocess
import sys
import time

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
OPTIONS_PATH = os.environ.get("XCLOCK_OPTIONS_PATH", "/data/options.json")


def main():
    env = os.environ.copy()
    env["XCLOCK_OPTIONS_PATH"] = OPTIONS_PATH
    env["XCLOCK_PANEL_OPTIONS_PATH"] = OPTIONS_PATH
    env.setdefault("HUB_PORT", "8091")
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
