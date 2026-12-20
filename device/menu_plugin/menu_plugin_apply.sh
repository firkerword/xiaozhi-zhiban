#!/bin/sh
D=/var/upgrade/menu_plugin
LOG=/var/upgrade/menu_plugin.log
# 微聊入口保留原厂 /usr/lib/wechat.so，不再挂载自定义面板；以下仅改造其余菜单入口
OKC=/var/upgrade/menu_plugin2_clock.ok
OKA=/var/upgrade/menu_plugin2_assistant.ok
TRY2=/var/upgrade/menu_plugin2.try
DIS2=/var/upgrade/menu_plugin2.disabled
if [ -f "$DIS2" ]; then
  :
elif [ -f "$OKC" ] && [ -f "$OKA" ]; then
  mount --bind "$D/xclock_settings.so" /usr/lib/recommand.so 2>/dev/null
  mount --bind "$D/assistant_wake.so" /usr/lib/evaluation.so 2>/dev/null
  mount --bind "$D/launcher_zh_CN.alarm.str" /usr/local/resource/launcher/s800480_style_1/launcher_zh_CN.str 2>/dev/null
  echo "$(date) stage2 applied (ok)" >> "$LOG"
elif [ -f "$TRY2" ]; then
  echo "$(date) stage2 rollback: not all entries confirmed" >> "$LOG"
  rm -f "$TRY2"
  touch "$DIS2"
else
  touch "$TRY2"
  mount --bind "$D/xclock_settings.so" /usr/lib/recommand.so 2>/dev/null
  mount --bind "$D/assistant_wake.so" /usr/lib/evaluation.so 2>/dev/null
  mount --bind "$D/launcher_zh_CN.alarm.str" /usr/local/resource/launcher/s800480_style_1/launcher_zh_CN.str 2>/dev/null
  echo "$(date) stage2 applied (first try)" >> "$LOG"
fi
OK3SHOW=/var/upgrade/menu_plugin3_show.ok
OK3STYLE=/var/upgrade/menu_plugin3_style.ok
TRY3=/var/upgrade/menu_plugin3.try
DIS3=/var/upgrade/menu_plugin3.disabled
if [ -f "$DIS3" ]; then
  :
elif [ -f "$OK3SHOW" ] && [ -f "$OK3STYLE" ]; then
  mount --bind "$D/alarm_open.so" /usr/lib/after_sales.so 2>/dev/null
  mount --bind "$D/next_style.so" /usr/lib/enshrine.so 2>/dev/null
  mount --bind "$D/launcher_zh_CN.alarm.stage3.str" /usr/local/resource/launcher/s800480_style_1/launcher_zh_CN.str 2>/dev/null
  echo "$(date) stage3 applied (ok, alarm entry)" >> "$LOG"
elif [ -f "$TRY3" ]; then
  echo "$(date) stage3 rollback: not all entries confirmed" >> "$LOG"
  rm -f "$TRY3"
  touch "$DIS3"
else
  touch "$TRY3"
  mount --bind "$D/alarm_open.so" /usr/lib/after_sales.so 2>/dev/null
  mount --bind "$D/next_style.so" /usr/lib/enshrine.so 2>/dev/null
  mount --bind "$D/launcher_zh_CN.alarm.stage3.str" /usr/local/resource/launcher/s800480_style_1/launcher_zh_CN.str 2>/dev/null
  echo "$(date) stage3 applied (first try)" >> "$LOG"
fi
