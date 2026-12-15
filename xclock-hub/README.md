# xclock-hub — 待机时钟控制/监控中心

把 `xclock` 风格切换和状态监控放到 **飞牛 fnOS（Docker）** 或 **HAOS（Home Assistant）** 里，平时用手机 / 平板 / HA 面板即可控制，不需要开电脑。

> 其实设备本身已内置 Web 风格中心：手机连同一 WiFi 后直接打开 `http://<设备IP>:8090/` 就能切换风格和立即显示。`xclock-hub` 额外提供状态监控、NAS 常驻访问，以及 Home Assistant MQTT 自动发现。

## 功能

- 控制：9 款风格点击切换、立即显示时钟
- 监控（每 3 秒刷新）：设备在线状态、当前风格、电池电量/充电中、WiFi 连接、时钟是否显示中、待机/显示时长配置
- 可选 MQTT Discovery：接入 HAOS 后自动出现设备「智伴1X 待机时钟」及实体：
  - `select` 时钟风格
  - `button` 立即显示时钟
  - `sensor` 电量、当前风格、设备状态
  - `binary_sensor` 设备在线、充电中、WiFi 连接、时钟显示中

## 网络要求

- 运行 `xclock-hub` 的飞牛 NAS / Docker 主机需与设备在同一局域网，能访问 `http://<设备IP>:8090`
- 建议在路由器给设备固定 IP（设备当前 `192.168.1.143`，如变化请改 `XCLOCK_URL`）
- 如启用 HA MQTT：NAS 需能访问 HAOS 的 Mosquitto（默认 `1883` 端口）

## 直接用 HAOS（推荐，无需飞牛/电脑）

本仓库已做成 **Home Assistant Add-on 仓库**（根目录 `repository.yaml` + `xclock-hub/config.yaml`）：

1. 打开 HAOS → **设置 → 加载项 → 加载项商店**
2. 右上角 **⋮ → 仓库 → 添加**，填入：
   ```
   https://github.com/firkerword/xiaozhi-zhiban
   ```
3. 刷新加载项商店，找到 **「小智控制台（待机时钟 + Panel）」**（如果没看到可重启 Home Assistant 后再刷新）
4. 点击安装，**配置** 标签页里填写：
   - `xclock_url`: `http://192.168.1.143:8090`（初始参考地址；开启自动扫描时不通会自动发现新 IP）
   - `device_host`: `192.168.1.143`（Panel 通过设备 `:8080` xwebd 连接）
   - `xwebd_port`: `8080`
   - `auto_discover`: `true`（自动扫描设备）
   - `scan_subnet`: `192.168.1.0/24`（要扫描的局域网网段；Docker 容器内需要显式填设备所在网段）
   - `ha_weather_entity`: `weather.forecast_home`（HA 天气实体；留空/不存在时自动选第一个 `weather.*`）
   - `ha_sensors`: 最多 3 个 HA 传感器实体，逗号分隔，例如 `sensor.living_temp,sensor.living_humidity,sensor.living_pm25`；留空自动挑选温度/湿度/PM2.5/CO2 等
   - `mqtt_host`: `192.168.1.77`（你的 HAOS Mosquitto 地址）
   - `mqtt_port`: `1883`（不要勾 TLS）
   - `mqtt_user`: 你的 MQTT 账号（如 `firker`）
   - `mqtt_pass`: 你的 MQTT 密码（只保存在 HA 的加载项配置里，不会进仓库/压缩包）
5. 启动加载项后：
   - HA 左侧边栏只会出现一个 **「小智控制台」** 面板（内置 ingress，无需额外端口/iframe）
   - 页面顶部有两个标签：**「待机时钟」**（状态监控 + 风格切换）和 **「控制面板 Panel」**（完整 Panel，默认无线模式并已预填设备 IP，点击「连接」即可）
   - MQTT 集成会自动发现设备「智伴1X 待机时钟」，出现风格选择、立即显示、电量、充电、WiFi、在线状态等实体
6. 如果 HA 没自动发现，进入 **设置 → 设备与服务 → MQTT** 检查连接；加载项日志里应出现 `MQTT connected` 和 `MQTT discovery published`

