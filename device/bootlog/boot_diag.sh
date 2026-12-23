#!/bin/sh
# boot_diag.sh - boot completeness diagnostics + guarded self-heal for half-boot failures.
# Started from /var/upgrade/test.sh at boot. Logs process/battery/WiFi milestones at
# 10s/30s/60s/90s; if launcher/sair/wifiNetd are still missing at 90s, reboots up to
# two times (persisted counter prevents reboot loops).
LOG=/var/upgrade/boot_diag.log
CNT=/var/upgrade/.boot_diag_count
PIDF=/tmp/boot_diag.pid
MAXSZ=32768

log_line() {
    echo "[$(date '+%Y-%m-%d %H:%M:%S')] $1" >> "$LOG"
    sz=$(wc -c < "$LOG" 2>/dev/null | tr -d ' ')
    sz=${sz:-0}
    if [ "$sz" -gt "$MAXSZ" ]; then
        tail -n 160 "$LOG" > "${LOG}.tmp" 2>/dev/null && mv "${LOG}.tmp" "$LOG"
    fi
}

get_pid() {
    p=$(pidof "$1" 2>/dev/null)
    echo "${p:-none}"
}

status_line() {
    label="$1"
    up=$(cut -d. -f1 /proc/uptime 2>/dev/null)
    mgr=$(get_pid manager)
    lau=$(get_pid launcher)
    sair=$(get_pid sair_main)
    [ "$sair" = "none" ] && sair=$(get_pid sair)
    wifi=$(get_pid wifiNetd)
    xwd=$(get_pid xwebd)
    mqtt=$(get_pid mqtt_handle)
    v=$(cat /sys/class/power_supply/battery/voltage_now 2>/dev/null)
    i=$(cat /sys/class/power_supply/battery/current_now 2>/dev/null)
    cap=$(cat /sys/class/power_supply/battery/capacity 2>/dev/null)
    st=$(cat /sys/class/power_supply/battery/status 2>/dev/null)
    usb=$(cat /sys/class/power_supply/atc260x-usb/online 2>/dev/null)
    wall=$(cat /sys/class/power_supply/atc260x-wall/online 2>/dev/null)
    wlan=$(cat /sys/class/net/wlan0/operstate 2>/dev/null)
    log_line "STAT t=${label} up=${up:-?}s mgr=${mgr} launcher=${lau} sair=${sair} wifiNetd=${wifi} xwebd=${xwd} mqtt=${mqtt} bat=${v:-?}/${i:-?}/${cap:-?}/${st:-?} usb=${usb:-?} wall=${wall:-?} wlan=${wlan:-?}"
    kmsg=$(dmesg 2>/dev/null | grep -iE 'manager|launcher|sair|wifi|watchdog|out of memory|killed process|abnormal|exited|failed|error' | grep -viE 'serialno|client_id|token|wifimac|sn[ =:]|mac|Xmusic_policy|story_music|ghttp' | tail -n 12 | tr '\n' '|')
    [ -n "$kmsg" ] && log_line "KMSG t=${label} $(echo "$kmsg" | cut -c1-900)"
}

if [ "$1" = "--once" ]; then
    status_line "manual"
    exit 0
fi

if [ -f "$PIDF" ]; then
    old=$(cat "$PIDF" 2>/dev/null)
    if [ -n "$old" ] && kill -0 "$old" 2>/dev/null; then
        exit 0
    fi
fi
echo $$ > "$PIDF"
log_line "boot_diag start"

sleep 10; status_line "10s"
sleep 20; status_line "30s"
sleep 30; status_line "60s"
sleep 30; status_line "90s"

lau=$(get_pid launcher)
sair=$(get_pid sair_main)
[ "$sair" = "none" ] && sair=$(get_pid sair)
wifi=$(get_pid wifiNetd)
if [ "$lau" = "none" ] || [ "$sair" = "none" ] || [ "$wifi" = "none" ]; then
    cnt=$(cat "$CNT" 2>/dev/null)
    case "$cnt" in ''|*[!0-9]*) cnt=0 ;; esac
    cnt=$((cnt + 1))
    echo "$cnt" > "$CNT"
    log_line "SELFHEAL incomplete boot (launcher=${lau} sair=${sair} wifiNetd=${wifi}) attempt=${cnt}"
    if [ "$cnt" -le 2 ]; then
        sync
        sleep 1
        log_line "SELFHEAL reboot now"
        /sbin/reboot 2>/dev/null || reboot 2>/dev/null || busybox reboot 2>/dev/null || echo b > /proc/sysrq-trigger 2>/dev/null
    else
        log_line "SELFHEAL gave up after ${cnt} attempts"
    fi
else
    log_line "BOOT OK launcher=${lau} sair=${sair} wifiNetd=${wifi}"
    echo 0 > "$CNT"
fi
