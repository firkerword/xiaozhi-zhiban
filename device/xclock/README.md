# xclock — 智伴 1X (GS705B) 待机时钟

为智伴教育机器人 1X（内部型号 GS705B，800×480 横屏）实现的待机时钟守护进程，不改写原厂只读分区，可独立部署与回退。

## 功能

- 无操作 `IDLE_SEC` 秒（默认 30 秒）且小智助手处于 `Idle` 时，自动显示待机时钟
- 横屏 800×480：大号 `HH:MM`（24 小时制），其中 `neon` / `flip` 两款还会在右侧以小号字体显示秒（每秒刷新，不挤占主时间位置）；含日期/星期、WiFi 图标、电池图标与百分比（充电时显示闪电）
- **9 款主题风格（各自独立排版，不只是换色）**，可在内置 Web 风格中心或 Panel 面板中点击切换、实时生效：
  - `forest` 森系绿植（经典居中构图：时间居中、日期在下、状态图标右侧竖排）
  - `aurora` 极光幻境（居中宽阔构图：日期移到时间上方、WiFi/电池分居顶部两角、极光飘带 + 远山剪影）
  - `gradient` 渐变圆体（参考图 1：蓝紫柔光背景、居中大号圆体数字用绿→青垂直渐变 + 发光，日期 `YYYY-MM-DD 星期X`，WiFi 左上、电量+电池右上）
  - `neon` 霓虹渐变（渐变圆体的淡彩配色版：深紫黑底 + 洋红/青蓝霓虹光晕，数字偏白并带粉→紫→青淡彩垂直渐变 + 柔和光晕，右下角小号秒，日期 `YYYY-MM-DD 星期X`）
  - `pixel` 像素点阵（参考图 2：纯黑背景 + **仅时间使用上下双排 LED 点阵屏** `HH:MM`，上 3 行/下 4 行中间黑缝、未点亮灯珠呈暗格；下方日期为**单排小号像素** `YYYY-MM-DD` + 英文星期 `MON/TUE/...`；突出中间时间；WiFi 图标左上、百分比+电池图标右上）
  - `eink` 墨水屏（暖灰白纸纹背景 + 墨黑粗体数字，无发光无彩色；日期两侧配细墨线装饰，WiFi/电量/电池为墨黑图标，智能手表电子墨水表盘风格）
  - `flip` 翻页时钟（参考图：深蓝黑底板 + 4 张浅蓝翻页数字卡片，卡片中间带翻页中缝/铰链缺口与冒号圆点，右侧附一张小号秒卡片；底部一排彩色胶囊：年份蓝、月份橙、日期青、星期绿）
  - `smart` 渐变手表（参考图智能手表上款：深蓝黑科技网格底 + 青→蓝→紫水平渐变大字 + 双层蓝紫辉光；顶部一排描边胶囊：日期青、星期紫、电量百分比粉，WiFi 图标在左、电池图标在右）
  - `led` LED 表盘（参考图智能手表下款：纯黑底 + 大号双排 LED 点阵白色时间、冒号圆点；底部一排彩色描边胶囊：年份、月份、日期、星期、电量百分比；顶部两角 WiFi/电池图标）
