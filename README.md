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

## 使用说明

### 语音助手

- 主唤醒词：**“智伴智伴”**（`zhi ban zhi ban`，阈值 0.28）
- 已配置自定义唤醒词：**“小智小智”**（`xiao zhi xiao zhi`，阈值 0.34）、**“你好小智”**（`ni hao xiao zhi`，阈值 0.36）
- 说出任意一个唤醒词，听到提示音后直接说问题即可。
- 唤醒词可通过 `device/wakecfg show` 查看，用 `wakecfg set` / `wakecfg setcustom` 修改（修改后需重启设备；建议保留主唤醒词）。
- 语音会话中可通过 HOME/BACK 按键主动退出。
- 语音唤醒、TTS 播放期间屏幕会由 launcher 原生界面显示字幕/表情，不需要额外操作。

### 待机时钟 `xclock`

- 无操作达到 `IDLE_SEC`（默认 30 秒）自动显示待机时钟。
- **长按 HOME 键约 1.5 秒后松手**可随时唤出时钟。
- 时钟显示 `CLOCK_SEC`（默认 30 秒）后自动息屏；息屏时功能键背光同步熄灭。
- 息屏状态下触摸屏幕或按 HOME 会直接重新显示时钟；时钟界面触摸屏幕或短按 HOME 返回 launcher 桌面菜单。
- 低电量省电开启且未充电电量低于阈值时，会自动降低背光并缩短时钟显示时间。

### 时钟设置

- 从 launcher 菜单点击 **「时钟」** 进入设置界面。
- 触摸：直接点按整行或按钮即可调整；`-` 减少、`+` 增加，开关行点整行切换，底部左侧取消、右侧保存并返回。
- 按键：`HOME` 切换选中项，`音量 +/-` 调整当前项，`BACK` 保存并返回。
- 设置界面 60 秒无操作会自动保存退出。

### 菜单入口

- **留言**：打开家庭留言界面
- **时钟**：打开时钟设置
- **AI助手**：直接触发语音助手唤醒
- **待机**：立即显示待机时钟
- **风格**：切换到下一款时钟风格并显示
- 原厂的文件、设置、通话、娱乐、宠物、学习、教材等入口保持原样。

### 家庭留言

- 在设备 Web `http://<设备IP>:8090/` 或 Home Assistant「小智控制台」中发送文字。
- 设备全屏显示留言（自动换行、显示署名），触摸屏幕或按键即关闭，30 秒后自动关闭。
- 最近一条留言会保存在设备上，可通过菜单「留言」重新打开。

### Web 与控制台

- 待机时钟 Web：`http://<设备IP>:8090/`（风格切换、时间/省电参数、家庭留言）。
- 设备管理 Web：`http://<设备IP>:8080/`（设备状态、配置、文件、日志、插件等）。
- Home Assistant：安装「小智控制台」后，侧边栏一个面板包含「待机时钟」「控制面板」，并提供 MCP 服务。

## 已知问题

- 唤醒词支持主唤醒词和自定义槽位，但受设备原生 DUI 模型限制，新唤醒词识别效果受距离/环境影响，建议保留主唤醒词并实机确认。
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

**语音助手 `sair`**

- `4.2.7`：会话进行中忽略平台外部 `MSG_SAIR_AI_STOP`，避免被系统广播误中断。
- `4.2.6`：连续多轮对话每轮重置会话计时；监听超时放宽至 30 秒。
- `4.2.5`：移除重复的云端“我在”回复，保留原厂唤醒提示音。
- `4.2.4`：字幕改回 launcher 原生 `0x233` 蓝色字幕胶囊，不再暂停 launcher 或写 framebuffer。
- `4.2.3`：TTS 播放期间暂停上行录音，修复回声自对话死循环。
- `4.2.2`：语音唤醒时退出原厂屏保/点亮屏幕，避免黑屏冻结；增加会话防息屏、唤醒音频预缓存、语音状态字幕、快速回时钟。
- 自定义唤醒词：新增 `wakecfg` 工具，支持主唤醒词与自定义槽位；`sair` 支持 `0x239` 自定义唤醒 IPC；已配置「智伴智伴」「小智小智」「你好小智」；修复启动日志崩溃。
- 稳定性：P0 JSON 解析/响应转义/安全拷贝加固并新增测试；看门狗紧急回退只删除 `sair`，保留 `xwebd`、配置和 `xclock`。

**待机时钟 `xclock`**

- 新增 800×480 待机时钟与 9 款风格（forest / aurora / gradient / neon / pixel / eink / flip / smart / led），内置 Web 风格中心 `:8090`；双缓冲渲染消除每秒闪烁。
- 长按 HOME 松手唤出（避免儿童锁循环播报）；默认使用设备本地时间；开机输入设备自动重试。
- 机器端设置界面：支持整行即时触摸、HOME 切换、音量 +/- 调整、BACK 保存返回；移除时钟界面内的设置入口。
- 低电量省电：未充电且低电量时自动降低背光、缩短显示时间；设备设置页、Web 和 HA 控制台均可设置。
- 家庭留言：设备 Web / HA 控制台发送文字，设备全屏显示（自动换行/署名），任意触摸/按键或 30 秒关闭并保存最近留言。
- 息屏与唤醒：同步功能键背光；息屏触摸直接显示时钟，消除黑屏过渡；设置页停留期间续期 launcher 看门狗并重置系统屏保计时，避免自动退出或突然息屏。
- 返回 launcher 菜单：先退出系统屏保再注入单次 HOME，避免待机眼睛动画闪现，取消双击 HOME 策略。
- 新增菜单插件 API：`/api/settings/open`、`/api/message/open`、`/api/show`、`/api/style/next`、`/api/sleep`。

**launcher 菜单插件**

- 改为独立 `.so` 插件 + 开机 bind mount，不修改原厂 `.desktop`/只读分区，带首次点击确认和自动回滚保护。
- 已改造入口：微聊→留言、推荐→时钟、AI课件→AI助手、售后→待机、收藏→风格；取消息屏入口。

**小智控制台（`firkerword/xiaozhi-console`）**

- 拆分独立仓库并更新至 `1.0.10`：待机时钟 + Panel 合并单页、隐藏重复风格卡片、家庭留言桥接、低电量省电参数、设备自动发现、MQTT 自动发现、MCP 服务。

### v2.4.7 / xwebd v1.2.5（2026-08-27）

- 第一批深度重构：本地 NLMS AEC、原生关机动画链、每日使用时长限制、会话息屏、xwebd 亮度持久化、MCP 接入、OTA 热更新、看门狗布局校准、原生字幕通道等。
