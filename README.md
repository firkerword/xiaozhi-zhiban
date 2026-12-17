# 小智·智伴（xiaozhi-zhiban）

面向智伴 1X（GS705B）的增强固件组件：语音助手、待机时钟、设备控制台、本地微聊、插件系统与菜单入口。

- 适用设备：智伴教育机器人 1X（GS705B，Actions OWL 四核 / uClibc / Linux 3.10）
- 基于 [moyu929/xiaozhi-zhiban](https://github.com/moyu929/xiaozhi-zhiban) 修改，语音助手思路参考 [78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)
- Home Assistant 控制台：[firkerword/xiaozhi-console](https://github.com/firkerword/xiaozhi-console)

## 功能

- **语音助手 `sair`**：本地唤醒、WebSocket 对话、字幕/表情、回声消除、MCP、每日使用时长限制，可在线调参。
- **待机时钟 `xclock`**：800×480 息屏时钟，9 款风格，进入方式可选长按/双击 HOME 或长按/短按返回键，低电量省电，时间与亮度设置。
- **设备控制台 `:8080`**：不依赖 HA，状态/电池详情、时钟设置、插件与表情包、助手设置、文件、日志、进程、系统服务。
- **待机时钟网页 `:8090`**：风格切换、时间/省电设置、亮度滑块、唤醒词设置。
- **本地微聊 `:8095`**：保留原版微聊界面，本地收发文字/AMR 语音，不依赖云端。
- **菜单入口插件**：微聊保留原样；推荐→时钟、AI课件→AI助手、售后→待机、收藏→风格。
- **插件仓库**：唤醒词设置、像素眼表情包（凯伦像素眼 + 经典 emo 融合包，安装后在原厂/凯伦/emo 三套表情包间切换）、电池守护、框架演示、文件管理、灯控管理、进程管理。
- **电池提醒**：低电量语音提醒充电、充满电语音提醒（可在电池插件卡片关闭满电提示音）。
- **HA 控制台**：安装「小智控制台」加载项后，可在 Home Assistant 侧边栏管理设备（概览/时钟/微聊/插件/助手/文件/日志/进程/系统）。

## 快速安装

前置：Python 3.8+、USB 数据线（首次安装）或设备已联网并运行 `xwebd`。

```text
Windows：双击 install.bat，或 python install.py
Linux/macOS：python3 install.py
无线安装：python install.py --host <设备IP>
```

常用参数：`--no-reboot`、`--no-menu`、`--dry-run`、`--adb <路径>`。

一键脚本会自动部署/备份 `xwebd`、`sair`、`xclock`、`wxbridge`、电池提醒文件及菜单插件，并补齐 `/var/upgrade/test.sh` 启动项。首次使用菜单插件后，请重启并依次点击 **时钟、AI助手、待机、风格** 确认入口。

> 升级前建议备份 `/var/upgrade`。设备内存约 56MB、用户分区约 9.8MB，注意可用空间。

## 访问地址

| 功能 | 地址 |
|---|---|
| 设备控制台 | `http://<设备IP>:8080/` |
| 待机时钟网页 | `http://<设备IP>:8090/` |
| 本地微聊 | `http://<设备IP>:8095/` |
| HA 控制台 | Home Assistant 侧边栏「小智控制台」 |

## 使用提示

- **唤醒词**：默认「智伴智伴」，另有「小智小智」「你好小智」；可在 `:8090` 唤醒词设置中修改，重启后生效。
- **时钟**：无操作自动进入时钟，长按 HOME 约 1.5 秒松手可随时唤出；时钟页短按 HOME 或触摸返回桌面。
- **时钟设置**：launcher「时钟」进入；`HOME` 切换项，`+/-` 调整，`BACK` 保存返回。
- **电池详情**：在 `:8080`「状态」或 HA 控制台「概览」查看电压、电流、电量、估算容量与预计充/放电时间。

## 仓库结构

```text
device/assistant/       语音助手 sair
device/xclock/          待机时钟 xclock
device/xwebd/           设备控制台 xwebd 与内置插件
device/battery_reminder/ 电池语音提醒 helper 与提示音
device/wxbridge/        本地微聊后端
device/menu_plugin/     launcher 菜单插件
device/bootlog/         看门狗 / 内存监控 / 事件日志
plugins/                插件仓库（index.json 与各插件资源）
install.py              一键安装/更新脚本
```

更多细节见各模块 README：`device/xclock/README.md`、`device/xwebd/`、`plugins/README.md`。