- 时钟显示 `CLOCK_SEC` 秒（默认 30 秒，可配置上限 45 秒；进入前自动校验 launcher 看门狗余量）后自动熄灭背光
- 内置 Web 风格中心（设备 `:8090` 端口）：`http://<设备IP>:8090/`，支持风格预览图、点击切换、立即显示；配置修改后自动热重载（无需重启进程）
- **机器端设置界面**：时钟界面不再内置“设置”入口（避免与 HOME 键原功能冲突），改为通过 launcher 菜单插件调用 `POST /api/settings/open` 打开「时钟设置」界面：可调时钟风格、无操作进入时钟、时钟显示时长、语音结束回时钟、长按 HOME 唤出、待机时钟开关、低电量省电，支持「保存并返回 / 取消」；界面支持触摸点击，也支持按键操作（HOME 切换选中项、音量 +/- 调整、BACK 取消）；保存即时写入 `xclock.conf` 并重绘生效。界面文字用设备自带 `gb2312.ttf` + `stb_truetype.h` 缓存字形渲染；60 秒无操作或 launcher 看门狗余量不足自动保存返回时钟
- **留言显示接口**：`POST /api/message/open` 重新显示最近一条家庭留言（无留言时显示提示），供 launcher 菜单入口调用
- **设备端家庭聊天页（可选）**：`POST /api/chat/open` 打开家庭聊天页（原厂「微聊」入口已恢复，不再自动调用此页面），通过设备网页 `:8090`「时间设置」中的 `CHAT_URL`（如 `http://<HA地址>:8095`，保存到 `xclock.conf` 的 `CHAT_URL=`）访问小智控制台 `/api/chat/*`；每 3 秒自动刷新最近消息、消息气泡自动换行、支持「旧/新」翻页、5 个中文快捷回复（好的/收到/马上来/晚安/想你）、英文/数字/符号软键盘输入和发送；未配置地址时显示配置提示，配置为空时不影响原有家庭留言；另提供 `POST /api/chat/send`（JSON `{"text":"..."}`）供脚本/调试发送设备侧消息。
- **输入设备延迟打开重试**：开机早期 `/dev/input/event2` 节点可能尚未就绪，xclock 改为按设备分别打开并每 2 秒重试缺失节点，修复重启后触摸/HOME 键无法唤醒或无法进入时钟设置的问题
- **触摸点击可靠性**：兼容 goodix 抬起只上报 `ABS_MT_TRACKING_ID=-1` / `ABS_MT_TOUCH_MAJOR=0` 而不发 `BTN_TOUCH=0` 的情况；时钟界面底部“设置”点击区域扩大并兼容 X/Y 交换坐标，修复设置入口偶尔点不进去
- **设置页触摸与按键**：设置页触摸改为按下即触发（`SYN_REPORT` 时用当前 X/Y 坐标立即点按，不再等待 60ms 抬起），兼容 `ABS_MT_TRACKING_ID` / `BTN_TOUCH` / `ABS_MT_TOUCH_MAJOR` 抬起；整行均可点按：数值/风格行点左侧标签或数值、右侧 `+` 区域均向前调整，`-` 区域向后调整，开关行点整行即可切换，底部取消/保存区域扩大为整条底栏；按键操作：HOME 切换选中项（到“取消/保存并返回”再按 HOME 执行）、音量+/- 调整当前项、BACK(code=30) 直接保存并返回
- **息屏与功能键背光**：息屏时同步写 `/sys/class/input/input2/bl_onoff=0` 立即熄灭屏幕下方功能键背光，亮屏/唤醒/退出时写 1 恢复；息屏时触摸屏幕或按 HOME 先在隐藏页画好时钟再点亮背光并直接进入时钟（不再先进入暗屏桌面、不出现 1 秒黑屏，并忽略唤醒触摸残留事件避免刚进入就退出/等 30 秒）
- **时钟返回 launcher 菜单**：在时钟界面短按 HOME 或触摸退出时，xclock 保持 launcher 暂停并保持时钟画面，先通过 `/tmp/service/msg_server` 发送 `0x2c30`（退出系统屏保）并等待处理完成后发送 `0x2c2e`（重置屏保计时），再合成**单次** HOME 按键事件把退出待机眼睛动画的 `0x40` 消息排入队列，最后才恢复 launcher 执行（避免原厂待机眼睛动画闪现）；已取消两次 HOME 注入；launcher 重绘桌面菜单后自动结束，若未重绘则恢复备份画面
- **家庭留言（局域网 / HA 桥接）**：`POST /api/message`（JSON `{"text":"...","from":"..."}`）或设备 Web `:8090` / 小智控制台「家庭留言」提交文字，设备会暂停桌面全屏显示大字留言（自动换行、署名），任何触摸（含仅上报 EV_ABS 的物理触摸）/按键事件即关闭或 30 秒自动关闭并恢复原界面；launcher 看门狗余量不足时自动保护
- **菜单插件打开 API**：`GET/POST /api/settings/open` 打开时钟设置界面，`GET/POST /api/message/open` 重新显示最近一条家庭留言（无留言时显示提示），`GET/POST /api/chat/open` 打开设备端家庭聊天页，`GET/POST /api/show` 立即显示待机时钟，`GET/POST /api/style/next` 切换下一款时钟风格并显示，`GET/POST /api/sleep` 立即息屏（触摸/HOME 唤醒），供 launcher 独立插件入口调用；当前菜单入口：微聊保留原厂微聊应用与样式、推荐→时钟、AI课件→AI助手，以及 售后→待机（立即显示时钟）、收藏→风格（下一款风格）；原厂 launcher 的 12 个菜单卡片写死在 launcher.res 资源中，无法通过插件安全隐藏未改造入口
- **低电量省电（可手动设置）**：`POWER_SAVE`（开关）、`POWER_SAVE_PCT`（电量阈值 5-50%）、`POWER_SAVE_BRIGHT`（省电背光上限 50-400）、`POWER_SAVE_CLOCK_SEC`（省电时钟显示时长 2-45 秒）；未充电且电量 ≤ 阈值时自动降低时钟背光并缩短时钟显示/提前息屏，充电时不生效；设备设置页提供开关，设备 Web `:8090` 与 HA 控制台可调全部参数
- **长按 HOME 键**（默认 1.5 秒，`HOME_LONGPRESS_MS` 可调）**松手后**唤出时钟（息屏状态下按住松手同样有效；等待松手是为了让原厂进程收到完整按键事件，避免误触发原厂儿童锁循环播报）
- 触摸、按键退出时钟后恢复到 launcher 桌面菜单；语音唤醒后由 sair 接管进入对话界面
- 首次唤醒输入由时钟独占，不会误触底层界面
- 双缓冲帧缓冲：时钟渲染到隐藏页后原子切换 `fb0/pan` 显示（每秒更新秒数的 `neon`/`flip` 风格也不会闪烁/撕裂），退出/唤醒时恢复两页备份并切回 page0；sair 语音唤醒/播报时调用 `systime_exit_screensaver()` 退出原厂 launcher 屏保态，避免“背光亮但画面停在旧帧/无字幕”；背光被其它进程关闭时进入时钟也会接管点亮
- 时间按 `UTC_OFFSET` 偏移（默认 `0`，直接使用设备系统时间，与原厂状态栏一致；仅当设备系统时间为真 UTC 且需要北京时间时才设为 `8`）；设备无电池 RTC，开机需联网对时

