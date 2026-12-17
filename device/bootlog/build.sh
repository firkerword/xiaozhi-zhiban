#!/bin/sh
# Build eventlogd (static ARM musl) with Zig.
set -e
DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
ZIG="${ZIG:-zig}"
mkdir -p "$DIR/prebuilt"
"$ZIG" cc -target arm-linux-musleabihf -mcpu=cortex_a5 -std=gnu99 \
    -static -Os -s \
    -o "$DIR/prebuilt/eventlogd" "$DIR/eventlogd.c"
ls -l "$DIR/prebuilt/eventlogd"
