# 智伴 1X 云端插件仓库

插件统一放在主仓库根目录 `plugins/` 下，设备端按需安装，不依赖 Home Assistant；HA 小智控制台只是可选缓存/配置界面。

## 目录结构

```text
plugins/
  index.json                 # 插件索引（控制面板/脚本读取）
  wakecfg/
    manifest.json
    xwplug-wakecfg           # ARM uClibc 插件二进制
  eyes-karen/
    manifest.json            # 风格清单（60 个 SWF 与 18 张 PNG 的大小/SHA256）
    xwplug-eyes              # 眼睛风格管理插件二进制
    files.list               # 风格文件相对路径列表
    files/                   # SWF 风格文件（含根目录触摸/头晕等别名）
    stickers/                # 18 张 256x256 PNG 表情
    tools/gen_karen.py       # SWF/PNG 生成器
```

后续插件：

- `eyes-pixel/`：像素眼 SWF 样式包
- `menu-pack/`：launcher 菜单入口插件合集
- `chat/`：家庭聊天设备端 UI / 桥接
- `eyes-neon/`、`eyes-neko/` 等眼睛风格

## 表情包

- 仓库只有一个入口 `eyes-karen/`：写入 `/var/upgrade/eyes/karen/` 的 60 个 SWF 风格文件，控制台在「原厂动画 / 凯伦像素眼」之间切换。
- `eyes-karen/stickers/` 提供 18 张 PNG 预览；`tools/gen_karen.py` 为风格生成脚本；经典 emo 风格包已删除。

## 内置插件（可重新安装）

以下内置插件已随插件仓库 `index.json` 发布，设备上被删除或卸载后可在控制台「插件」页或 `:8080` 插件仓库中一键装回：

- `builtin/xwplug-battery`：电池守护（电池采样记录、电压/电流估算、低电关机守护）
- `builtin/xwplug-demo`：框架演示（插件框架演示与崩溃隔离测试）
- `builtin/xwplug-files`：文件管理（设备文件浏览、下载、上传与清理）
- `builtin/xwplug-lights`：灯控管理（屏幕背光、呼吸头灯、按键背灯总开关各自独立控制；按键背灯总开关关闭后任何场景不点亮，开启后随息屏自动开关；亮度调整自动开启持久化）
- `builtin/xwplug-alarm`：闹钟提醒（闹钟 / 倒计时 / 定时提醒 / 日程提醒 / 节日提醒；支持语音 MCP 与网页新增/编辑/删除/启停；到点响铃并弹出提醒界面；menu_plugin 菜单入口改为「闹钟」）
- `builtin/xwplug-procs`：进程管理（进程清单查看与启停控制）
- `builtin/xwplug-brief`：今日播报（日期/星期/天气 + HA 控制台 TTS 语音播报；按需子进程执行；卸载后自定义桌面「今日播报」图标自动消失）
- `builtin/xwplug-wake_reply`：唤醒回复（选择人声回复或 5 种固定内置消息提示音，不随机；卸载插件后回退人声回复）

## 安装方式（无 HA 也可用）

### 方式一：设备端直接拉取（设备可访问 GitHub）

1. 从 `index.json` 找到插件 `file` 和 `sha256`
2. 下载插件文件到设备 `/var/upgrade/xwplug-<name>.tmp`
3. 调用 xwebd 安装接口：

```sh
curl -X POST http://<设备IP>:8080/api/plugins/install \
  -H 'Content-Type: application/json' \
  -d '{"name":"wakecfg","path":"/var/upgrade/xwplug-wakecfg.tmp"}'
```

也可以直接把文件上传到 `/var/upgrade/plugins/xwplug-<name>`，xwebd 网关会自动发现并启动。

### 方式二：电脑 Panel 下载后上传 / 设备网页本地安装

适合设备不能直接访问 GitHub 的环境：Panel 或手动下载插件文件，通过 ADB push 或 xwebd 上传到设备，再调用 `/api/plugins/install`。

设备控制台 `:8080`「插件」页右侧还提供 **「本地安装插件包」** 按钮，支持：