## 目录结构

```text
device/xclock/
├── src/
│   ├── xclock.c            # 守护进程源码（时钟 + 机器端设置界面）
│   ├── stb_truetype.h      # 单头文件 TrueType 渲染（设置界面中文）
│   └── assets.S            # 嵌入只读素材的汇编桩 (.incbin)
├── assets/
│   ├── assets.h            # 生成的字形表/偏移量头文件（6 套字体）
│   ├── assets.bin          # 预旋转背景 + 字形蒙版 + WiFi/电池/闪电图标
│   ├── preview.png         # 森林风格旧预览图
│   └── previews/           # 9 款风格 800×480 实机预览图
├── web/
│   ├── index.html          # 内置 Web 风格中心页面（单文件，无外部依赖）
│   └── previews/           # 400×240 风格缩略图
├── tools/
│   └── gen_assets.cs       # C# / GDI+ 素材生成器
├── prebuilt/
│   └── xclock              # 已编译好的 ARM 静态可执行文件（约 1.2MB）
├── xclock.conf             # 默认配置
├── build.sh                # 使用 Zig 重新编译
└── README.md
```

## 设备端部署

| 路径 | 说明 |
|---|---|
| `/var/upgrade/clock/xclock` | 静态 ARM (musl) 可执行文件，约 1MB |
| `/var/upgrade/clock/xclock.conf` | 配置文件（含 `STYLE=`） |
| `/var/upgrade/clock/web/index.html` | 内置 Web 风格中心页面 |
| `/var/upgrade/clock/previews/*.png` | 9 款风格缩略图 |
| `/var/upgrade/clock/clock.log` | 运行日志（含崩溃信号与 supervisor 重启记录） |
| `/var/upgrade/clock/xclock_supervisor.sh` | 守护脚本：xclock 异常退出后 2 秒自动重启并记录退出码 |
| `/var/upgrade/clock/.xclock_stop` | 存在时 supervisor 不再重启（手动停用：`touch .xclock_stop; kill -TERM $(pidof xclock)`） |
| `/var/upgrade/clock/README.txt` | 设备端说明 |
| `/var/upgrade/test.sh` | 开机自启（优先启动 supervisor） |
| `/var/upgrade/test.sh.clock_backup` | 修改前的 `test.sh` 原始备份 |

