# 电池语音提醒（batt_prompt）

设备端由 `xwplug-battery` 采样子进程每 30 秒检查电池状态，在以下时机播放语音提醒：

- **低电量提醒**：未插电，电量 ≤ 20% 或电压 ≤ 3.55V，连续 2 个采样周期确认后播放  
  `/var/upgrade/battery_low.wav`（“小主人，我快没电了，请及时给我充电。”）；  
  持续低电时每 10 分钟提醒一次；文件缺失或播放失败时回退原生 `sound_tts_play(10)`。
- **充满电提醒**：插电且状态为 `Full`（或 100% 且电流接近 0），连续 2 个采样周期确认后播放  
  `/var/upgrade/battery_full.wav`（“电已经充满啦，可以拔掉充电器了。”）；  
  每轮充电只提醒一次，拔电或电量降到 99% 以下后重置。

## 文件

- `batt_prompt.c`：短生命周期播放 helper（uClibc 动态链接设备原生 `libaudio_service_api`），
  直接向 `audio_service` 写入 int32 PCM 播放轨，不依赖 `music_player` 临时服务，不占常驻内存。
- `prebuilt/batt_prompt`：预编译二进制，部署到 `/var/upgrade/batt_prompt`（0755）。
- `battery_low.wav` / `battery_full.wav`：16kHz 单声道 16-bit PCM，部署到 `/var/upgrade/`。
- 设备端 `xwplug-battery`（`device/xwebd/plugins/xwplug_battery.c`）内负责状态检测、去重与冷却，
  日志写入 `/var/upgrade/battery_reminder.log`，提醒状态保存在 `/var/upgrade/xwplug_battery.conf`。

## 部署

```sh
# 上传并赋权
chmod 755 /var/upgrade/batt_prompt
# 上传 WAV 到 /var/upgrade/battery_low.wav 与 /var/upgrade/battery_full.wav
# 更新插件并重启 xwebd（或重启设备）
```
