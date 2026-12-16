# 小智·智伴（xiaozhi-zhiban）

## 源码来源

本项目基于 [moyu929/xiaozhi-zhiban](https://github.com/moyu929/xiaozhi-zhiban) 开发版修改，语音助手思路参考并复刻自 [78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)。本仓库为 `firkerword/xiaozhi-zhiban` 整理版，主要增加稳定性修复、待机时钟、设备 Web 增强和 launcher 菜单插件。Home Assistant 控制台已拆分到 [firkerword/xiaozhi-console](https://github.com/firkerword/xiaozhi-console)。

适用设备：智伴教育机器人 1X（内部型号 GS705B，Actions OWL 四核、uClibc、Linux 3.10）。

## 功能说明

- **语音助手 `sair`**：本地唤醒词、ASR、WebSocket 语音对话、TTS 播放、屏幕原生字幕、本地回声消除（NLMS）、MCP 工具调用、运行时可调参数、热更新、会话防息屏、每日使用时长限制。
- **设备 Web `xwebd`**：设备 `:8080` HTTP API，支持状态/配置/文件/日志/进程/插件/升级管理；开机看门狗与异常回退。
- **待机时钟 `xclock`**：无操作自动显示 800×480 时钟，9 款风格，长按 HOME 唤出，超时息屏，触摸/按键唤醒；支持机器端时钟设置、低电量省电、家庭留言、设备 Web `:8090`。
- **launcher 菜单入口插件**：不修改原厂只读分区，通过独立 `.so` 插件 + 启动时 bind mount 改造菜单入口：
  - 微聊 → 留言（家庭留言）
  - 推荐 → 时钟设置
  - AI课件 → AI助手（语音唤醒）
  - 售后 → 待机（立即显示时钟）
  - 收藏 → 风格（下一款时钟风格）
- **自动回滚保护**：新增菜单插件首次启动需实际点击确认，未确认或异常时下次启动自动回滚。
- **小智控制台（独立仓库）**：Home Assistant 加载项，提供待机时钟、设备 Panel、家庭留言桥接、MQTT 发现和 MCP 服务。

详细模块文档见 `device/xclock/README.md`、`device/assistant/`、`device/xwebd/`。

## 已知问题

- 唤醒词使用设备原生模型，暂不支持自定义。
- Realtime 模式的本地 AEC 为软件兜底，消回声效果取决于实际声学环境；效果不佳时可使用 AutoStop 模式。
- MQTT+UDP 协议栈目前受官方网关兼容性限制，实际使用 WebSocket 模式。
- 原厂 launcher 的 12 个菜单卡片固定在 `launcher.res` 资源中，未改造入口无法通过插件安全隐藏；强行修改 `.desktop` 会导致入口失效或标签错位。
- 设备内存约 56MB、用户分区约 9.8MB，升级前需注意可用空间；`/var/upgrade` 为 vfat，不支持符号链接。
- Windows 7 或过低固件版本可能无法正常使用新版 adb 连接设备。
- 项目依赖设备原厂闭源库与硬件接口，仅适用于对应固件/硬件版本，升级系统前务必备份。

## 安装方法

1. 备份设备 `/var/upgrade` 目录和当前可用的 `sair`、`xwebd`、`xclock`。
2. 将 `device/assistant/prebuilt/sair`、`device/xwebd/prebuilt/xwebd` 上传到设备 `/var/upgrade/`，设置可执行权限，并确保 `/var/upgrade/test.sh` 启动它们。
3. 将 `device/xclock/prebuilt/xclock`、`xclock.conf`、`web/`、`previews/` 上传到 `/var/upgrade/clock/`，在 `test.sh` 中启动 `xclock`。
4. 可选：将 `device` 侧菜单插件上传到 `/var/upgrade/menu_plugin/`，并配置 `/var/upgrade/menu_plugin_apply.sh` 在启动时加载；首次启动后点击确认新入口，未确认会自动回滚。
5. 设备 Web 访问 `http://<设备IP>:8080/`，待机时钟 Web 访问 `http://<设备IP>:8090/`。
6. Home Assistant 安装：在加载项商店添加仓库 `https://github.com/firkerword/xiaozhi-console`，安装「小智控制台」并启动。

从源码编译 `sair` 需要设备对应的 uClibc 交叉工具链，详见 `device/assistant/build.sh`。

## 目录结构

```text
device/assistant/   sair 语音助手源码与预编译二进制
device/xwebd/       xwebd 设备 Web 守护进程
device/xclock/      待机时钟源码、素材、Web 与预编译二进制
device/wakecfg/     唤醒配置工具
xclock-hub/         原飞牛/Docker 版时钟控制台（保留）
```

## 更新记录

### 2026-12-16

- `sair 4.2.7`：会话中忽略外部 `MSG_SAIR_AI_STOP`，避免被平台误中断；连续对话重置会话计时；监听超时放宽至 30 秒。
- `sair 4.2.5`：移除重复云端“我在”回复，保留原生唤醒提示音。
- `sair 4.2.4`：字幕改回 launcher 原生蓝色字幕胶囊，不再暂停 launcher 或写 framebuffer。
- `sair 4.2.3`：TTS 播放期间停止上行录音，修复回声自对话。
- `xclock`：新增机器端设置界面、低电量省电、家庭留言、9 款风格双缓冲防闪烁、设置页即时整行触摸、息屏/唤醒防黑屏、设置页看门狗续期、返回 launcher 菜单优化（单次 HOME）。
- 新增 launcher 独立菜单插件及自动回滚机制：留言、时钟设置、AI助手、待机、风格。
- 小智控制台拆分并更新至 `1.0.10`：单页合并、Panel 去重、家庭留言桥接、省电参数。

### 更早版本

- 增加 `xwebd` Web 管理、`xclock` 待机时钟、开机看门狗回退、会话防息屏、MCP 支持、OTA 热更新、音频预缓存、原生关机动画等。