部署步骤（ADB root）：

```sh
adb shell "mkdir -p /var/upgrade/clock"
adb push prebuilt/xclock /var/upgrade/clock/xclock
adb push xclock.conf /var/upgrade/clock/xclock.conf
adb shell "chmod 755 /var/upgrade/clock/xclock"
# Web 风格中心页面与预览图
adb shell "mkdir -p /var/upgrade/clock/web /var/upgrade/clock/previews"
adb push web/index.html /var/upgrade/clock/web/index.html
for s in forest aurora gradient neon pixel eink flip smart led; do
  adb push web/previews/$s.png /var/upgrade/clock/previews/$s.png
done

# 在 /var/upgrade/test.sh 末尾追加自启（先备份）
adb shell "cp -f /var/upgrade/test.sh /var/upgrade/test.sh.clock_backup"
adb shell "printf '\n# xclock standby clock\nif [ -x /var/upgrade/clock/xclock ]; then (cd /var/upgrade/clock && ./xclock -d </dev/null >> /var/upgrade/clock/clock.log 2>&1 &); fi\n' >> /var/upgrade/test.sh"
adb shell "sh -n /var/upgrade/test.sh"   # 语法检查

# 不重启立即启动
adb shell "(cd /var/upgrade/clock && ./xclock -d </dev/null >> clock.log 2>&1 &)"
```

配置文件 `xclock.conf`：

```ini
ENABLE=1
IDLE_SEC=30      # 无操作多少秒后进入时钟
CLOCK_SEC=30     # 时钟显示多少秒后息屏（上限 45）
VOICE_END_SEC=10 # 语音会话结束后多少秒自动回到时钟
UTC_OFFSET=0     # 设备系统时间已是本地时间填 0；系统时间为真 UTC 需北京时间填 8
HOME_LONGPRESS_MS=1500  # 长按 HOME 唤出时钟（300-5000ms）
STYLE=aurora     # 风格：forest / aurora / gradient / neon / pixel / eink / flip / smart / led
```

修改配置后会自动热重载（约 1 秒内检测文件变化），无需重启进程。

## Web 风格中心

`xclock` 内置一个轻量 HTTP 服务（TCP `8090`，局域网访问），启动后自动运行：

- 浏览器打开 `http://<设备IP>:8090/`（例如 `http://192.168.1.143:8090/`）
- 页面展示 9 款风格缩略图与当前配置，点击任意风格立即切换并刷新设备上的时钟画面
- 页面提供“时间设置”表单：无操作进入时钟秒数、时钟显示时长、语音结束回时钟秒数、长按 HOME 毫秒数和时钟开关，保存后写入 `xclock.conf` 即时生效
- “立即显示时钟”按钮会立刻唤出时钟（空闲状态；息屏时会先唤醒再进入）
- API：`GET /api/styles`、`GET /api/status`（当前风格/电量/WiFi/显示状态等）、`POST /api/style`（`{"style":"flip"}`）、`POST /api/config`（修改时间/开关配置）、`POST /api/show`，均带 CORS 头
- 需要长期控制/监控或接入 HAOS/飞牛 NAS 时，可部署 [`xclock-hub`](../../xclock-hub/README.md)

