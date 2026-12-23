#!/bin/sh
# power_evt.sh - persistent power-source plug/unplug event logger.
# Polls usb/wall/battery online at 1s and logs only on change; syncs immediately
# so events survive an abrupt power loss/reset.
LOG=/var/upgrade/power_events.log
PIDF=/tmp/power_evt.pid
MAXSZ=32768

sample() {
    usb=$(cat /sys/class/power_supply/atc260x-usb/online 2>/dev/null)
    wall=$(cat /sys/class/power_supply/atc260x-wall/online 2>/dev/null)
    bat=$(cat /sys/class/power_supply/battery/online 2>/dev/null)
}

log_state() {
    label="$1"
    v=$(cat /sys/class/power_supply/battery/voltage_now 2>/dev/null)
    i=$(cat /sys/class/power_supply/battery/current_now 2>/dev/null)
    cap=$(cat /sys/class/power_supply/battery/capacity 2>/dev/null)
    st=$(cat /sys/class/power_supply/battery/status 2>/dev/null)
    tmp=$(cat /sys/class/power_supply/battery/temp 2>/dev/null)
    up=$(cut -d. -f1 /proc/uptime 2>/dev/null)
    echo "[$(date '+%Y-%m-%d %H:%M:%S')] PWR ${label} usb=${usb:-?} wall=${wall:-?} bat=${bat:-?} v=${v:-?} i=${i:-?} cap=${cap:-?}/${st:-?} temp=${tmp:-?} up=${up:-?}s" >> "$LOG"
    sz=$(wc -c < "$LOG" 2>/dev/null | tr -d ' ')
    sz=${sz:-0}
    if [ "$sz" -gt "$MAXSZ" ]; then
        tail -n 120 "$LOG" > "${LOG}.tmp" 2>/dev/null && mv "${LOG}.tmp" "$LOG"
    fi
    sync
}

sample
if [ "$1" = "--once" ]; then
    log_state "manual"
    exit 0
fi

if [ -f "$PIDF" ]; then
    old=$(cat "$PIDF" 2>/dev/null)
    if [ -n "$old" ] && kill -0 "$old" 2>/dev/null; then
        exit 0
    fi
fi
echo $$ > "$PIDF"

last=""
while true; do
    sample
    cur="${usb:-?}/${wall:-?}/${bat:-?}"
    if [ "$cur" != "$last" ]; then
        log_state "src=${last:-init}->${cur}"
        last="$cur"
    fi
    sleep 1
done