- 标准插件 `.zip` 包：包内包含 `manifest.json` 和对应二进制/资源文件（可直接把 `wakecfg/`、`eyes-karen/` 这类插件目录打包，或把 manifest 与文件放在 zip 根目录）
- `xwplug-<name>` 单文件插件二进制（无 manifest 时用于简单 xwplug 插件）

本地安装成功后会把 manifest 写入 `/var/upgrade/plugins/<id>.json`，后续仓库若有同名插件条目即可参与版本检测和自动更新。仓库以后新增插件只需更新 `plugins/index.json` 与文件，插件页刷新插件源后会自动加载。

安装后通过 xwebd 访问插件接口：

```text
GET  http://<设备IP>:8080/api/plugin/wakecfg/config
POST http://<设备IP>:8080/api/plugin/wakecfg/config
```

设备自带网页 `http://<设备IP>:8090/` 已内置「唤醒词设置」入口，手机在同一局域网可直接打开使用，不依赖 HA。

## 眼睛风格插件（eyes-karen 1.7.0，凯伦像素眼表情包）

- 管理插件：`xwplug-eyes`（源码 `device/xwebd/plugins/xwplug_eyes.c`），安装为 `/var/upgrade/plugins/xwplug-eyes`
- 风格目录：`/var/upgrade/eyes/karen/`，含 `files.list` 与 60 个 SWF 文件（根目录 / `cmd_emotion` / `sentiment` / `gsensor` / `idle` / 根目录触摸与头晕别名）；manifest `styles` 数组列出文件，安装器逐个上传。
- 安装步骤（无 HA）：

```sh
# 1. 按 manifest styles 上传文件到 /var/upgrade/eyes/karen/ 与 files.list
# 2. 上传插件二进制并安装
curl -X POST http://<设备IP>:8080/api/plugins/install \
  -H 'Content-Type: application/json' \
  -d '{"name":"eyes","path":"/var/upgrade/xwplug-eyes"}'
```

- 切换/恢复（原厂动画 / 凯伦像素眼）：

```sh
curl -X POST http://<设备IP>:8080/api/plugin/eyes/apply -H 'Content-Type: application/json' -d '{"style":"karen"}'
curl -X POST http://<设备IP>:8080/api/plugin/eyes/reset
curl http://<设备IP>:8080/api/plugin/eyes/status
```

- 覆盖方式：插件把原厂 `/usr/local/resource/swf/` bind mount 到 `/tmp/eyes_orig`，在 `/tmp/eyes_merged` 建立目录镜像（原文件用符号链接），首次挂载后保持覆盖挂载常驻；切换/恢复只在镜像目录内做原子替换（写入临时文件后 `rename`），绝不卸载或删除正在使用的挂载目录，避免 launcher/wiki 读到空目录导致唤醒无对话界面、暗屏、卡屏。不修改只读系统分区，支持补齐原厂根目录缺失的 `touch_face_cute.swf`、`touch_face_angery.swf`、`touch_forehead.swf`、`dizziness.swf`、`fear.swf`、`hit_mouth.swf`。
- 重启后 `xwplug-eyes` 会按 `/var/upgrade/xwplug_eyes.conf` 自动恢复，失败不影响原厂动画；`reset` 会把已覆盖文件恢复为原厂符号链接/移除补充文件。
- 对话表情：`sair` 4.2.8 将 LLM `emotion` 映射为中文 `sentiment` 通过 `0x23A` 广播，wiki 播放 `sentiment/*.swf`，因此对话中表情会随情绪变化。
- 凯伦像素眼：去掉所有嘴巴，仅保留 9x10 像素眼（PX=14，单眼 158×176，左右对称居中），18 种情绪参考 [esp32-sh1106-oled-emojis-web](https://github.com/lsa709680-source/esp32-sh1106-oled-emojis-web) 重绘。
- `plugins/eyes-karen/stickers/` 提供 18 张同名 PNG 预览。

## 编译 wakecfg 插件

源码在 `device/xwebd/plugins/xwplug_wakecfg.c`，会随 `device/xwebd/build_plugins.sh` 一起编译。编译产物复制到 `plugins/wakecfg/xwplug-wakecfg` 并更新 `index.json` 中的 `sha256` 即可。
