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
launcher_pids() {
    for p in $(pidof launcher 2>/dev/null); do
        [ "$(cat /proc/$p/comm 2>/dev/null)" = "launcher" ] && printf '%s ' "$p"
    done
}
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

wifi_reload_now() {
    # 2026-12-29: wlan_8189fs leaks order-2 compound pages during normal traffic;
    # reloading the module frees them. wpa_supplicant reconnects automatically (~5s).
    log_line "WIFI_RELOAD start avail=${avail}kB free=${free}kB cached=${cache}kB"
    rmmod wlan_8189fs 2>/dev/null
    rc=$?
    if [ $rc -ne 0 ]; then
        log_line "WIFI_RELOAD rmmod failed rc=$rc"
        return 1
    fi
    sleep 1
    insmod /lib/modules/3.10.0/wlan_8189fs.ko 2>/dev/null
    rc=$?
    if [ $rc -ne 0 ]; then
        log_line "WIFI_RELOAD insmod failed rc=$rc; rebooting"
        sync
        reboot
        return 1
    fi
    sleep 3
    ifconfig wlan0 up 2>/dev/null
    i=0
    while [ $i -lt 25 ]; do
        if /usr/sbin/wpa_cli -i wlan0 -p /var/run/wpa_supplicant status 2>/dev/null | grep -q 'wpa_state=COMPLETED' \
           && ifconfig wlan0 2>/dev/null | grep -q 'inet addr:'; then
            break
        fi
        sleep 1
        i=$((i + 1))
    done
    if [ $i -ge 25 ]; then
        log_line "WIFI_RELOAD reconnect timeout (${i}s); rebooting"
        sync
        reboot
        return 1
    fi
    log_line "WIFI_RELOAD ok (${i}s)"
    return 0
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
last_tune=0
last_wifi_reload=$now

while true; do
    now=$(date +%s)
    if [ $((now - last_tune)) -ge 30 ]; then
        last_tune=$now
        tune_oom
    fi
    read_mem; free=$MEMFREE; cache=$MEMCACHED; avail=$MEMAVAIL

    # 不再周期性 drop_caches：本机只有 43MB 可管理内存，清缓存会导致原厂应用每次
    # 启动都从慢速 NAND 重新读 .so/资源；内核会在真正缺内存时自动回收 clean page。
    # 仅在可用内存极端告急时兜底清一次，且避开原厂应用前台运行期间。
    official_active=0
    [ -f "/tmp/xclock_launcher_active" ] && official_active=1
    if [ "$official_active" -eq 0 ] && [ -n "$avail" ] && [ -n "$cache" ] \
       && [ "$avail" -lt 2600 ] && [ "$cache" -gt 1500 ] \
       && [ $((now - last_reclaim)) -ge 60 ]; then
        last_reclaim=$now
        echo 1 > /proc/sys/vm/drop_caches 2>/dev/null
        read_mem; free2=$MEMFREE; avail2=$MEMAVAIL; cache2=$MEMCACHED
        log_line "EMERGENCY reclaim free_before=${free}kB free_after=${free2}kB avail_before=${avail}kB avail_after=${avail2}kB cached_before=${cache}kB cached_after=${cache2}kB"
        free=$free2; avail=$avail2; cache=$cache2
    fi

    # Reload WiFi driver periodically to release leaked compound pages (2h, or early if low memory).
    if [ $((now - last_wifi_reload)) -ge 7200 ] || { [ -n "$avail" ] && [ "$avail" -lt 12000 ] && [ $((now - last_wifi_reload)) -ge 1800 ]; }; then
        last_wifi_reload=$now
        wifi_reload_now
        read_mem; free=$MEMFREE; cache=$MEMCACHED; avail=$MEMAVAIL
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
    elif [ -n "$avail" ] && [ "$avail" -lt 4500 ]; then
        alert="LOW_MEM"
    fi
    if [ -n "$alert" ]; then
        if [ $((now - last_alert)) -ge 120 ]; then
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

    # 降低轮询频率，减少 shell/awk 反复扫描 /proc 的 CPU 与闪存占用。
    if [ -n "$avail" ] && [ "$avail" -lt 2600 ]; then
        sleep 5
    elif [ -n "$avail" ] && [ "$avail" -lt 5000 ]; then
        sleep 10
    else
        sleep 20
    fi
done
