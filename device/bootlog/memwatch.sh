#!/bin/sh
# memwatch.sh - lightweight memory / launcher / mqtt_handle monitor for 57MB RAM device.
# - Heartbeat every 5 minutes, anomaly logs every minute.
# - OOM score tuning: protects original system services from being OOM-killed.
# - Never stops music_player or other launcher modules: manager treats their exit
#   as abnormal and reboots the whole device (2026-12-21 02:46 OOM reboot incident).
# - 2026-12-22: faster/aggressive reclaim under memory pressure to avoid kernel OOM/hang.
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
    MEMFREE=0; MEMCACHED=0; MEMAVAIL=0; MEMBUFFERS=0
    MEMSLAB=0; MEMSUNRECLAIM=0; MEMVMALLOC=0; MEMANON=0
    while read k v rest; do
        case "$k" in
            MemFree:) MEMFREE=$v ;;
            MemAvailable:) MEMAVAIL=$v ;;
            Cached:) MEMCACHED=$v ;;
            Buffers:) MEMBUFFERS=$v ;;
            Slab:) MEMSLAB=$v ;;
            SUnreclaim:) MEMSUNRECLAIM=$v ;;
            VmallocUsed:) MEMVMALLOC=$v ;;
            AnonPages:) MEMANON=$v ;;
        esac
    done < /proc/meminfo
    # 3.x 老内核可能没有 MemAvailable：用 free + buffers + cached 近似可用内存
    if [ "$MEMAVAIL" -le 0 ]; then
        MEMAVAIL=$((MEMFREE + MEMCACHED + MEMBUFFERS))
    fi
}
kernel_detail() {
    echo "slab=${MEMSLAB}kB sunreclaim=${MEMSUNRECLAIM}kB vmalloc=${MEMVMALLOC}kB anon=${MEMANON}kB"
}
launcher_pids() { pidof launcher 2>/dev/null; }
rss_summary() {
    awk '/^Name:[ \t]/{n=$2} /^VmRSS:/{r[n]+=$2} END{printf "launcher=%dk sair=%dk xclock=%dk msg=%dk audio=%dk wifi=%dk webd=%dk adbd=%dk mqtt=%dk smart=%dk music=%dk olm=%dk", r["launcher"], r["sair_main"], r["xclock"], r["msg_server"], r["audio_service"], r["wifiNetd"], r["xwebd"], r["adbd"], r["mqtt_handle"], r["smart_player"], r["music_player"], r["olmedia_service"]}' /proc/[0-9]*/status 2>/dev/null
}
# Scan /proc with shell builtins only (no fork per process). Mark core wake/UI/audio
# and manager-watched modules OOM_SCORE_ADJ_MIN (-1000) so kernel OOM can never kill
# them (launcher/music_player/mqtt_handle/smart_player exit => manager reboots).
# Non-critical debug services (adbd) are the first OOM victims (+300).
# This only tunes oom_score_adj; it never stops any service.
tune_oom() {
    for p in /proc/[0-9]*; do
        name=""
        read name 2>/dev/null < "$p/comm" || continue
        case "$name" in
            launcher|sair|sair_main|manager|audio_service|msg_server|music_player|xclock_supervisor|xclock_supervis|mqtt_handle|mqtt_handle.bin|smart_player|olmedia_service|wifiNetd)
                target=-1000 ;;
            mqtt_custom_ser|xwebd)
                target=-500 ;;
            init|memwatch.sh|boot_diag.sh|power_evt.sh|xclock|eventlogd)
                target=-300 ;;
            adbd)
                target=300 ;;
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

now=$(date +%s)
read_mem; free=$MEMFREE; cache=$MEMCACHED; avail=$MEMAVAIL
lp=$(launcher_pids); set -- $lp; n=$#
detail=$(rss_summary)
kdetail=$(kernel_detail)
tune_oom
log_line "memwatch start free=${free}kB avail=${avail}kB cached=${cache}kB $kdetail launchers=$n pids=${lp:-none} $detail"
last_alert=$now
last_beat=$now
last_reclaim=0