Panel / HA 加载项「待机时钟」页也已集成：通过后端代理访问设备 `:8090`，点击风格即可切换、可“立即显示时钟”，并可在“时间设置”中修改上述时间参数。

### 常用命令与回退

```sh
# 查看日志 / 状态
tail -20 /var/upgrade/clock/clock.log
cat /sys/class/backlight/owl_backlight/bl_power   # 0=亮 1=息屏

# 临时停用（保留文件）
kill $(pidof xclock)

# 彻底回退
kill $(pidof xclock)
cp /var/upgrade/test.sh.clock_backup /var/upgrade/test.sh
rm -rf /var/upgrade/clock
```

## 实现方式与安全设计

- 只写 `/sys/class/backlight/owl_backlight/{bl_power,brightness}` 和 `/dev/fb0`，不改任何只读系统分区或原厂库
- 进入时钟前保存完整的双缓冲帧缓冲（两页），时钟同时绘制到两页，退出或息屏前整体原样写回；退出/唤醒时显式把 `fb0/pan` 切回 page0；配合 sair 调用 `systime_exit_screensaver()` 退出原厂 launcher 屏保态，避免原厂屏保停在旧帧导致黑屏/画面卡住/无字幕
- 显示时钟/设置/留言期间暂停原厂 `launcher`（`SIGSTOP`），退出或息屏前立即 `SIGCONT` 恢复；暂停期间每 1 秒续期 `app_running_list` 中 launcher 的软件看门狗到期时间，并每 10 秒发送 `msg_server 0x2c2e` 重置系统屏保计时，避免用户停留在时钟设置页时被看门狗自动保存退出或系统屏保突然息屏；仍保留看门狗余量不足时的兜底提前退出逻辑
- 时钟/息屏期间用 `EVIOCGRAB` 独占触摸（goodix-ts）与电源键（atc260x_onoff），首次输入只用于退出
- 通过轮询 `/tmp/sair_status.json` 的 `state` 判断语音唤醒与会话状态；`Starting/Activating` 不算语音会话，避免热更新/重启误亮屏
- 语音会话结束（状态回到 `Idle`）后默认 10 秒自动回到时钟（`VOICE_END_SEC` 可调 1-120 秒），不再等满 `IDLE_SEC` 导致原厂 launcher 切黑页期间出现黑屏低亮空档
- 设备时间显示：默认直接使用系统时间（`UTC_OFFSET=0`），因为本设备 `date` 虽标 UTC 但实际保存的是本地墙钟，与原厂状态栏一致；如需按真 UTC 加偏移可通过 `UTC_OFFSET` 配置（没有修改系统时区）
- 进程启动后主动关闭从父进程继承的多余 fd，运行期只保留 stdin/stdout/stderr、锁文件、event0/event2、fb0、Web 监听 socket
- 主题背景由 C 代码程序化绘制（渐变/网格/极光/扫描线等），仅森林背景与字形/图标来自嵌入素材，避免多套背景占用闪存；渲染 page0 后整页复制到 page1
- Web 服务单线程在主循环 poll 中处理（无额外线程/堆分配），仅允许切换白名单风格和触发预览，不提供文件或系统控制能力

## 重新编译

环境：Zig 0.13+（`zig cc` 交叉编译，静态 musl，目标 Cortex-A5）；也可在 Linux/macOS 下执行：

```sh
cd device/xclock
ZIG=/path/to/zig ./build.sh
```

手动编译（必须从 `src/` 目录执行，以便 `.incbin` 找到 `../assets/assets.bin`）：

```sh
cd src
zig cc -target arm-linux-musleabihf -mcpu=cortex_a5 -std=gnu99 \
    -I../assets -static -Os -s -o ../prebuilt/xclock xclock.c assets.S
```