> 之前如果已经装过单独的「待机时钟控制台」或「小智控制面板 Panel」加载项，请先卸载它们，再安装这一个二合一版本即可。Panel 的 USB ADB 有线模式（刷机/恢复出厂等）仍需电脑 USB 连接，无线模式功能全部在加载项里可用。

### 天气 / 智能家居表盘
- 新增 `dash`（天气家居）风格：日期 + 大号时间 + 底部 4 张卡片（天气图标/状况/温度 + 3 个 HA 传感器）
- 加载项已开启 `homeassistant_api: true`，自动用 Supervisor API 读取 HA 状态，每 20 秒推送给设备 `/api/dashboard`
- `ha_weather_entity` 指定天气实体，`ha_sensors` 指定最多 3 个传感器；不填会自动查找天气实体并挑选常见传感器
- 在「小智控制台」风格卡片里切到「天气家居」即可显示

### MCP 服务（增强小智语音）
- 加载项把容器 `8095` 端口映射到 HAOS 主机（`http://<HAOS_IP>:8095`），提供：
  - **Streamable HTTP MCP**：`http://<HAOS_IP>:8095/mcp`
  - **旧版 HTTP+SSE MCP**：`http://<HAOS_IP>:8095/sse`（消息 POST `/messages`）
  - 健康检查：`http://<HAOS_IP>:8095/health`
- 提供工具：`clock_status`、`clock_list_styles`、`clock_set_style`（支持中文名/ID）、`clock_show_now`、`ha_weather`、`ha_get_state`、`ha_list_entities`、`ha_call_service`（控制灯/开关/空调等，已屏蔽危险服务域）、`ha_dashboard_data`
- 在小智控制台/智能体的 MCP 设置里把 MCP 服务器地址填成上面的 `/mcp`（如果界面要求 SSE 就用 `/sse`），之后就能用语音查询天气、控制 HA 设备、切换时钟风格
- 需要设备能访问 HAOS 的 `8095` 端口；如果改端口在 `docker-compose.yml` 里改 `MCP_PORT` 和端口映射

### 自动扫描设备
- 加载项启动时会先检测当前配置的设备地址；如果不通，会自动并发扫描 `scan_subnet` 网段内开放 `:8090` 且 `/api/status` 符合 xclock 特征的设备，找到后自动更新 hub 和 Panel 的设备 IP
- 运行中设备离线时，每 30 秒自动重新扫描并切换；也可以点击控制台右上角 **「扫描设备」** 按钮手动扫描
- 扫描网段默认 `192.168.1.0/24`；如果设备换了网段，在加载项配置里改 `scan_subnet` 即可
- 建议在路由器给设备固定 IP，扫描作为 IP 变化时的兜底
> 也可以直接手机浏览器访问 `http://<HAOS_IP>:8123` 使用侧边栏面板，不需要开电脑或飞牛。

## 飞牛 fnOS 部署（可选）

1. 在飞牛文件管理里新建目录，例如 `/vol1/1000/docker/xclock-hub/`
2. 把本目录（`xclock-hub/`）下的文件全部复制进去：
   - `xclock_hub.py`
   - `static/index.html`
   - `Dockerfile`
   - `docker-compose.yml`
3. 用飞牛 Docker Compose 新建项目，选择该目录的 `docker-compose.yml`，按需修改环境变量：
   - `XCLOCK_URL`：设备地址（默认 `http://192.168.1.143:8090`）
   - `MQTT_HOST`：HAOS Mosquitto 的 IP（你的环境为 `192.168.1.77`）；不用 HA 就留空
   - `MQTT_PORT`：`1883`（不启用 TLS 时按图中填 1883，不要勾 TLS）
   - `MQTT_USER` / `MQTT_PASS`：MQTT 账号密码（在飞牛 Compose 的环境变量/`.env` 里填写，不要提交到仓库）
4. 启动后浏览器打开 `http://<飞牛NAS_IP>:8091/`

