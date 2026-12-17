# wxbridge — 原版微聊本地后端（mqtt_handle 替代）

原厂微聊的云端（MQTT/微信上传）已经失效，但 `/usr/lib/wechat.so` 界面本身完整可用：
它直接从 `/mnt/udisk/wechat/original/{text,voice,photo,video}` 读取消息，并通过本地
IPC 与 `mqtt_handle` 交互。本目录提供一个本地 `mqtt_handle` 替代程序，**不修改原版
`wechat.so` / launcher 菜单**，把微聊改造成局域网家庭微聊。

## 功能

- 保留原版微聊界面与操作：
  - 设备按住麦克风说话 → 录 AMR 到 `/mnt/udisk/wechat/original/voice/<时间戳>.amr`，
    回复原版 0x26C 成功消息，界面显示右侧语音气泡（不再有红色感叹号）。
  - 网页/手机发来的文字（UTF-8）→ 写入
    `/mnt/udisk/wechat/original/text/<时间戳>_<账号>.txt_new`，并调用
    `media_navi_update()` 触发原版界面实时刷新（左侧气泡）。
  - 网页/手机发来的 AMR 语音 → 写入
    `/mnt/udisk/wechat/original/voice/<时间戳>_<账号>.amr_new`，原版界面实时显示并播放。
- 内置手机/电脑网页：`http://<设备IP>:8095/`（文字发送、AMR 语音上传、消息列表）。
- 兼容原 `smqtt_recorder_start/stop/cancel/voice_resend` 服务命令
  （0x283/0x284/0x295/0x285）以及其它应用发来的 smqtt 服务命令（默认返回成功）。

## 设备端文件

| 路径 | 说明 |
|---|---|
| `/var/upgrade/mqtt_handle` | 本地后端可执行文件（PATH 优先于 `/usr/bin/mqtt_handle`） |
| `/var/upgrade/wxbridge/index.html` | 网页端聊天页面 |
| `/var/upgrade/wxbridge.log` | 后端运行日志（>64KB 自动清空） |
| `/mnt/udisk/wechat/original/...` | 原版微聊消息文件目录（沿用原厂格式） |

不修改 `/usr/lib/wechat.so` 原文件。回滚：删除 `/var/upgrade/mqtt_handle` 后重启，
manager 会自动回退到原厂 `/usr/bin/mqtt_handle`。

## 构建

```sh
python build.py        # Windows + Zig/uClibc SDK 环境（参见 build.py 顶部路径）
# 产物: prebuilt/mqtt_handle
```

## 部署

```sh
# 上传 prebuilt/mqtt_handle -> /var/upgrade/mqtt_handle (755)
# 上传 index.html          -> /var/upgrade/wxbridge/index.html (644)
chmod 755 /var/upgrade/mqtt_handle
# 重启设备后 manager 会优先启动 /var/upgrade/mqtt_handle
```

## 网页 API（端口 8095）

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/` | 手机/电脑聊天页面 |
| GET | `/api/messages` | 返回消息列表 JSON（text/voice/photo/video） |
| GET | `/api/status` | 运行状态 |
| POST | `/api/send_text?account=family` | 请求体为 UTF-8 文本（1..1000 字节） |
| POST | `/api/send_voice?account=family` | 请求体为 AMR 文件字节（6B..512KB） |
| GET | `/files/<dir>/<name>` | 下载/播放消息文件（dir=text/voice/photo/video） |

说明：
- 文字文件必须是 UTF-8 编码（原版界面直接按 UTF-8 绘制中文）。
- 语音消息为 AMR-NB（`#!AMR\n` 头）；设备端录音与网页 `send_voice` 统一使用该格式。
- 网页 `audio` 标签能否直接播放 AMR 取决于浏览器；桌面/手机若不能播放，可下载后用支持
  AMR 的播放器打开，或在具备 ffmpeg 的宿主端转换。
- 设备端原厂旧的 `.amr_failed` 文件会继续显示为原版界面中的“未发送”语音，属正常兼容。
