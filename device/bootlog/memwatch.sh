#!/bin/sh
# memwatch.sh - lightweight memory / launcher monitor for 57MB RAM device.
# Logs a concise heartbeat every 5 minutes and immediately logs anomalies:
# multiple launcher instances, no launcher, or MemFree below 2500kB.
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

now=$(date +%s)
free=$(memfree); cache=$(cached)
lp=$(launcher_pids); set -- $lp; n=$#
detail=$(rss_summary)
log_line "memwatch start free=${free}kB cached=${cache}kB launchers=$n pids=${lp:-none} $detail"
last_alert=0
last_beat=$now

while true; do
    now=$(date +%s)
    free=$(memfree); cache=$(cached)
    lp=$(launcher_pids); set -- $lp; n=$#
    alert=""
    if [ "$n" -gt 1 ]; then
        alert="MULTI_LAUNCHER"
    elif [ "$n" -eq 0 ]; then
        alert="NO_LAUNCHER"
    elif [ -n "$free" ] && [ "$free" -lt 2500 ]; then
        alert="LOW_MEM"
    fi
    if [ -n "$alert" ]; then
        if [ $((now - last_alert)) -ge 10 ]; then
            last_alert=$now
            detail=$(rss_summary)
            log_line "ALERT $alert free=${free}kB cached=${cache}kB launchers=$n pids=${lp:-none} $detail"
        fi
    elif [ $((now - last_beat)) -ge 300 ]; then
        last_beat=$now
        detail=$(rss_summary)
        log_line "ok free=${free}kB cached=${cache}kB launchers=$n pids=${lp:-none} $detail"
    fi
    sleep 15
done
