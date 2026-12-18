# wxbridge — 原版微聊本地后端（mqtt_handle 替代）

原厂微聊的云端（MQTT/微信上传）已经失效，但 `/usr/lib/wechat.so` 界面本身完整可用：
它直接从 `/mnt/udisk/wechat/original/{text,voice,photo,video}` 读取消息，并通过本地
IPC 与 `mqtt_handle` 交互。本目录提供一个本地 `mqtt_handle` 替代程序，**不修改原版
`wechat.so` / launcher 菜单**，把微聊改造成局域网家庭微聊。

## 功能

- **局域网多机群聊**：同一局域网内多台电脑/手机同时打开 `http://<设备IP>:8095/` 或 HA 控制台微聊，共享同一聊天记录。
  - 每台设备首次打开网页可设置/修改昵称（浏览器本地保存），消息显示发送者昵称与时间。
  - 网页端使用长轮询 `/api/messages?wait=1&since=<version>` 实时同步（消息变化立即推送，最长 20 秒超时重连）；服务端为每连接独立线程，最多 6 个并发连接。
  - 权限控制：网页端只能删除自己昵称发送的消息；清空全部需要管理员口令（默认 `1234`，可写入 `/var/upgrade/wxbridge/admin_pass` 修改）。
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

## 多智伴同步（中心服务器 = 小智控制台 / HA 加载项）

多台智伴 1X 之间互发微聊，需要在同一局域网运行**小智控制台加载项**作为中心服务器（版本 1.0.55+，端口 `8095` 已映射到局域网）：

1. 每台智伴打开 `http://<智伴IP>:8095/`，在顶部「多智伴同步」填写：
   - 中心服务器：`http://<HA主机IP>:8095`
   - 本机昵称：例如 `客厅智伴` / `卧室智伴`
   - 勾选「启用」并保存
2. 每台智伴会自动生成设备 ID（`/var/upgrade/wxbridge/device_id`），配置保存在 `/var/upgrade/wxbridge/lanchat.conf`，同步游标与已同步文件记录保存在 `/var/upgrade/wxbridge/lanchat_state.conf`。
3. 同步行为：
   - 本机新录制/新发送的文字或 AMR 语音自动上报中心服务器（按 `(设备ID, 本地文件名)` 去重）。
   - 定时拉取中心服务器上其他智伴的新消息，写入本机原版微聊目录并调用 `media_navi_update()`，原版界面直接显示/播放；最长保留最近 2000 条，单次拉取 50 条。
   - 通过网页/HA 控制台发到某台智伴的消息也会同步到其他智伴，发送者显示为网页昵称。
   - 首次启用时会先记录本机已有消息为基线（不把历史消息批量上传）。
4. 中心服务器 API 位于小智控制台 `8095` 端口：`/api/lanchat/ping`、`POST /api/lanchat/send`、`GET /api/lanchat/pull`、`GET /api/lanchat/file/<id>`；数据保存在 `/data/lanchat/`。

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
| POST | `/api/send_text?account=<昵称>` | 请求体为 UTF-8 文本（1..1000 字节），默认 account=family |
| POST | `/api/send_voice?account=<昵称>` | 请求体为 AMR 文件字节（6B..512KB） |
| POST | `/api/delete?dir=<dir>&name=<name>&account=<昵称>` | 删除自己发送的消息（需 account 与文件发送者一致） |
| POST | `/api/clear?admin=<口令>` | 清空全部消息（管理员口令默认 1234） |
| GET | `/api/messages?wait=1&since=<ver>` | 长轮询：消息版本变化立即返回，返回 JSON 含 `version` 和 `items` |
| GET | `/files/<dir>/<name>` | 下载/播放消息文件（dir=text/voice/photo/video） |

说明：
- 文字文件必须是 UTF-8 编码（原版界面直接按 UTF-8 绘制中文）。
- 语音消息为 AMR-NB（`#!AMR\n` 头）；设备端录音与网页 `send_voice` 统一使用该格式。
- 网页 `audio` 标签能否直接播放 AMR 取决于浏览器；桌面/手机若不能播放，可下载后用支持
  AMR 的播放器打开，或在具备 ffmpeg 的宿主端转换。
- 设备端原厂旧的 `.amr_failed` 文件会继续显示为原版界面中的“未发送”语音，属正常兼容。
