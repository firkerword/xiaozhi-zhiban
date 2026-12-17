# eventlogd — 关键系统事件持久化记录

`eventlogd` 跟随 `/dev/kmsg`，把会导致重启/卡死的关键行同时写入
`/var/upgrade/boot_events.log`（超过 64KB 自动轮转为 `boot_events.log.old`）。
`manager` 的软看门狗日志只写到 `ttyprintk/dmesg`，重启后内核日志被清空，
此工具用于保留下次排查所需证据。

## 捕获的关键字

- `software watchdog timeout` / `not responsed` / `reboot system`
- `exited abnormally` / `power timeout` / `BOOT_WATCHDOG`
- `LOWBAT` / `lowbattery`
- `Out of memory` / `Killed process` / `segfault` / `SIGSEGV`
- `soft lockup` / `hung task` / `watchdog`

## 构建

```sh
ZIG=/path/to/zig ./build.sh
```

生成 `prebuilt/eventlogd`（静态 ARM musl，约 25KB）。

## 设备端部署

```sh
# 上传 eventlogd 与启动脚本到 /var/upgrade/
cp eventlogd_init.sh /var/upgrade/eventlogd_init.sh
chmod 755 /var/upgrade/eventlogd /var/upgrade/eventlogd_init.sh
```

在 `/var/upgrade/test.sh` 中加入（`eventlogd_init.sh` 自带单实例检查）：

```sh
if [ -x /var/upgrade/eventlogd_init.sh ]; then /var/upgrade/eventlogd_init.sh; fi
```

手动启动与查看：

```sh
/var/upgrade/eventlogd_init.sh
ps | grep eventlogd
cat /var/upgrade/boot_events.log
```

测试捕获：

```sh
echo '[TEST] watchdog probe' > /dev/ttyprintk
```
