#!/bin/sh
# memwatch.sh - lightweight memory / launcher / mqtt_handle monitor for 57MB RAM device.
# - Heartbeat every 5 minutes, immediate anomaly logs every 10-15s.
# - OOM score tuning: protects original system services from being OOM-killed.
# - Never routinely stops original media services; only emergency-stops music_player
#   if memory is truly exhausted (protects olmedia_service/smart_player which launcher needs).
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

read_mem() {
    MEMFREE=0; MEMCACHED=0
    while read k v rest; do
        case "$k" in
            MemFree:) MEMFREE=$v ;;
            Cached:) MEMCACHED=$v ;;
        esac
    done < /proc/meminfo
}
launcher_pids() { pidof launcher 2>/dev/null; }
rss_summary() {
    awk '/^Name:[ \t]/{n=$2} /^VmRSS:/{r[n]+=$2} END{printf "launcher=%dk sair=%dk xclock=%dk msg=%dk audio=%dk", r["launcher"], r["sair_main"], r["xclock"], r["msg_server"], r["audio_service"]}' /proc/[0-9]*/status 2>/dev/null
}
# Scan /proc with shell builtins only (no fork per process). Protect core UI,
# audio_service (manager reboots if it dies), network and bridge from OOM.
tune_oom() {
    for p in /proc/[0-9]*; do
        name=""
        read name 2>/dev/null < "$p/comm" || continue
        case "$name" in
            manager|launcher|sair_main|xclock|msg_server|mqtt_handle|mqtt_handle.bin|mqtt_custom_ser|smart_player|audio_service|olmedia_service|music_player|wifiNetd|eventlogd|xwebd)
                target=-300 ;;
            *)
                continue ;;
        esac
        cur=""
        read cur 2>/dev/null < "$p/oom_score_adj"
        if [ "$cur" != "$target" ]; then
            echo "$target" 2>/dev/null > "$p/oom_score_adj"
        fi
    done
}

# Original media services stay enabled. Only as a last-resort emergency, when
# free memory is nearly zero AND page cache is also exhausted, stop music_player
# (local media playback; manager restarts it on demand). Never stop
# olmedia_service/smart_player here: launcher menu clicks wait ~3s without them.
disable_optional_media() {
    pids=$(pidof music_player 2>/dev/null)
    if [ -n "$pids" ]; then
        kill $pids 2>/dev/null
        log_line "EMERGENCY stopped music_player (pids=$pids)"
    fi
}

now=$(date +%s)
read_mem; free=$MEMFREE; cache=$MEMCACHED
lp=$(launcher_pids); set -- $lp; n=$#
detail=$(rss_summary)
tune_oom
log_line "memwatch start free=${free}kB cached=${cache}kB launchers=$n pids=${lp:-none} $detail"
last_alert=$now
last_beat=$now
last_reclaim=0
loop=0

while true; do
    now=$(date +%s)
    tune_oom
    read_mem; free=$MEMFREE; cache=$MEMCACHED
    if [ -n "$free" ] && [ "$free" -lt 300 ] && [ -n "$cache" ] && [ "$cache" -lt 2000 ]; then
        disable_optional_media
    fi
    lp=$(launcher_pids); set -- $lp; n=$#
    wx=$(pidof mqtt_handle 2>/dev/null)
    if [ -n "$free" ] && [ "$free" -lt 500 ] && [ -n "$cache" ] && [ "$cache" -gt 4000 ] \
       && [ $((now - last_reclaim)) -ge 300 ]; then
        last_reclaim=$now
        echo 1 > /proc/sys/vm/drop_caches 2>/dev/null
        read_mem; free2=$MEMFREE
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
        if [ $((now - last_alert)) -ge 180 ]; then
            last_alert=$now
            detail=$(rss_summary)
            log_line "ALERT $alert free=${free}kB cached=${cache}kB launchers=$n pids=${lp:-none} wx=${wx:-none} $detail"
        fi
    elif [ $((now - last_beat)) -ge 300 ]; then
        last_beat=$now
        detail=$(rss_summary)
        log_line "ok free=${free}kB cached=${cache}kB launchers=$n pids=${lp:-none} wx=${wx:-none} $detail"
    fi
    # Poll quickly right after boot, then settle to a light 10s interval.
    if [ "$loop" -lt 15 ]; then sleep 2; else sleep 10; fi
    loop=$((loop + 1))
done
