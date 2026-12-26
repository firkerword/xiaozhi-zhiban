#!/bin/sh
# WiFi 配置持久化：原厂把 /etc/wpa_supplicant.conf 复制到 /tmp/wpa.cfg，
# 原厂设置修改的只是 /tmp/wpa.cfg（tmpfs，重启丢失）。这里把有效配置备份到
# /var/upgrade/wifi_saved.cfg，并在下次开机时尽早恢复，避免换 WiFi 后重启无法联网。
SAVED=/var/upgrade/wifi_saved.cfg
TMP=/var/upgrade/wifi_saved.cfg.tmp
LOG=/var/upgrade/wifi_persist.log

log_line() {
    echo "[$(date '+%Y-%m-%d %H:%M:%S')] $1" >> "$LOG" 2>/dev/null
    sz=$(wc -c < "$LOG" 2>/dev/null | tr -d ' ')
    sz=${sz:-0}
    if [ "$sz" -gt 4096 ]; then
        tail -n 60 "$LOG" > "${LOG}.tmp" 2>/dev/null && mv "${LOG}.tmp" "$LOG" 2>/dev/null
    fi
}

# 1) 开机恢复：仅当备份包含真实 ssid 才覆盖原厂刚复制出的空模板
if [ -s "$SAVED" ] && grep -q 'ssid=' "$SAVED" 2>/dev/null; then
    if [ -f /tmp/wpa.cfg ]; then
        cp -f "$SAVED" /tmp/wpa.cfg 2>/dev/null
        chmod 644 /tmp/wpa.cfg 2>/dev/null
        log_line "restored wifi config from $SAVED"
        # 若 wifiNetd/wpa_supplicant 抢在恢复前已按空模板启动，稍后重载一次配置
        (
            sleep 3
            for i in 1 2 3; do
                if /usr/sbin/wpa_cli -i wlan0 -p /var/run/wpa_supplicant status 2>/dev/null | grep -q 'wpa_state=COMPLETED'; then
                    break
                fi
                /usr/sbin/wpa_cli -i wlan0 -p /var/run/wpa_supplicant reconfigure >/dev/null 2>&1
                sleep 4
            done
        ) </dev/null >/dev/null 2>&1 &
    fi
fi

# 2) 运行期同步：检测到有效新配置后原子保存（含 ssid 的完整 wpa 配置）
(
    while true; do
        if [ -s /tmp/wpa.cfg ] && grep -q 'ssid=' /tmp/wpa.cfg 2>/dev/null; then
            if ! cmp -s /tmp/wpa.cfg "$SAVED" 2>/dev/null; then
                cp -f /tmp/wpa.cfg "$TMP" 2>/dev/null || { sleep 2; continue; }
                sync
                mv -f "$TMP" "$SAVED" 2>/dev/null && sync
                log_line "saved wifi config (size=$(wc -c < "$SAVED" 2>/dev/null | tr -d ' '))"
            fi
        fi
        sleep 1
    done
) </dev/null >/dev/null 2>&1 &
