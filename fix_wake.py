#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""兼容入口：旧版语音唤醒修复命令，等价于 repair.py --mode wake。"""

import sys

from repair import main

if __name__ == "__main__":
    argv = list(sys.argv[1:])
    if "--mode" not in argv and not any(a.startswith("--mode=") for a in argv):
        argv = ["--mode", "wake"] + argv
    try:
        sys.exit(main(argv))
    except KeyboardInterrupt:
        print("\n已取消。")
        sys.exit(130)
    except Exception as e:
        print("[异常修复] 运行失败: %s" % e)
        sys.exit(1)
