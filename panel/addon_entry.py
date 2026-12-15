#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Home Assistant Add-on 入口：读取 /data/options.json 并启动 Panel 服务"""
import json
import os
import sys

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, BASE_DIR)


def load_options():
    path = os.environ.get("XCLOCK_PANEL_OPTIONS_PATH", "/data/options.json")
    try:
        if os.path.exists(path):
            with open(path, "r", encoding="utf-8") as f:
                data = json.load(f)
            if isinstance(data, dict):
                return data
    except Exception:
        pass
    return {}


def main():
    opts = load_options()
    device_host = str(os.environ.get("XIAOZHI_DEVICE_HOST_OVERRIDE")
                      or os.environ.get("XIAOZHI_DEVICE_HOST")
                      or opts.get("device_host") or "192.168.1.143")
    xwebd_port = int(opts.get("xwebd_port") or os.environ.get("XIAOZHI_XWEBD_PORT") or 8080)
    os.environ["XIAOZHI_DEVICE_HOST"] = device_host
    os.environ["XIAOZHI_XWEBD_PORT"] = str(xwebd_port)
    os.environ["XIAOZHI_PANEL_PORT"] = "3000"

    from log_config import setup_logging
    setup_logging()
    from server import start_server
    start_server(host="0.0.0.0", port=3000, device_host=device_host, open_browser=False)


if __name__ == "__main__":
    main()
