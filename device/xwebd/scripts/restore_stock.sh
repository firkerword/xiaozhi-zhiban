#!/bin/sh
# restore_stock.sh - 移除全部增强组件并重启回原厂系统
# 说明：不会重新刷写系统分区；仅卸载菜单/表情挂载、移除 /var/upgrade 增强文件并恢复原厂启动/助手。
LOG=/tmp/restore_stock.log
exec >>"$LOG" 2>&1
echo "[restore] start"
sleep 2

# 1) 卸载菜单插件与表情包的 bind mount（重启后也会自然消失）
for m in \
  /usr/lib/after_sales.so \
  /usr/lib/enshrine.so \
  /usr/lib/recommand.so \
  /usr/lib/evaluation.so \
  /usr/local/resource/launcher/s800480_style_1/launcher_zh_CN.str \
  /tmp/eyes_orig; do
  umount "$m" 2>/dev/null || busybox umount "$m" 2>/dev/null
done
for m in $(awk '$2 ~ /^\/usr\/local\/resource\/swf/ {print $2}' /proc/mounts 2>/dev/null); do
  umount "$m" 2>/dev/null || busybox umount "$m" 2>/dev/null
done

# 2) 备份少量个人配置（闹钟/时钟/插件设置），便于以后重新安装后恢复
mkdir -p /var/upgrade/restore_backup 2>/dev/null
for f in alarm_items.txt xwplug_alarm.conf xwplug_lights.conf xwplug_eyes.conf xwplug_battery.conf xwplug_wakecfg.conf clock/xclock.conf; do
  [ -f "/var/upgrade/$f" ] && cp -pf "/var/upgrade/$f" /var/upgrade/restore_backup/ 2>/dev/null
done

# 3) 恢复最小启动钩子（不再拉起 xwebd/xclock/menu_plugin/看门狗/自定义调参）
printf '#!/bin/sh\n' > /var/upgrade/test.sh
chmod 755 /var/upgrade/test.sh 2>/dev/null

# 4) 停止并移除自定义服务（含自定义 sair / mqtt_handle，让 manager 回退到 /usr/bin 原生程序）
touch /var/upgrade/clock/.xclock_stop 2>/dev/null
kill $(pidof xwebd) 2>/dev/null
for p in $(pidof xclock) $(pidof sair_main) $(pidof eventlogd) $(pidof mqtt_handle.bin); do
  kill "$p" 2>/dev/null
done
for p in $(ps w 2>/dev/null | grep -E 'xclock_supervisor|boot_watchdog|memwatch\.sh|mqtt_handle' | grep -v grep | awk '{print $1}'); do
  kill "$p" 2>/dev/null
done

# 5) 删除增强组件目录与文件
rm -rf /var/upgrade/clock /var/upgrade/menu_plugin /var/upgrade/plugins /var/upgrade/eyes /var/upgrade/wxbridge 2>/dev/null
rm -f /var/upgrade/launcher /var/upgrade/radioctl /var/upgrade/wifi_persist.sh 2>/dev/null
rm -f /var/upgrade/xwebd /var/upgrade/xwebd_old /var/upgrade/xwebd_new /var/upgrade/xwebd.bak /var/upgrade/xwebd_persist.conf 2>/dev/null
rm -f /var/upgrade/sair /var/upgrade/sair_backup /var/upgrade/sair_new /var/upgrade/sair_old /var/upgrade/sair.pid 2>/dev/null
rm -f /var/upgrade/libsair_asr.so /var/upgrade/dui_auth_patch.sh /var/upgrade/saveprofile.txt 2>/dev/null
rm -f /var/upgrade/wakecfg /var/upgrade/eventlogd /var/upgrade/eventlogd_init.sh /var/upgrade/memwatch.sh 2>/dev/null
rm -f /var/upgrade/boot_watchdog.sh /var/upgrade/watchdog_guard.sh /var/upgrade/menu_plugin_apply.sh 2>/dev/null
rm -f /var/upgrade/mqtt_handle /var/upgrade/mqtt_handle.bin /var/upgrade/mqtt_handle.disabled /var/upgrade/mqtt_handle.bin.disabled /var/upgrade/mqtt_handle*.new /var/upgrade/wxbridge.enabled 2>/dev/null
rm -f /var/upgrade/xwplug-* /var/upgrade/xwplug_*.conf /var/upgrade/batt_prompt 2>/dev/null
rm -f /var/upgrade/alarm* /var/upgrade/battery_* /var/upgrade/use_limit_exhausted.mp3 2>/dev/null
rm -f /var/upgrade/poweroff /var/upgrade/poweroff_guard.log /var/upgrade/lowbattery.log /var/upgrade/battery_reminder.log 2>/dev/null
rm -f /var/upgrade/.client_id /var/upgrade/.ws_config /var/upgrade/.mcp_endpoint /var/upgrade/.xiaozhi_sair /var/upgrade/.xiaozhi_version /var/upgrade/.listening_mode 2>/dev/null
rm -f /var/upgrade/.alarm.lock /var/upgrade/.alarm_plugin_initialized /var/upgrade/.boot_crash_count /var/upgrade/.boot_happened /var/upgrade/.boot_alive_marker /var/upgrade/.boot_recovery_log /var/upgrade/.watchdog_triggered /var/upgrade/.boot_push_disable /var/upgrade/.upload_pid 2>/dev/null
rm -f /var/upgrade/test.sh.bak* /var/upgrade/test.sh.clock_backup /var/upgrade/menu_plugin_apply.sh.bak* /var/upgrade/.upgrade_*.sh 2>/dev/null
rm -f /var/upgrade/xiaozhi.log /var/upgrade/xwebd.log /var/upgrade/xwplug.log /var/upgrade/menu_plugin.log /var/upgrade/boot_events.log /var/upgrade/memwatch.log /var/upgrade/wxbridge.log /var/upgrade/crash.log 2>/dev/null
rm -f /var/upgrade/charge_log.csv /var/upgrade/charge_log.csv.old /var/upgrade/dm_check.txt /var/upgrade/dm_safe.txt 2>/dev/null
rm -f /var/upgrade/restore_stock.sh 2>/dev/null

# 6) 清理 /tmp 运行态文件
rm -f /tmp/saveprofile.txt /tmp/sair_*.json /tmp/sair_*.pid /tmp/alarm* /tmp/eyes_orig /tmp/xwplug /tmp/restore_stock.log 2>/dev/null
rm -rf /tmp/eyes_merged /tmp/xwplug 2>/dev/null

sync
sleep 1
echo "[restore] rebooting to stock system"
reboot -f 2>/dev/null || busybox reboot -f 2>/dev/null
sleep 2
reboot 2>/dev/null || busybox reboot 2>/dev/null