### 重新生成素材（可选）

`tools/gen_assets.cs` 使用 .NET Framework `csc.exe` + GDI+ 在 Windows 上生成背景、字形、图标与预览图：

```powershell
cd tools
& "C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe" /nologo /optimize+ /r:System.Drawing.dll /out:gen_assets.exe gen_assets.cs
.\gen_assets.exe ..\assets
```

> 字体素材说明：当前 `assets.bin` 中的字形蒙版由 Windows 自带字体（Segoe UI Bold/Light、Microsoft YaHei Bold/Light）渲染生成。若公开分发，建议按字体许可要求确认，或修改 `tools/gen_assets.cs` 中的字体名称为 OFL 字体（如 Noto Sans SC）后重新生成素材。
>
> 注意：Zig 对汇编 `.incbin` 的外部素材文件变化可能命中旧缓存；重新生成 `assets.bin` 后请修改 `src/assets.S` 注释（或清理 Zig 缓存）再重新编译。

## 实机测试记录

- `IDLE_SEC=4/CLOCK_SEC=8`：自动进入时钟、显示与 `preview.png` 一致、超时息屏、`SIGUSR1` 模拟唤醒、`SIGINT/SIGTERM` 清理、帧缓冲逐字节恢复均通过
- 修复日期行 `星期X` 的 UTF-8 取字问题后复测显示 `12月16日 星期三`
- 默认配置 `IDLE_SEC=30/CLOCK_SEC=20` 实机复测：30 秒进入时钟，20 秒后 `bl_power=1` 息屏，launcher 全程在息屏前恢复为运行态
- 通过 `adb push` 覆盖更新二进制并 `md5sum` 校验一致，重启守护进程后 fd 列表干净
- 修复“时钟不显示”：帧缓冲两页同时绘制（不再依赖 fb pan 判定），退出时两页整体恢复；即使背光被其它进程（如 sair 的会话息屏）关闭，空闲达到 `IDLE_SEC` 后也会接管点亮并进入时钟
- 修复“息屏语音唤醒有声音但屏幕黑/画面卡住”：唤醒时恢复背光并写 `fb0/pan=0,0`；sair 4.1.7 在语音唤醒/播报时调用 `systime_exit_screensaver()` 退出原厂 launcher 屏保，实测帧缓冲恢复实时刷新；会话结束默认 10 秒后自动进入时钟，消除等待 `IDLE_SEC` 期间的黑屏低亮空档
- 长按 HOME 键：注入 `KEY_HOME` 按住 2 秒验证通过，日志出现 `wake from SCREEN_OFF (input)` 后 `enter CLOCK (home-longpress)`；息屏和亮屏空闲状态下均生效
- 长按 HOME 触发改为“松手时进入时钟”：避免抓取输入时丢失 Key Up，导致原厂 msg_server 误以为 HOME 一直按住而每 5 秒循环触发儿童锁（`MSG_KEYLOCK/MSG_KEYUNLOCK`）
- 9 款风格（forest/aurora/gradient/neon/pixel/eink/flip/smart/led）各自独立排版，在实机逐一切换并抓取帧缓冲验证显示正常；`smart` 为顶部描边胶囊 + 青蓝紫水平渐变数字，`led` 为大号双排 LED 点阵 + 底部描边胶囊；Web `:8090` 风格中心与 Panel 代理接口测试通过（列表/切换/立即显示）；`gradient` 数字用逐像素绿→青渐变填充，`neon` 用粉→紫→青三段渐变 + 粉青辉光；`pixel` 仅时间用上下双排 5×7 点阵字模 + LED 灯珠绘制，日期为单排小号像素数字 + 英文星期；`eink` 为暖灰纸纹底 + 墨黑数字；`flip` 为翻页卡片 + 底部彩色日期胶囊
- 注意：触摸/按键唤醒退出使用信号模拟验证；长按 HOME 入口已通过输入注入验证，最终手感建议实机再确认
