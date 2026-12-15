#!/bin/sh
# 重新编译 xclock（默认使用 Zig 0.13+ 的 zig cc，静态链接 musl）
set -e
DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
ZIG="${ZIG:-zig}"

cd "$DIR/src"
"$ZIG" cc -target arm-linux-musleabihf -mcpu=cortex_a5 -std=gnu99 \
    -I../assets -static -Os -s \
    -o "$DIR/prebuilt/xclock" xclock.c assets.S -lm

ls -l "$DIR/prebuilt/xclock"
