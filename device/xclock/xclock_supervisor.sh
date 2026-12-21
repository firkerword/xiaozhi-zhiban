#!/bin/sh
# xclock_supervisor.sh - keep xclock alive and record abnormal exits.
# Deploy to /var/upgrade/clock/xclock_supervisor.sh
# Stop permanently:
#   touch /var/upgrade/clock/.xclock_stop
#   kill -TERM $(pidof xclock)
DIR=/var/upgrade/clock
LOG=$DIR/clock.log
FLAG=$DIR/.xclock_stop
cd "$DIR" || exit 1
# 控制时钟日志体积：超过 256KB 时仅保留最近 64KB，避免长期运行占满 /var/upgrade
_trim_log() {
    [ -f "$LOG" ] || return 0
    _lsz=$(wc -c < "$LOG" 2>/dev/null || echo 0)
    if [ "${_lsz:-0}" -gt 262144 ]; then
        tail -c 65536 "$LOG" > "$LOG.tmp" 2>/dev/null && mv "$LOG.tmp" "$LOG"
    fi
}
_trim_log
# xclock 长期运行不会退出，后台定期裁剪日志（每 5 分钟检查一次）
(
    while [ ! -f "$FLAG" ]; do
        sleep 300
        _trim_log
    done
) &
while true; do
    if [ -f "$FLAG" ]; then
        echo "[$(date '+%Y-%m-%d %H:%M:%S')] supervisor: stop flag found, exiting" >> "$LOG"
        exit 0
    fi
    # Run xclock in the foreground (no -d) so the supervisor waits for the real
    # process; xclock -d forks and exits 0 immediately.
    ./xclock </dev/null >> "$LOG" 2>&1
    rc=$?
    # If xclock died while it had SIGSTOPped launcher or sair (SLEEP mode), release them first.
    for p in $(pidof launcher) $(pidof sair_main) $(pidof sair); do
        st=$(awk '{print $3}' /proc/$p/stat 2>/dev/null)
        if [ "$st" = "T" ]; then
            kill -CONT "$p" 2>/dev/null
            echo "[$(date '+%Y-%m-%d %H:%M:%S')] supervisor: resumed stopped pid=$p" >> "$LOG"
        fi
    done
    if [ -f "$FLAG" ]; then
        echo "[$(date '+%Y-%m-%d %H:%M:%S')] supervisor: xclock stopped rc=$rc, stop flag set" >> "$LOG"
        exit 0
    fi
    echo "[$(date '+%Y-%m-%d %H:%M:%S')] supervisor: xclock exited rc=$rc, restarting in 2s" >> "$LOG"
    sleep 2
done
