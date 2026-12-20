#!/bin/sh
# say_hi_mute.sh - 静音原厂 say_hi 唤醒提示音，让 sair 转发小智云端唤醒回复。
# 原厂 rootfs 是只读 squashfs，不修改原文件；用 bind mount 将 /var/upgrade/silent_hi.wav
# 覆盖到 /usr/local/resource/say_hi_wav/tts_hi_0..5.wav，重启后由 test.sh 自动重新挂载。
SRC=/var/upgrade/silent_hi.wav
DIR=/usr/local/resource/say_hi_wav
LOG=/var/upgrade/say_hi_mute.log

[ -f "$SRC" ] || exit 0

mount_one() {
    dst="$1"
    [ -f "$dst" ] || return 0
    if grep -qF " $dst " /proc/mounts 2>/dev/null; then
        return 0
    fi
    mount --bind "$SRC" "$dst" 2>/dev/null \
        || mount -o bind "$SRC" "$dst" 2>/dev/null \
        || busybox mount --bind "$SRC" "$dst" 2>/dev/null
    if grep -qF " $dst " /proc/mounts 2>/dev/null; then
        echo "[$(date '+%Y-%m-%d %H:%M:%S')] muted $dst" >> "$LOG"
    fi
}

for i in 0 1 2 3 4 5; do
    mount_one "$DIR/tts_hi_${i}.wav"
done

sz=$(wc -c < "$LOG" 2>/dev/null || echo 0)
if [ "${sz:-0}" -gt 16384 ]; then
    tail -c 4096 "$LOG" > "$LOG.tmp" 2>/dev/null && mv "$LOG.tmp" "$LOG"
fi
exit 0
