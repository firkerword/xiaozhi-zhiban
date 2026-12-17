# 小智·智伴（xiaozhi-zhiban）

## 源码来源

本项目基于 [moyu929/xiaozhi-zhiban](https://github.com/moyu929/xiaozhi-zhiban) 开发版修改，语音助手思路参考并复刻自 [78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)。本仓库为 `firkerword/xiaozhi-zhiban` 整理版，主要增加稳定性修复、待机时钟、设备 Web 增强和 launcher 菜单插件。Home Assistant 控制台已拆分到 [firkerword/xiaozhi-console](https://github.com/firkerword/xiaozhi-console)。

适用设备：智伴教育机器人 1X（内部型号 GS705B，Actions OWL 四核、uClibc、Linux 3.10）。

## 功能说明

- **语音助手 `sair`**：本地唤醒词、ASR、WebSocket 语音对话、TTS 播放、屏幕原生字幕、本地回声消除（NLMS）、MCP 工具调用、运行时可调参数、热更新、会话防息屏、每日使用时长限制。
- **设备 Web `xwebd`**：设备 `:8080` HTTP API，支持状态/配置/文件/日志/进程/插件/升级管理；开机看门狗与异常回退。
- **待机时钟 `xclock`**：无操作自动显示 800×480 时钟，9 款风格，长按 HOME 唤出，超时息屏，触摸/按键唤醒；支持机器端时钟设置（卡片分组界面，明确 +/- 与开关点击）、低电量省电、设备 Web `:8090`；旧设备端家庭聊天页与家庭留言功能已移除（入口与 `/api/message*` 接口均已删除），微聊统一走原厂 `/usr/lib/wechat.so` + 本地 `wxbridge`（`:8095`）。
- **launcher 菜单入口插件**：不修改原厂只读分区，通过独立 `.so` 插件 + 启动时 bind mount 改造菜单入口：
  - 微聊：保留原厂微聊应用与界面（`/usr/lib/wechat.so` 不改动）；新增本地微聊后端 `device/wxbridge`（`/var/upgrade/mqtt_handle` 替代已失效的厂商云端，设备端 `http://<设备IP>:8095/` 网页/手机收发文字与 AMR 语音，原版界面实时显示）
  - 推荐 → 时钟设置
  - AI课件 → AI助手（语音唤醒）
  - 售后 → 待机（立即显示时钟）
  - 收藏 → 风格（下一款时钟风格）
- **自动回滚保护**：新增菜单插件首次启动需实际点击确认，未确认或异常时下次启动自动回滚。
- **小智控制台（独立仓库）**：Home Assistant 加载项，统一控制界面整合待机时钟、设备微聊（代理 `wxbridge`）、设备 Panel、MQTT 发现和 MCP 服务。
- **云端插件仓库 `plugins/`**：插件索引和预编译文件放在主仓库 `plugins/`，设备无需 HA 即可安装；已提供 `wakecfg` 唤醒词设置插件，设备网页 `http://<设备IP>:8090/` 内置「唤醒词设置」入口，修改后重启设备生效。
- **眼睛/对话界面风格插件**：`plugins/eyes-karen/` 提供凯伦风像素电脑脸风格包（青色像素眼、放大瞳孔与白色高光、粉色声波条，已去掉嘴巴仅保留眼睛），18 种情绪参考 `esp32-sh1106-oled-emojis-web` 眼型重绘；含待机/聆听/睡眠动画、18 种情绪表情、触摸/重力感应头晕动画（60 个 SWF）和 256×256 PNG 表情包；通过 `xwplug-eyes` 插件用 `/tmp` 合并目录覆盖 `/usr/local/resource/swf/`（支持原厂根目录缺失的 `touch_*.swf`/`dizziness.swf` 等文件），不修改只读系统分区，支持 `/api/plugin/eyes/apply`、`/reset`、`/status`，重启后自动恢复上次风格；`sair` 通过 `0x23A` 广播 `sentiment` 使对话表情随 LLM `emotion` 变化。

详细模块文档见 `device/xclock/README.md`、`device/assistant/`、`device/xwebd/`、`plugins/README.md`。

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
- 触摸：点 `-` 按钮减小，点 `+` 按钮增加，点击行内其他区域仅选中不修改数值；开关行点整行切换；底部取消 / 保存并返回。
- 按键：`HOME` 切换选中项，`音量 +/-` 调整当前项，`BACK` 保存并返回。
- 设置界面 60 秒无操作会自动保存退出。

### 菜单入口

- **微聊**：原厂微聊界面 + 本地 wxbridge 后端
- **时钟**：打开时钟设置
- **AI助手**：直接触发语音助手唤醒
- **待机**：立即显示待机时钟
- **风格**：切换到下一款时钟风格并显示
- 原厂的文件、设置、通话、娱乐、宠物、学习、教材等入口保持原样。

### 家庭留言（已取消）

- 家庭留言功能已取消，设备端网页、菜单入口和 `/api/message*` 接口均已删除；聊天只保留「微聊」。

### Web 与控制台

- 设备独立控制台：`http://<设备IP>:8080/`（状态/自检/时钟风格/插件与表情包/语音助手/文件/日志/进程/系统，不依赖 HA）。
- 待机时钟 Web：`http://<设备IP>:8090/`（风格切换、时间/省电参数、唤醒词设置）。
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

> 部署顺序参考上游源码的刷机/部署流程：准备 ADB（Windows 仓库已内置）→ USB 连接设备 → 先部署 `xwebd` → 再部署 `sair` → 重启生效 → 小智平台绑定设备并配置 MCP。一键脚本会按此顺序自动完成，并额外部署 `xclock`、`wakecfg` 和 launcher 菜单插件。原厂/刷机设备默认已开启 USB ADB，首次安装前请先用 `adb devices` 确认。

### 一键安装（推荐）

**前置条件**

- **Python 3.8+**（仅使用标准库，无需安装额外依赖）。
- **ADB（Windows 已内置）**：仓库自带 `platform-tools/`（官方 Windows 版 **31.0.3**，兼容 Win7），一键脚本会优先使用，无需另外安装 ADB。
  - Linux / macOS / WSL 如未安装 ADB，请安装 platform-tools 或使用 `--adb <adb路径>` 指定。
  - 也可用 [官方下载页](https://developer.android.com/tools/releases/platform-tools) 更新 ADB；Windows 7 请使用 platform-tools **34.0.4 及以下版本**并优先 USB 2.0 端口；固件低于 **2.0.01.200907** 的旧设备建议先通过官方途径升级固件。
- **USB 数据线**（支持数据传输，非纯充电线）用于首次安装；安装后日常更新可用同一局域网无线方式。

**运行**

仓库根目录提供一键安装脚本 `install.py`：

- **Windows**：双击 `install.bat`，或在命令行运行 `python install.py`
- **Linux / macOS / WSL**：运行 `python3 install.py` 或 `./install.sh`
- **无线安装**：设备已运行 `xwebd` 时运行 `python install.py --host <设备IP>`
- 常用参数：`--no-reboot`（不自动重启）、`--no-menu`（不装菜单插件）、`--no-backup`（不备份）、`--dry-run`（只检查不修改）、`--adb <路径>`（指定 adb）

脚本会自动：
1. 检测 ADB（USB）设备，或通过 `--host` 使用无线 Telnet + `xwebd` 上传；
2. 备份 `test.sh`、`xclock.conf` 和已有二进制（空间不足时仅备份配置）；
3. 按先 `xwebd`/看门狗、后 `sair`/`xclock`/`wakecfg` 的顺序部署组件与资源；
4. 安装 launcher 菜单插件和标签资源（可用 `--no-menu` 跳过）；
5. 自动补齐 `/var/upgrade/test.sh` 启动项：`telnetd`、`/usr/bin/usb.sh ADD_FUNCTIONS adb`、`xwebd`、`boot_watchdog.sh`、`xclock`、`menu_plugin_apply.sh`；存在 `saveprofile.txt` 时自动加入 DUI profile 开机复制；
6. 默认重启设备使配置生效并给出访问地址。

**首次安装与 ADB 排查**

- 设备默认已开启 ADB；若 `adb devices` 看不到设备，先执行 `adb kill-server && adb start-server && adb devices`（Windows 可用 `platform-tools\adb.exe`），并检查数据线和 USB 口（Win7 用 platform-tools 34.0.4 及以下，旧固件先升级）。
- 仍无法识别时，可在设备 shell（串口 / 已有 Telnet / 启动脚本）执行 `/usr/bin/usb.sh ADD_FUNCTIONS adb`（或 `mass_adb`），或把该行加入 `/var/upgrade/test.sh` 后重启；用 `ps | grep adbd` 和 `cat /sys/class/android_usb/android0/functions` 确认包含 `adb`。
- 首次使用菜单插件时，重启后请依次点击 **时钟、AI助手、待机、风格** 生成确认标记，否则下次启动会自动回滚。

**访问 `:8080` / `:8090` 的前提**

- 设备已开机并已连接 WiFi，且电脑与设备在同一局域网（路由器未开启 AP 隔离/客户端隔离）。
- 设备已部署并启动 `xwebd`（设备管理 `:8080`）和 `xclock`（待机时钟 `:8090`）；首次安装需重启设备后才会启动。
- 已获取设备当前局域网 IP：可在路由器后台查看，或在设备上执行 `ip -4 addr show wlan0`，Windows 可用 `platform-tools\adb.exe shell "ip -4 addr show wlan0"` 查看 `inet` 地址。
- 仅用 USB 连接、设备暂未联网时无法通过局域网 IP 访问；可临时使用 ADB 端口转发：`platform-tools\adb.exe forward tcp:8080 tcp:8080`，然后浏览器打开 `http://127.0.0.1:8080/`（待机时钟同理转发 `tcp:8090` 后打开 `http://127.0.0.1:8090/`）。
- 一键脚本在 ADB 模式下会自动读取设备 WiFi IP 并打印访问地址；读取不到时会提示检查联网状态和 USB 转发方式。

### 手动安装步骤（可选）

> 以下命令用 `adb`、`curl` 或设备 Telnet 均可执行；`<设备IP>` 请替换为设备实际局域网地址。首次安装前务必备份原设备 `/var/upgrade` 和当前可用的 `sair`/`xwebd`/`xclock`。

### 1. 准备工具

- Windows 可直接使用仓库内置的 `platform-tools\adb.exe`（下文命令中的 `adb` 均可替换为 `platform-tools\adb.exe`）；或安装 platform-tools 并确认 `adb devices` 能识别设备，也可直接用浏览器访问设备 `xwebd` 的 `:8080` 接口。识别不到设备时按上方「首次安装与 ADB 排查」处理。
- 确保电脑和设备在同一局域网，设备已连接 WiFi。
- 准备好待机时钟 Web 文件：`device/xclock/web/`、`device/xclock/assets/previews/`。
- 如从源码编译，需要 Linux/WSL 和对应的 uClibc 交叉工具链（见第 8 节）。

### 2. 部署设备管理服务 `xwebd`（建议先装）

```sh
adb push device/xwebd/prebuilt/xwebd /var/upgrade/xwebd
adb shell "chmod 755 /var/upgrade/xwebd"
```

确认 `/var/upgrade/test.sh` 中包含以下启动项（若已有则不要重复添加；一键脚本会自动补齐）：

```sh
/usr/bin/usb.sh ADD_FUNCTIONS adb
busybox telnetd -p 23 -l /bin/sh
[ -f /var/upgrade/saveprofile.txt ] && cp -f /var/upgrade/saveprofile.txt /tmp/saveprofile.txt
if [ -x /var/upgrade/xwebd ]; then cd /var/upgrade && ./xwebd -d; fi
/var/upgrade/boot_watchdog.sh
```

重启设备后，在满足上方「访问 `:8080` / `:8090` 的前提」时浏览器访问 `http://<设备IP>:8080/` 应能看到状态页（或先用 `adb forward tcp:8080 tcp:8080` 访问 `http://127.0.0.1:8080/`）。后续文件上传可直接使用无线接口：

```sh
curl -X POST -H "X-Filename: clock/xclock" --data-binary @device/xclock/prebuilt/xclock \
  http://<设备IP>:8080/api/upload
```

### 3. 部署语音助手 `sair`

```sh
adb push device/assistant/prebuilt/sair /var/upgrade/sair
adb shell "chmod 755 /var/upgrade/sair"
```

- 系统会优先从 `/var/upgrade/sair` 启动语音助手，无需修改系统只读分区。
- 如需修改唤醒词，可上传 `device/wakecfg/prebuilt/wakecfg` 到 `/var/upgrade/wakecfg`，运行 `wakecfg show` 查看或 `wakecfg set` / `wakecfg setcustom` 配置（详见 `device/wakecfg/README.md`）。
- 之后在小智平台完成绑定并配置 MCP 接入点，详见第 4 节。

### 4. 配置小智 AI 与 MCP

1. 访问 [xiaozhi.me](https://xiaozhi.me/) 注册/登录账号。
2. 在设备管理或小智控制台查看设备激活码，添加设备并输入激活码完成绑定。
3. **关闭 OTA 升级**，防止官方固件覆盖自定义 `sair`。
4. 在小智控制台「配置智能体角色」→「MCP 设置」获取 MCP 接入点 URL。
5. 将 MCP URL 填入「小智控制台」控制面板的语音助手配置中并保存。
6. 对设备说已配置的唤醒词（默认「智伴智伴」，另有「小智小智」「你好小智」），听到提示音后即可对话。

### 5. 部署待机时钟 `xclock`

```sh
adb shell "mkdir -p /var/upgrade/clock/web /var/upgrade/clock/previews"
adb push device/xclock/prebuilt/xclock /var/upgrade/clock/xclock
adb push device/xclock/xclock.conf /var/upgrade/clock/xclock.conf
adb push device/xclock/web/ /var/upgrade/clock/web/
adb push device/xclock/assets/previews/ /var/upgrade/clock/previews/
adb shell "chmod 755 /var/upgrade/clock/xclock"
```

在 `/var/upgrade/test.sh` 中添加启动项：

```sh
if [ -x /var/upgrade/clock/xclock ]; then
  (cd /var/upgrade/clock && ./xclock -d </dev/null >>/var/upgrade/clock/clock.log 2>&1 &)
fi
```

常用配置在 `/var/upgrade/clock/xclock.conf`：`ENABLE`（开关）、`IDLE_SEC`（无操作进入时钟秒数）、`CLOCK_SEC`（显示时长）、`VOICE_END_SEC`（语音结束回时钟）、`HOME_LONGPRESS_MS`（长按 HOME 唤出时长）、`STYLE`（风格）、`POWER_SAVE*`（低电量省电）。修改后可在设备 Web `:8090` 或重启 `xclock`/设备生效。

### 6. 可选：launcher 菜单插件

菜单插件采用独立 `.so` + 启动时 bind mount 方案，不修改原厂只读分区：

1. 将插件文件放到 `/var/upgrade/menu_plugin/`（`xclock_settings.so`、`assistant_wake.so`、`show_clock.so`、`next_style.so` 及配套 `launcher_zh_CN*.str`）。
2. 将启动脚本 `menu_plugin_apply.sh` 放到 `/var/upgrade/menu_plugin_apply.sh` 并 `chmod 755`。
3. 在 `/var/upgrade/test.sh` 末尾添加：
   ```sh
   /var/upgrade/menu_plugin_apply.sh
   ```
4. 重启设备后菜单会显示改造后的入口；**首次启动后请逐个点击确认**，确认标记生成后才会长期保留，否则下次启动自动回滚。

### 7. 安装 Home Assistant「小智控制台」

1. Home Assistant → **设置** → **加载项** → **加载项商店**。
2. 右上角 **⋮** → **仓库**，添加 `https://github.com/firkerword/xiaozhi-console`。
3. 安装「小智控制台（待机时钟 + Panel）」并启动。
4. 在加载项配置里填写 `xclock_url`（通常 `http://<设备IP>:8090`）、`device_host`（设备 IP）、`xwebd_port`（默认 `8080`）；需要 MQTT 自动发现时填写 MQTT Broker 参数。
5. 启动后从侧边栏打开「小智控制台」，顶部切换「待机时钟」/「控制面板」；MCP 服务默认为 `http://<加载项地址>:8095/mcp`。

### 8. 从源码编译（可选）

环境：Linux/WSL；uClibc 交叉工具链 `arm-buildroot-linux-uclibcgnueabi_sdk-buildroot`；`xclock` 可用 Zig 0.13+ 编译。

```sh
# 语音助手 sair（输出 device/assistant/build/sair）
cd device/assistant && bash build.sh

# 设备 Web xwebd（输出 device/xwebd/build/xwebd）
cd device/xwebd && bash build.sh

# 待机时钟 xclock（输出 device/xclock/prebuilt/xclock，需安装 zig）
cd device/xclock && bash build.sh
```

`build.sh` 默认在项目根目录 `toolchain/arm-buildroot-linux-uclibcgnueabi_sdk-buildroot` 查找工具链，也可通过 `SDK_PATH=/path/to/toolchain bash build.sh` 指定。

### 9. 更新、验证与回退

- 语音助手热更新：将新文件上传为 `/var/upgrade/sair_new`，在「小智控制台」中点击语音助手热更新，或执行：
  ```sh
  curl -X POST http://<设备IP>:8080/api/assistant/upgrade
  ```
- `xwebd`/`xclock` 更新：上传覆盖原文件并 `chmod 755`，重启设备或对应进程。
- 验证：浏览器打开 `http://<设备IP>:8080/` 和 `http://<设备IP>:8090/`；设备端可查看 `/var/upgrade/xiaozhi.log`、`/var/upgrade/clock/clock.log`。
- 回退：恢复备份的 `/var/upgrade/sair`、`xwebd`、`/var/upgrade/clock/` 和 `test.sh`；菜单插件异常时删除确认标记或保留 `.disabled` 标记后重启回滚。
- 连续多次启动失败时，开机看门狗会自动删除 `/var/upgrade/sair`，回退到原厂语音助手。

## 目录结构

```text
plugins/            云端插件仓库（index.json + 插件预编译/清单）
device/assistant/   sair 语音助手源码与预编译二进制
device/xwebd/       xwebd 设备 Web 守护进程
device/xclock/      待机时钟源码、素材、Web 与预编译二进制
device/menu_plugin/ launcher 菜单插件源码、预编译 .so 与挂载脚本
device/wakecfg/     唤醒配置工具
platform-tools/     仓库内置 Windows ADB（官方 31.0.3，一键安装直接使用）
install.py          一键安装/更新脚本（配套 install.bat / install.sh）
xclock-hub/         原飞牛/Docker 版时钟控制台（保留）
```

## 更新记录

### 2026-12-17

**xwebd 1.6.8 电池低电量 / 充满电语音提醒（xwplug-battery 1.1.0）**

- 低电量提醒：未插电且电量 ≤20% 或电压 ≤3.55V 连续 60 秒确认后，播放“小主人，我快没电了，请及时给我充电。”；持续低电每 10 分钟提醒一次；缺失时回退原生 TTS 低电语音（id=10）。
- 充满电提醒：插电且状态为 Full（或 100% 且电流接近 0）连续 60 秒确认后，播放“小主人，电已经充满啦，记得拔掉充电器哦。”；已改用更柔和的神经网络中文女声（16k PCM），每轮充电只提醒一次，拔电/电量降到 99% 以下后重置。
- `:8080` / HA 控制台系统服务补全：新增面板开机自启动、Telnet 终端可切换开关，完整展示看门狗/核心服务受保护状态；进程页补全所有可控进程的启动/停止/重启操作（核心/系统进程操作前二次提示）。
- 新增短生命周期播放 helper `batt_prompt`（直接调用设备原生 `audio_service` 播放 16k PCM WAV，不占用 `music_player`，无常驻进程），需部署 `/var/upgrade/batt_prompt`、`battery_low.wav`、`battery_full.wav`；日志 `/var/upgrade/battery_reminder.log`，状态保存在 `xwplug_battery.conf`。
- 原生链路参考：设备原厂 Package.dat 有低电提示音 id=10，但原生低电链实测不触发；现由电池守护插件主动检测并触发提醒。

**xwebd 1.6.7 独立控制台增强 / 亮度滑块 / 内置插件仓库**

- `:8080`「状态」页新增「电池详情」卡片：电池状态（充电中/放电待机 + 原始状态）、当前电量、电压、电流、估算容量、预计充满/可用时间、低电标记，随状态页每 5 秒刷新。
- 插件仓库新增独立「经典 emo 表情包」资源包（18 张 PNG，可单独安装到 `/var/upgrade/stickers/emo/`），并修正凯伦像素眼两组表情包名称乱码。
- 已安装插件卡片恢复设置项：灯控插件内嵌亮度滑块、持久生效/呼吸灯/按键背光开关；唤醒词插件内嵌唤醒词与阈值编辑；电池插件显示电压/电流/电量详情。
- `:8080` / `:8090` / HA 控制台时钟页把待机时钟、低电量省电开关改为滑块开关，省电模式亮度与屏幕亮度滑块并排显示；助手页布尔开关也改为滑块样式。
- `xwebd` 上传接口自动创建多级子目录，支持表情包资源包安装。
- 省电模式亮度统一改为 1–100% 滑块（100% = 满亮度 900，默认 200 约显示 22%）：`:8090`、`:8080` 时钟页与 HA 控制台时钟页同步调整；`xclock` 配置范围放宽为 10–900。
- 插件仓库索引与文件下载追加时间戳参数，减少 GitHub raw CDN 缓存导致新发布插件不显示的问题。
- `:8080` 独立控制台「时钟」页新增时间参数、低电量省电参数设置与时间设置底部的 1–100% 屏幕亮度滑块；亮度通过灯控插件即时生效并持久化，重启后保持。
- `:8080` 独立控制台「助手」页补全基础设置：监听模式、AEC 回声消除、日志级别、开机推送、监听/会话超时、唤醒冷却、WS 心跳、息屏空闲、DNS 缓存、自定义 WS 地址、MCP 接入点、音频预缓存、音量，以及每日使用时长限制（启用、每日上限、延迟工具、生效星期与时间段）。
- `:8090` 待机时钟 Web「时间设置」最底部新增 1–100% 屏幕亮度滑块，拖动即时调整设备背光；`xclock /api/styles` 同步返回省电相关配置字段。
- 插件仓库补齐内置插件（电池守护、框架演示、文件管理、灯控管理、进程管理）的二进制与 manifest，设备上删除后可直接从插件仓库重新安装；`xwplug-lights` 仅调整亮度时自动开启持久化。

**插件化与唤醒词远程设置**

- 新增云端插件目录 `plugins/`（`index.json` + `manifest.json`），继续使用主仓库作为插件源；设备无 HA 也能通过 xwebd 插件网关安装/卸载。
- 新增 `xwplug-wakecfg` 插件：远程读取/修改主唤醒词、自定义唤醒词与阈值，带拼音/阈值校验，修改后写入设备配置分区并提示重启生效。
- 设备待机时钟网页 `:8090` 新增「唤醒词设置」卡片，手机在同一局域网可直接打开配置，不依赖 HA 或电脑 Panel。
- 后续菜单插件、眼睛 SWF 样式、家庭聊天等按同一插件格式发布，大资源按需下载到 `/tmp` 或外置存储。

**凯伦风像素眼与 `eyes` 插件（1.5.0）**

- 表情包 1.5.0：再次缩小像素眼到 9x10 像素格 PX=14（单眼 158×176，左右对称居中，EYE_Y=124），仅保留眼睛、去掉所有嘴巴；同时放大深色瞳孔与白色高光（`lively_pattern`）让眼神更有神、不呆板，聆听时瞳孔左右移动；18 种情绪命名与眼型参考 [esp32-sh1106-oled-emojis-web](https://github.com/lsa709680-source/esp32-sh1106-oled-emojis-web) 重绘（`normal / angry / glee / happy / sad / worried / focused / annoyed / surprised / skeptic / frustrated / unimpressed / sleepy / suspicious / squint / furious / scared / awe`），含 18 张同名无嘴 PNG 表情；聆听、睡眠、触摸和头晕动画同步改为纯眼睛版本。
- 美化 `plugins/eyes-karen/` 像素电脑脸风格包：青色像素大眼上移、嘴巴与底部字幕保持间距、布局更舒展；含 `idle`/`recognize`/`sleep` 动画、18 种情绪表情 SWF、触摸/重力感应动画及 18 张 PNG 表情包，共 60 个 SWF（覆盖原厂根目录 / `cmd_emotion` / `sentiment` / `gsensor` / `idle` 触摸资源，并补齐 wiki `emoj_flash` 所需根目录 `touch_face_cute.swf`、`touch_face_angery.swf`、`touch_forehead.swf`、`dizziness.swf`、`fear.swf`、`hit_mouth.swf`）。
- `xwplug-eyes` 改为 `/tmp/eyes_orig` + `/tmp/eyes_merged` 合并目录覆盖：先镜像原厂 `/usr/local/resource/swf/`（目录真实创建、原文件符号链接），再复制风格文件覆盖并整体 bind mount 到 `/usr/local/resource/swf/`；能够提供原厂根目录不存在的新文件，同时保留原厂其它资源。`GET /api/plugin/eyes/status`、`POST /apply`、`POST /reset` 和重启自动恢复均支持，失败自动回滚，不修改只读系统分区。
- `sair` 4.2.8：处理 LLM `emotion` 时除原 `MSG_SAIR_EMOTION(0x236)` 外，映射为中文情绪并通过 wiki 实际处理的 `0x23A` 云自定义命令广播 `{"sentiment":"高兴/生气/失望/惊讶/恐惧/..."}`，对话表情可随情绪切换（`api_server` 增加调试命令 `emote`）。
- 修复自生成 SWF 的设备播放兼容问题（Swfdec/MMM 播放器：StraightEdgeRecord 的 NumBits 实际位宽为 NumBits+2；单 shape 多条路径改用单像素块 shape + `PlaceObject2` 平移复用；补齐 uClibc `__isoc99_sscanf` 兼容转发）。
- 已在设备验证：`xwplug-eyes` 在线，应用 `karen` 1.5.0 后 60 个 SWF 覆盖成功（`merged:true`）；纯眼睛无嘴表情与设备截图显示单眼约 158×176、居中协调且瞳孔高光更有神，聆听/高兴表情正常；`reset` 可恢复原厂，重新 `apply` 正常；插件重启后自动恢复样式。`sair` 4.2.8 热更新运行正常。

**旧家庭聊天移除与微聊统一**

- 移除旧设备端家庭聊天页 `/api/chat/open`、`/api/chat/send` 及设备 Web `:8090` 中的 `CHAT_URL` 配置项；`xclock` 不再进入旧聊天页。
- 时钟设置界面重做：深色卡片分组、选中高亮、明确的 `-`/`+` 按钮与开关控件；数值/风格行点 `-` 减小、点 `+` 增加，点击其他区域仅选中不修改数值，开关行点任意位置切换，底部「取消 / 保存并返回」，触摸按下即触发，按键 HOME 切换选中项、音量 +/- 调整、BACK 保存返回。
- 微聊统一由设备端 wxbridge（`:8095`，原版界面实时同步，本地读写 `/mnt/udisk/wechat/original/`）和统一控制台「微聊」标签提供，不依赖外部云端。
- 像素点阵风格改为纯黑底 + 白色 6×10 方块点阵 `HH:MM:SS`（每个数字 6 列 × 10 行、2 格宽笔画，六位同尺寸；冒号为上下两个 2×2 方块；底部暗色小号点阵日期）；顶部图标改为参考像素风的小号图标：块状 WiFi、小号点阵百分比、左正极像素电池（5 格竖向电量条，低电量橙色、充电显示绿色像素闪电）；底部细线上一只小号像素猫以 4 帧腾跃跑姿奔跑（前后腿成对摆动、轻微腾空起伏 + 速度线，10 秒跑完一轮后重头继续），顶部中间为简洁小号像素猫脸（33×27px，两侧各两根方块胡须，正常/眨眼/开心/惊讶 4 种表情每 2.5 秒切换）；设备风格中心与仓库预览图同步更新。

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
- 已改造入口：推荐→时钟、AI课件→AI助手、售后→待机、收藏→风格；微聊保留原厂微聊应用与样式（不覆盖 `/usr/lib/wechat.so`）；取消息屏入口。
- 新增一键安装/更新脚本 `install.py`（配套 `install.bat` / `install.sh`）及 `device/menu_plugin/` 部署文件，支持 ADB 或无线 Telnet+`xwebd`，自动备份、补齐启动项并重启。

**安装脚本与文档**

- 仓库内置官方 Windows `platform-tools/`（ADB 31.0.3，兼容 Win7），一键脚本优先使用，实现下载后双击即装，无需另装 ADB。
- 参考上游源码的刷机/部署流程完善首次安装：一键脚本按先 `xwebd`、后 `sair` 等组件的顺序部署，并自动补齐 `telnetd`、`/usr/bin/usb.sh ADD_FUNCTIONS adb`、DUI `saveprofile.txt` 开机复制启动项；补充前置条件、部署顺序与 ADB 排查说明。
- 补充访问 `:8080` / `:8090` 的前提说明（设备联网、同一局域网、服务已启动）；ADB 模式自动读取设备 WiFi IP，读取不到时提示 USB 端口转发访问方式。

**小智控制台（`firkerword/xiaozhi-console`）**

- 拆分独立仓库并更新至 `1.0.10`：待机时钟 + Panel 合并单页、隐藏重复风格卡片、家庭留言桥接、低电量省电参数、设备自动发现、MQTT 自动发现、MCP 服务。

### v2.4.7 / xwebd v1.2.5（2026-08-27）

- 第一批深度重构：本地 NLMS AEC、原生关机动画链、每日使用时长限制、会话息屏、xwebd 亮度持久化、MCP 接入、OTA 热更新、看门狗布局校准、原生字幕通道等。
