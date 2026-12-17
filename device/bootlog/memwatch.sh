#!/bin/sh
# memwatch.sh - lightweight memory / launcher / mqtt_handle monitor for 57MB RAM device.
# - Heartbeat every 5 minutes, immediate anomaly logs every 10-15s.
# - OOM score tuning: protects critical processes, marks optional media players sacrificial.
# - Drops clean page cache when MemFree is very low (no flash writes).
LOG=/var/upgrade/memwatch.log
PIDF=/tmp/memwatch.pid
MAXSZ=32768

if [ -f "$PIDF" ]; then
    old=$(cat "$PIDF" 2>/dev/null)
    if [ -n "$old" ] && kill -0 "$old" 2>/dev/null; then
        exit 0
    fi
fi
echo $$ > "$PIDF"

log_line() {
    echo "[$(date '+%Y-%m-%d %H:%M:%S')] $1" >> "$LOG"
    sz=$(wc -c < "$LOG" 2>/dev/null | tr -d ' ')
    sz=${sz:-0}
    if [ "$sz" -gt "$MAXSZ" ]; then
        tail -n 180 "$LOG" > "${LOG}.tmp" 2>/dev/null && mv "${LOG}.tmp" "$LOG"
    fi
}

memfree() { awk '/^MemFree:/{print $2}' /proc/meminfo; }
cached() { awk '/^Cached:/{print $2}' /proc/meminfo; }
launcher_pids() { pidof launcher 2>/dev/null; }
rss_summary() {
    awk '/^Name:[ \t]/{n=$2} /^VmRSS:/{r[n]+=$2} END{printf "launcher=%dk sair=%dk xclock=%dk msg=%dk audio=%dk", r["launcher"], r["sair_main"], r["xclock"], r["msg_server"], r["audio_service"]}' /proc/[0-9]*/status 2>/dev/null
}
tune_oom() {
    for name in manager launcher sair_main xclock msg_server mqtt_handle mqtt_handle.bin smart_player; do
        for p in $(pidof "$name" 2>/dev/null); do
            cur=$(cat "/proc/$p/oom_score_adj" 2>/dev/null)
            if [ "$cur" != "-300" ]; then
                echo -300 > "/proc/$p/oom_score_adj" 2>/dev/null
            fi
        done
    done
    for name in music_player olmedia_service; do
        for p in $(pidof "$name" 2>/dev/null); do
            cur=$(cat "/proc/$p/oom_score_adj" 2>/dev/null)
            if [ "$cur" != "500" ]; then
                echo 500 > "/proc/$p/oom_score_adj" 2>/dev/null
            fi
        done
    done
}

# smart_player is required by launcher/wiki UI (missing it causes 3s timeouts and
# menu lag), so keep it protected. Only gracefully stop music_player/olmedia_service
# to free RAM; OOM-killing smart_player/music_player triggers manager reboot.
disable_optional_media() {
    killed=""
    for name in music_player olmedia_service; do
        pids=$(pidof "$name" 2>/dev/null)
        if [ -n "$pids" ]; then
            kill $pids 2>/dev/null
            killed="$killed $name"
        fi
    done
    if [ -n "$killed" ]; then
        log_line "MEDIA stopped optional:$killed"
    fi
}

now=$(date +%s)
free=$(memfree); cache=$(cached)
lp=$(launcher_pids); set -- $lp; n=$#
detail=$(rss_summary)
tune_oom
disable_optional_media
log_line "memwatch start free=${free}kB cached=${cache}kB launchers=$n pids=${lp:-none} $detail"
last_alert=0
last_beat=$now
last_reclaim=0

while true; do
    now=$(date +%s)
    tune_oom
    disable_optional_media
    free=$(memfree); cache=$(cached)
    lp=$(launcher_pids); set -- $lp; n=$#
    wx=$(pidof mqtt_handle 2>/dev/null)
    if [ -n "$free" ] && [ "$free" -lt 1800 ] && [ -n "$cache" ] && [ "$cache" -gt 4000 ] \
       && [ $((now - last_reclaim)) -ge 60 ]; then
        last_reclaim=$now
        echo 1 > /proc/sys/vm/drop_caches 2>/dev/null
        free2=$(memfree)
        log_line "RECLAIM drop_caches free_before=${free}kB free_after=${free2}kB cached_before=${cache}kB"
        free=$free2
    fi
    alert=""
    if [ "$n" -gt 1 ]; then
        alert="MULTI_LAUNCHER"
    elif [ "$n" -eq 0 ]; then
        alert="NO_LAUNCHER"
    elif [ -z "$wx" ]; then
        alert="NO_WXBRIDGE"
    elif [ -n "$free" ] && [ "$free" -lt 2500 ]; then
        alert="LOW_MEM"
    fi
    if [ -n "$alert" ]; then
        if [ $((now - last_alert)) -ge 10 ]; then
            last_alert=$now
            detail=$(rss_summary)
            log_line "ALERT $alert free=${free}kB cached=${cache}kB launchers=$n pids=${lp:-none} wx=${wx:-none} $detail"
        fi
    elif [ $((now - last_beat)) -ge 300 ]; then
        last_beat=$now
        detail=$(rss_summary)
        log_line "ok free=${free}kB cached=${cache}kB launchers=$n pids=${lp:-none} wx=${wx:-none} $detail"
    fi
    sleep 15
done
