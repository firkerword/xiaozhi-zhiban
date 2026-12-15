# wakecfg — 唤醒词配置小工具

独立的小程序，只调用设备自带的 `libapconfig.so` 读写配置分区里的唤醒词配置，**不修改 `sair` 本体**。

## 功能

- `wakecfg show`：查看 `MAIN_WAKE_WORD`、`MAIN_WAKE_THRESH`
- `wakecfg set "<words>" "<thresholds>"`：写入唤醒词和对应阈值并 `sync_config()` 持久化

当前设备唤醒词默认是 `zhi ban zhi ban`（智伴智伴），阈值 `0.28`。

## 用法

```sh
adb push prebuilt/wakecfg /var/upgrade/wakecfg
adb shell "chmod 755 /var/upgrade/wakecfg"
adb shell "/var/upgrade/wakecfg show"

# 主唤醒词（原有 智伴智伴）
adb shell "/var/upgrade/wakecfg set 'zhi ban zhi ban' '0.28'"

# 自定义唤醒词槽位（保留主唤醒词，同时添加 小智小智 / 你好小智）
adb shell "/var/upgrade/wakecfg setcustom 'xiao zhi xiao zhi,ni hao xiao zhi' '0.34,0.36'"

# 清空自定义唤醒词
adb shell "/var/upgrade/wakecfg setcustom '' ''"

# 修改后重启设备 / 重启小智使唤醒引擎重新加载配置
adb reboot
```

> 注意：多唤醒词受 DUI 唤醒模型和主/自定义槽位限制。如果不生效，先用 `setcustom '' ''` 清空，保留原始的 `zhi ban zhi ban` 即可恢复。

修改前建议先备份配置分区：

```sh
adb pull /dev/nand0p3 nand0p3_backup.bin
adb push nand0p3_backup.bin /var/upgrade/config_nand0p3.bak
```

恢复原配置（谨慎，仅用于回退）：

```sh
adb push nand0p3_backup.bin /var/upgrade/config_nand0p3.bak
# 如需从设备备份恢复配置分区需按原厂方式刷回；工具本身可随时改回：
adb shell "/var/upgrade/wakecfg set 'zhi ban zhi ban' '0.28'"
```

## 注意

- `wakecfg` 只修改 `MAIN_WAKE_WORD` / `MAIN_WAKE_THRESH`，不会动 `sair` 二进制
- 唤醒词必须是 DUI 唤醒引擎支持的拼音格式（空格分隔），阈值与唤醒词用逗号一一对应
- 新唤醒词是否识别受麦克风、距离、唤醒模型资源影响，建议先保留 `zhi ban zhi ban` 再逐步加入新词
- 修改后需要重启小智/设备才会重新加载唤醒配置