while true; do
    now=$(date +%s)
    tune_oom
    read_mem; free=$MEMFREE; cache=$MEMCACHED; avail=$MEMAVAIL

    # Emergency reclaim: free below 1.2MB or available below 4.5MB with cache.
    # drop_caches=3 frees pagecache + reclaimable slab to buy headroom fast.
    if [ -n "$free" ] && [ -n "$avail" ] && [ -n "$cache" ] \
       && { [ "$free" -lt 1200 ] || { [ "$avail" -lt 4500 ] && [ "$cache" -gt 1500 ]; }; } \
       && [ $((now - last_reclaim)) -ge 8 ]; then
        last_reclaim=$now
        echo 3 > /proc/sys/vm/drop_caches 2>/dev/null
        read_mem; free2=$MEMFREE; avail2=$MEMAVAIL; cache2=$MEMCACHED
        log_line "EMERGENCY reclaim free_before=${free}kB free_after=${free2}kB avail_before=${avail}kB avail_after=${avail2}kB cached_before=${cache}kB cached_after=${cache2}kB"
        if [ -n "$free2" ] && { [ "$free2" -lt 1000 ] || { [ -n "$avail2" ] && [ "$avail2" -lt 5000 ]; }; }; then
            log_line "PRESSURE still_low free=${free2}kB avail=${avail2}kB cached=${cache2}kB"
        fi
        free=$free2; avail=$avail2; cache=$cache2
    fi

    # Normal reclaim: 30s cooldown (was 120s), trigger earlier to avoid dropping into OOM.
    if [ -n "$free" ] && [ -n "$avail" ] && [ -n "$cache" ] \
       && [ "$avail" -lt 10000 ] && [ "$cache" -gt 2500 ] \
       && { [ "$free" -lt 2200 ] || [ "$avail" -lt 8200 ]; } \
       && [ $((now - last_reclaim)) -ge 30 ]; then
        last_reclaim=$now
        echo 1 > /proc/sys/vm/drop_caches 2>/dev/null
        read_mem; free2=$MEMFREE; avail2=$MEMAVAIL; cache2=$MEMCACHED
        log_line "RECLAIM drop_caches free_before=${free}kB free_after=${free2}kB avail_before=${avail}kB avail_after=${avail2}kB cached_before=${cache}kB cached_after=${cache2}kB"
        free=$free2; avail=$avail2; cache=$cache2
    fi

    lp=$(launcher_pids); set -- $lp; n=$#
    wx=$(pidof mqtt_handle 2>/dev/null)
    alert=""
    if [ "$n" -gt 1 ]; then
        alert="MULTI_LAUNCHER"
    elif [ "$n" -eq 0 ]; then
        alert="NO_LAUNCHER"
    elif [ -z "$wx" ]; then
        alert="NO_WXBRIDGE"
    elif [ -n "$free" ] && [ -n "$avail" ] \
         && { [ "$free" -lt 3200 ] || [ "$avail" -lt 8000 ]; }; then
        alert="LOW_MEM"
    fi
    if [ -n "$alert" ]; then
        if [ $((now - last_alert)) -ge 30 ]; then
            last_alert=$now
            detail=$(rss_summary)
            kdetail=$(kernel_detail)
            log_line "ALERT $alert free=${free}kB avail=${avail}kB cached=${cache}kB $kdetail launchers=$n pids=${lp:-none} wx=${wx:-none} $detail"
        fi
    elif [ $((now - last_beat)) -ge 300 ]; then
        last_beat=$now
        detail=$(rss_summary)
        kdetail=$(kernel_detail)
        log_line "ok free=${free}kB avail=${avail}kB cached=${cache}kB $kdetail launchers=$n pids=${lp:-none} wx=${wx:-none} $detail"
    fi

    # Poll quickly when memory is tight; 5s under warning, 2s under severe pressure.
    if [ -n "$free" ] && { [ "$free" -lt 1200 ] || { [ -n "$avail" ] && [ "$avail" -lt 4500 ]; }; }; then
        sleep 2
    elif [ -n "$free" ] && { [ "$free" -lt 3200 ] || { [ -n "$avail" ] && [ "$avail" -lt 8000 ]; }; }; then
        sleep 5
    else
        sleep 10
    fi
done
