# 小智·智伴（xiaozhi-zhiban）

面向智伴 1X（GS705B）的增强固件组件：语音助手、待机时钟、设备控制台、本地微聊、插件系统与菜单入口。

- 适用设备：智伴教育机器人 1X（GS705B，Actions OWL 四核 / uClibc / Linux 3.10）
- 基于 [moyu929/xiaozhi-zhiban](https://github.com/moyu929/xiaozhi-zhiban) 修改，语音助手思路参考 [78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)
- Home Assistant 控制台：[firkerword/xiaozhi-console](https://github.com/firkerword/xiaozhi-console)

## 功能

- **语音助手 `sair`**：本地唤醒、WebSocket 对话、字幕/表情、回声消除、MCP、每日使用时长限制，可在线调参。
- **待机时钟 `xclock`**：800×480 息屏时钟，9 款风格，支持左边缘滑屏、语音“休眠”及无操作自动待机进入，低电量省电，时间与亮度设置。
- **设备控制台 `:8080`**：不依赖 HA，状态/电池详情、时钟设置、插件与表情包、助手设置、文件、日志、进程、系统服务。
- **待机时钟网页 `:8090`**：风格切换、时间/省电设置、亮度滑块、唤醒词设置。
- **本地微聊 `:8095`**：保留原版微聊界面，本地收发文字/AMR 语音，不依赖云端；支持局域网多台电脑/手机同时群聊，每台设备可设置昵称显示发送者和时间，长轮询实时同步；网页端仅可删除自己发送的消息，清空全部需管理员口令（默认 `1234`，可在 `/var/upgrade/wxbridge/admin_pass` 修改）。**多台智伴之间互发微聊**：在每台智伴 `:8095` 顶部「多智伴同步」填写小智控制台主机 `http://<HA主机IP>:8095` 和本机昵称并启用，由 HA 小智控制台（1.0.55+）作为局域网微聊中心同步文字/语音到各智伴原版微聊界面。
- **菜单入口插件**：微聊保留原样；推荐→时钟、AI课件→AI助手、售后→待机、收藏→风格。
- **插件仓库**：唤醒词设置、凯伦像素眼表情包（安装后在原厂动画/凯伦像素眼间切换）、电池守护、框架演示、文件管理、灯控管理、进程管理。
- **电池提醒**：低电量语音提醒充电、充满电语音提醒（可在电池插件卡片关闭满电提示音）。
- **HA 控制台**：安装「小智控制台」加载项后，可在 Home Assistant 侧边栏管理设备（概览/时钟/微聊/插件/助手/文件/日志/进程/系统）。

## 快速安装（推荐一键工具）

前置：Python 3.8+、USB 数据线（首次安装）或设备已联网并运行 `xwebd`。Windows 双击 `tool.bat` 会自动检测 Python 3.8+；**未安装时会从华为云国内镜像自动下载并静默安装（仅当前用户，无需手动配置）**，也可手动从国内镜像下载：<https://mirrors.huaweicloud.com/python/>。

推荐使用统一的一键工具，双击后按菜单序号选择操作：

```text
Windows：双击 tool.bat（自动检测/安装 Python），或 python tool.py
Linux/macOS：python3 tool.py
```

菜单包含：**安装**（首次安装/完整重装）、**更新**（无线热升级，无需重启）、**设备检查**（连接/版本/运行状态/空间）、**帮助**、**设置设备 IP**、**异常修复**（语音唤醒没反应 / 固件反复重启一键诊断修复）、**退出**。也支持命令行直达：`python tool.py update --host <设备IP>`、`python tool.py check --host <设备IP>`、`python tool.py repair --host <设备IP>`。

原有脚本仍可单独使用：

```text
Windows：双击 install.bat，或 python install.py
Linux/macOS：python3 install.py
无线安装：python install.py --host <设备IP>
```

常用参数：`--no-reboot`、`--no-menu`、`--no-open`、`--dry-run`、`--adb <路径>`。工具运行时工作目录放在系统 TEMP，不会锁住工具文件夹，安装/更新后可直接删除或重命名旧目录。

一键脚本会自动部署/备份 `xwebd`、`sair`、`xclock`、`wxbridge`、电池提醒文件及菜单插件，并补齐 `/var/upgrade/test.sh` 启动项；安装完成设备重启上线后会自动打开浏览器进入 Web 控制页面（`http://<设备IP>:8080/`，可用 `--no-open` 关闭）。首次使用菜单插件后，请重启并依次点击 **时钟、AI助手、待机、风格** 确认入口。

> 升级前建议备份 `/var/upgrade`。设备内存约 56MB、用户分区约 9.8MB，注意可用空间。

### 异常修复（语音唤醒 / 固件反复重启）

`tool.bat` 菜单选择 **6. 异常修复**，或双击 `repair.bat`，也可命令行执行：

```text
python tool.py repair --host <设备IP>                     # 交互选择修复类型
python tool.py repair --host <设备IP> --mode wake          # 语音唤醒异常
python tool.py repair --host <设备IP> --mode reboot        # 固件反复重启/开机循环
只诊断不修改：在以上命令后加 --dry-run
旧命令兼容：python tool.py fix-wake --host <设备IP>        # 等价于 --mode wake
```

1. **语音唤醒没反应**：日志出现 `asr_engine_init失败`、`decrypt device profile failed` 或 `deviceProfile or productKey is needed`。工具检查 `saveprofile.txt`、补丁版 `libsair_asr.so`、`/tmp/saveprofile.txt`、`test.sh` 开机复制行、设备端 `sair` 版本及最近日志；确认后自动上传离线授权文件、生成兼容补丁并补齐启动项，可选重启生效。
2. **固件反复重启 / 开机循环**：工具检查 `boot_watchdog` 恢复记录、短命启动计数、启动脚本和日志；确认后停用自定义 `sair` / `mqtt_handle`，把 `test.sh` 重置为最小安全启动（保留 xwebd/telnetd/USB ADB/memwatch），重启后先恢复稳定，再用一键工具「1. 安装」或「2. 更新」刷回最新版恢复完整功能。不会清空个人数据。考虑到重启循环时连接不稳定，修复模式会在断线后自动等待设备重新上线并重试（默认 `--wait 90` 秒，可调大），且直接通过 Telnet/USB ADB 发送 shell 指令、不依赖 xwebd HTTP 上传；优先使用 USB ADB 通常更容易在开机窗口内连上。

两种模式都支持 USB ADB（未设置 IP 时自动尝试）或无线连接；`--yes` 跳过确认，`--reboot` 修复后自动重启。

## 升级更新

详细步骤、接口命令、回滚与发布清单见 [`docs/UPGRADE.md`](docs/UPGRADE.md)。日常升级推荐一条命令完成（无需重启）：

```text
python upgrade.py --host <设备IP>
# 或双击 upgrade.bat；先检查差异可加 --dry-run
```

脚本会自动处理：退出休眠 → 等待 sair Idle → 按 MD5 只上传变更 → 重启 xclock → sair 热更新（PID 不变）→ 最后替换并重启 xwebd → 校验并清理备份 → 恢复休眠开关。首次安装或重装启动项/菜单插件仍使用 `install.py`。

其他速览：

- **HA 控制台**：加载项商店更新 → 重启加载项 → 浏览器强刷（Dockerfile 更新会自动重建）。
- **插件/表情包**：直接在控制台「插件」页从插件仓库安装/更新。
- 手动单组件升级命令见 `docs/UPGRADE.md`；休眠模式下 `sair` 被暂停，手动升级前请先点屏或按唤醒键退出休眠；上传前检查 `df -k /var/upgrade`，保留 `sair_backup` 直到验证成功。

## 访问地址

| 功能 | 地址 |
|---|---|
| 设备控制台 | `http://<设备IP>:8080/` |
| 待机时钟网页 | `http://<设备IP>:8090/` |
| 本地微聊 | `http://<设备IP>:8095/` |
| HA 控制台 | Home Assistant 侧边栏「小智控制台」 |

## 使用提示

- **唤醒词**：默认「智伴智伴」，另有「小智小智」「你好小智」；可在 `:8090` 唤醒词设置中修改，重启后生效。
- **时钟**：无操作自动进入时钟，屏幕左边缘右滑或对小智说“待机”进入时钟；说“休眠”直接息屏；息屏一段时间后可按需进入休眠省电（`SLEEP_MODE` 开关），仅手动点屏/唤醒键退出。
- **时钟设置**：launcher「时钟」进入；`HOME` 切换项，`+/-` 调整，`BACK` 保存返回。
- **电池详情**：在 `:8080`「状态」或 HA 控制台「概览」查看电压、电流、电量、估算容量与预计充/放电时间。

## 后续功能配置说明

### 1. 小智绑定（首次连接）

激活码、激活状态和官方会话服务统一显示在「助手」页，不在概览/状态页显示。

1. 打开设备控制台 `http://<设备IP>:8080/` → 「助手」（或 HA 控制台「助手」）。
2. 在「语音助手状态」卡片查看「激活码」；若显示未获取，点击「获取激活码」后点「刷新」。
3. 打开小智官方平台（`https://xiaozhi.me`）并登录，进入设备绑定/添加设备页面，输入助手页显示的激活码完成绑定。
4. 绑定成功后助手页显示「已激活」；状态未更新时点「刷新激活状态」或稍等再刷新。
5. 需要自建服务器时，在助手页「自定义 WS 地址」填写并保存；使用官方服务时保持留空。
6. 激活码属于设备凭证，仅在本地助手页查看/复制，不要发到公开群或提交到仓库。

### 2. 时钟与按键

- 在「时钟」页选择待机时钟风格、时间参数和亮度；待机时钟风格中心 `http://<设备IP>:8090/` 页面底部「时钟内核更新」可在线更新 xclock 内核、网页与预览图并自动重启时钟（不覆盖 `xclock.conf`），8080 时钟页不再重复放更新按钮。
- 在「系统」页使用「系统更新」：只显示 xwebd、sair、xclock 系统组件的当前/最新版本，只有一个「检查更新」和一个「更新全部」；同一排还有「自动检测并更新」总开关和紧凑的 GitHub 线路选择框（直连 / ghproxy.net / gh-proxy.com / ghfast.top）。总开关开启后，控制台页面打开时后台每 6 小时自动检测并更新。插件不在系统更新里显示；每个插件在「插件」页有独立「自动更新」开关，只有总开关和插件开关都开启才会自动更新，总开关关闭时全部不自动更新。更新 xwebd 会自动重启设备，sair 热更新不重启，xclock 只重启时钟进程。
- 手动进入方式：左边缘滑屏、语音“休眠”（按键触发进入时钟已移除）。

- 唤醒词可在「:8090 时钟风格中心」或控制台「助手」页修改。

### 3. 表情包与插件

- 在「插件」页「插件仓库」点击「安装到设备」安装表情包/插件。**GitHub 线路**统一在「系统 → 系统更新」同一排的紧凑下拉框选择（直连 / ghproxy.net / gh-proxy.com / ghfast.top），无法直连时切换后点「刷新插件源」即可。插件列表每次动态读取仓库 `plugins/index.json`，以后仓库新增插件只要更新 index 并推送，刷新插件源/重新打开插件页即可看到，不需要更新 xwebd。「插件仓库」标题行「刷新插件源」后面有 **「本地安装插件包」**：支持标准插件 `.zip`（包内含 `manifest.json` 与二进制/资源文件）或 `xwplug-xxx` 单文件二进制，离线也能安装并写入本地版本元数据。系统服务开关里重复的呼吸灯/按键背光已移除，灯光统一在灯控管理插件里设置；按键背光按硬件实际极性 0=亮 1=灭 修正。
- 在「插件」页「插件仓库」点击「安装到设备」安装凯伦像素眼表情包，只有一个入口。
- 安装后在「已安装插件」的像素眼卡片内切换「原厂动画 / 凯伦像素眼」，切换采用镜像内原子替换，不卸载挂载点。
- 「框架演示」卡片内嵌紧凑自检列表：插件进程、`ping`、`echo`、崩溃隔离；只有卡片底部一个「运行测试」按钮，一次执行全部四项；安全项每 10 秒静默刷新，不弹窗。
- 灯控、唤醒词、电池守护设置直接在各插件卡片内修改；电池守护可开关「满电提示音」。
- 低电量语音提醒与充满电语音提醒已内置，满电拔电或电量低于 99% 后会自动重置提醒状态。

### 4. 语音助手与 HA 控制台

- 助手页支持唤醒/中止对话、唤醒词、监听模式、AEC、音量、每日使用时长限制、自定义 WS 地址等设置。
- HA 控制台（`xiaozhi-console` 加载项）建议使用最新版本；更新后重启加载项并强刷浏览器。
- 设备端 `:8080` 为独立控制台，手机与设备同一局域网即可直接访问，不依赖 Home Assistant。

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
tool.py                 统一一键工具（安装/更新/设备检查/异常修复/帮助菜单）
tool.bat / tool.sh      Windows / Linux 一键工具入口（Windows 自动检测并按需安装 Python）
repair.py               异常修复工具（语音唤醒 DUI 授权 / 固件反复重启安全模式）
repair.bat              Windows 双击运行异常修复
fix_wake.py / fix_wake.bat  旧版语音唤醒修复入口（兼容保留，等价于 --mode wake）
tool_launcher.ps1       Windows 启动器：检测 Python，缺失时从国内镜像自动安装
install.py              首次安装/完整安装脚本
upgrade.py              日常无线一键热升级脚本（无需重启）
upgrade.bat             Windows 双击运行 upgrade.py
```

更多细节见各模块 README：`device/xclock/README.md`、`device/xwebd/`、`plugins/README.md`。