也可以把 `.env.example` 复制为 `.env`（同目录）再填写 `MQTT_HOST=192.168.1.77`、`MQTT_USER`、`MQTT_PASS`，Compose 会自动读取；`.env` 已加入 `.gitignore`，不会进 Git 或压缩包。

也可以 SSH 到飞牛执行：

```sh
cd /vol1/1000/docker/xclock-hub
docker compose up -d --build
```

## 接入 HAOS

### 方式 A：HA 侧边栏 / 网页卡片打开控制台（最简单）

1. HA 设置 → 仪表盘 → 添加仪表盘 → 网页：
   - 标题：`待机时钟`
   - URL：`http://<飞牛NAS_IP>:8091/`
2. 或在 `configuration.yaml` 里添加：

```yaml
panel_iframe:
  xclock:
    title: 待机时钟
    icon: mdi:clock-digital
    url: http://<飞牛NAS_IP>:8091/
    require_admin: false
```

> 如果 HA 是通过 HTTPS 访问，嵌入 HTTP 页面可能被浏览器拦截，可以改用 HTTP 访问 HA，或直接手机浏览器收藏 `http://<飞牛NAS_IP>:8091/`。

### 方式 B：MQTT 自动发现（HA 里直接有实体）

1. HAOS 安装并启动 **Mosquitto broker** 加载项（如还没有）
2. 在 `docker-compose.yml` 填好：
   ```yaml
   MQTT_HOST: "192.168.1.x"   # HAOS IP
   MQTT_PORT: "1883"
   MQTT_USER: "mqtt用户名"
   MQTT_PASS: "mqtt密码"
   ```
3. 重启容器：`docker compose up -d --force-recreate`
4. 打开 HA → 设置 → 设备与服务 → MQTT，会自动发现「智伴1X 待机时钟」，点击配置即可
5. 之后可在 HA 自动化/仪表盘里控制风格、显示时钟，并监控电量、WiFi、充电、设备在线等状态

如果 HA 里没看到自动发现，检查容器日志有没有 `MQTT discovery published`，以及 HA MQTT 集成是否已连接到同一个 broker。

## 环境变量

| 变量 | 默认值 | 说明 |
| --- | --- | --- |
| `XCLOCK_URL` | `http://192.168.1.143:8090` | 设备 xclock Web 服务地址 |
| `HUB_PORT` | `8091` | 控制台监听端口 |
| `POLL_SEC` | `3` | 状态轮询间隔（秒） |
| `AUTO_DISCOVER` | `true` | 设备地址不通时自动扫描局域网 |
| `SCAN_SUBNET` | 从 XCLOCK_URL 推导 / `192.168.1.0/24` | 扫描网段（如 `192.168.1.0/24`） |
| `MCP_PORT` | `8095` | MCP 服务端口（/mcp、/sse） |
| `HA_URL` / `HA_TOKEN` | 空 | 独立 Docker 部署时手动指定 HA 地址和长期访问令牌（HA 加载项用自动注入的 SUPERVISOR_TOKEN） |
| `HA_WEATHER_ENTITY` / `HA_SENSORS` | 空 | 天气实体 / 传感器列表（同加载项配置） |
| `MQTT_HOST` | 空 | MQTT broker 地址，留空则关闭 MQTT |
| `MQTT_PORT` | `1883` | MQTT 端口 |
| `MQTT_USER` / `MQTT_PASS` | 空 | MQTT 登录信息 |
| `MQTT_PREFIX` | `xclock` | MQTT 主题前缀 |
| `HA_DISCOVERY_PREFIX` | `homeassistant` | HA Discovery 前缀 |

## 接口（HTTP）

- `GET /` 控制台页面
- `GET /api/hub` 汇总状态（设备状态 + 风格列表 + MQTT 状态）
- `GET /api/scan` 扫描局域网 xclock 设备并自动切换
- `GET /api/status` 设备状态
- `GET /api/styles` 设备风格列表
- `POST /api/style` `{"style":"neon"}` 切换风格
- `POST /api/show` 立即显示时钟
- `GET /previews/<id>.png` 预览图代理
- `POST /api/refresh` 立即刷新设备状态
