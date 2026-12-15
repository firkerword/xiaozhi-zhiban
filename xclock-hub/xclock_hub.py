#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
xclock-hub — 智伴 1X 待机时钟 xclock 的轻量控制/监控中心

- 只依赖 Python 标准库（MQTT 桥接需要 paho-mqtt，可选）
- 代理设备 xclock 的 Web API（:8090），供手机/平板/HAOS iframe 使用
- 可选 MQTT Discovery：接入 Home Assistant OS，自动发现实体
"""
import concurrent.futures
import http.client
import ipaddress
import json
import os
import queue
import socket
import threading
import time
import urllib.error
import urllib.request
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs, quote

def _load_addon_options():
    """Home Assistant Supervisor 会把 add-on 配置写到 /data/options.json"""
    path = os.environ.get("XCLOCK_OPTIONS_PATH", "/data/options.json")
    try:
        if os.path.exists(path):
            with open(path, "r", encoding="utf-8") as f:
                data = json.load(f)
            if isinstance(data, dict):
                return data
    except Exception:
        pass
    return {}


OPTS = _load_addon_options()


def _truthy(v, default=True):
    if v is None:
        return default
    return str(v).strip().lower() not in ("0", "false", "no", "off", "")


XCLOCK_URL = str(OPTS.get("xclock_url") or os.environ.get("XCLOCK_URL") or "http://192.168.1.143:8090").rstrip("/")
_XCLOCK_DEVICE_HOST = os.environ.get("XCLOCK_DEVICE_HOST", "").strip()
if _XCLOCK_DEVICE_HOST:
    XCLOCK_URL = "http://%s:8090" % _XCLOCK_DEVICE_HOST
AUTO_DISCOVER = _truthy(os.environ.get("AUTO_DISCOVER") if "AUTO_DISCOVER" in os.environ else OPTS.get("auto_discover"), True)
SCAN_SUBNET = str(OPTS.get("scan_subnet") or os.environ.get("SCAN_SUBNET", "")).strip()
HUB_PORT = int(os.environ.get("HUB_PORT", "8091"))
MCP_PORT = int(os.environ.get("MCP_PORT", "8095"))
POLL_SEC = float(OPTS.get("poll_sec") or os.environ.get("POLL_SEC", "3"))
STATIC_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "static")

MQTT_HOST = str(OPTS.get("mqtt_host") or os.environ.get("MQTT_HOST", "")).strip()
MQTT_PORT = int(OPTS.get("mqtt_port") or os.environ.get("MQTT_PORT", "1883"))
MQTT_USER = str(OPTS.get("mqtt_user") or os.environ.get("MQTT_USER", "")).strip()
MQTT_PASS = str(OPTS.get("mqtt_pass") or os.environ.get("MQTT_PASS", "")).strip()

# HA Supervisor API（加载项内）或手工 ha_url + ha_token（独立 Docker）
SUPERVISOR_TOKEN = os.environ.get("SUPERVISOR_TOKEN", "").strip()
HA_URL = str(OPTS.get("ha_url") or os.environ.get("HA_URL", "")).strip().rstrip("/")
HA_TOKEN = str(OPTS.get("ha_token") or os.environ.get("HA_TOKEN", "")).strip()
HA_API_BASE = ""
HA_AUTH = ""
if SUPERVISOR_TOKEN:
    HA_API_BASE = "http://supervisor/core/api"
    HA_AUTH = SUPERVISOR_TOKEN
elif HA_URL and HA_TOKEN:
    HA_API_BASE = HA_URL + "/api"
    HA_AUTH = HA_TOKEN
HA_WEATHER_ENTITY = str(OPTS.get("ha_weather_entity") or os.environ.get("HA_WEATHER_ENTITY", "")).strip()
HA_SENSORS = [x.strip() for x in str(OPTS.get("ha_sensors") or os.environ.get("HA_SENSORS", "")).split(",") if x.strip()]
MQTT_PREFIX = os.environ.get("MQTT_PREFIX", "xclock").strip("/") or "xclock"
HA_DISCOVERY_PREFIX = os.environ.get("HA_DISCOVERY_PREFIX", "homeassistant").strip("/") or "homeassistant"

TOPIC_HUB = MQTT_PREFIX + "/state/hub"
TOPIC_CMD_STYLE = MQTT_PREFIX + "/cmd/style"
TOPIC_CMD_SHOW = MQTT_PREFIX + "/cmd/show"
TOPIC_ST_ONLINE = MQTT_PREFIX + "/state/online"
TOPIC_ST_STYLE = MQTT_PREFIX + "/state/style"
TOPIC_ST_STYLE_NAME = MQTT_PREFIX + "/state/style_name"
TOPIC_ST_PCT = MQTT_PREFIX + "/state/pct"
TOPIC_ST_CHARGING = MQTT_PREFIX + "/state/charging"
TOPIC_ST_WIFI = MQTT_PREFIX + "/state/wifi"
TOPIC_ST_CLOCK_ACTIVE = MQTT_PREFIX + "/state/clock_active"
TOPIC_ST_STATE = MQTT_PREFIX + "/state/state"
TOPIC_ST_ENABLED = MQTT_PREFIX + "/state/enabled"

STATE_LOCK = threading.Lock()
STATE = {
    "online": False,
    "device": {},
    "styles": {},
    "last_update": 0,
    "error": None,
}
MQTT_STATUS = {"enabled": False, "connected": False, "error": None}
MQTT_CLIENT = None
MQTT_DISCOVERY_SENT_FOR = ""


def log(msg):
    print(time.strftime("[%Y-%m-%d %H:%M:%S]"), msg, flush=True)


def device_call(method, path, payload=None, timeout=4.0, raw=False):
    data = None
    headers = {}
    if payload is not None:
        data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(XCLOCK_URL + path, data=data, method=method, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            body = resp.read()
            ctype = resp.headers.get("Content-Type", "application/octet-stream")
            if raw:
                return resp.status, ctype, body
            return json.loads(body.decode("utf-8"))
    except urllib.error.HTTPError as e:
        detail = ""
        try:
            detail = e.read().decode("utf-8", "replace")[:200]
        except Exception:
            pass
        raise RuntimeError("HTTP %s %s %s" % (e.code, path, detail))
    except Exception as e:
        raise RuntimeError(str(e))


def ha_api_get(path, timeout=5.0):
    if not HA_API_BASE or not HA_AUTH:
        return None
    try:
        req = urllib.request.Request(HA_API_BASE + path,
                                     headers={"Authorization": "Bearer " + HA_AUTH,
                                              "Content-Type": "application/json"})
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return json.loads(resp.read().decode("utf-8"))
    except Exception:
        return None


def ha_api_post(path, payload, timeout=5.0):
    if not HA_API_BASE or not HA_AUTH:
        return None, "HA API not configured"
    try:
        data = json.dumps(payload).encode("utf-8")
        req = urllib.request.Request(HA_API_BASE + path, data=data, method="POST",
                                     headers={"Authorization": "Bearer " + HA_AUTH,
                                              "Content-Type": "application/json"})
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            body = resp.read().decode("utf-8", "replace")
            return (json.loads(body) if body.strip() else {}), None
    except urllib.error.HTTPError as e:
        detail = ""
        try:
            detail = e.read().decode("utf-8", "replace")[:200]
        except Exception:
            pass
        return None, "HTTP %s %s" % (e.code, detail)
    except Exception as e:
        return None, str(e)


WEATHER_MAP = {
    "sunny": ("sun", "晴"),
    "clear-night": ("moon", "晴"),
    "partlycloudy": ("partly", "多云"),
    "cloudy": ("cloud", "阴"),
    "rainy": ("rain", "小雨"),
    "pouring": ("rain", "大雨"),
    "lightning": ("storm", "雷雨"),
    "lightning-rainy": ("storm", "雷雨"),
    "snowy": ("snow", "雪"),
    "snowy-rainy": ("snow", "雨雪"),
    "fog": ("fog", "雾"),
    "windy": ("wind", "大风"),
    "windy-variant": ("wind", "大风"),
    "hail": ("storm", "暴雨"),
    "exceptional": ("cloud", "特殊"),
}


def _is_number(v):
    try:
        float(str(v))
        return True
    except Exception:
        return False


def _fmt_num(v):
    try:
        f = float(v)
    except Exception:
        return None
    if abs(f - round(f)) < 0.05:
        return str(int(round(f)))
    return ("%.1f" % f).rstrip("0").rstrip(".")


def _sensor_label(entity_id, attrs):
    text = (str(attrs.get("friendly_name", "")) + " " + entity_id).lower()
    if "pm2.5" in text or "pm25" in text or "pm_2_5" in text:
        return "PM2.5"
    if "co2" in text or "二氧化碳" in text:
        return "CO2"
    if "温度" in text or "temp" in text:
        return "温度"
    if "湿度" in text or "humid" in text:
        return "湿度"
    if "空气" in text or "aqi" in text:
        return "空气"
    if "光照" in text or "illumin" in text or "lux" in text:
        return "光照"
    if "噪声" in text or "noise" in text:
        return "噪声"
    return "数据"


def _sensor_value(state_obj):
    state = str(state_obj.get("state", "")).strip()
    attrs = state_obj.get("attributes", {}) or {}
    if state in ("", "unknown", "unavailable"):
        return "--"
    if state in ("on", "off"):
        return "开" if state == "on" else "关"
    if _is_number(state):
        unit = str(attrs.get("unit_of_measurement", "")).strip()
        f = float(state)
        if unit in ("°C", "C"):
            unit = "℃"
        elif unit in ("°F", "F"):
            f = (f - 32.0) * 5.0 / 9.0
            unit = "℃"
        elif unit == "%":
            unit = "%"
        else:
            unit = ""
        s = _fmt_num(f)
        return (s + unit) if s is not None else "--"
    return state[:6]


def build_dashboard_payload():
    if not HA_API_BASE or not HA_AUTH:
        return None
    states = ha_api_get("/states", timeout=6.0)
    if not isinstance(states, list):
        return None
    by_id = {}
    for s in states:
        if isinstance(s, dict) and s.get("entity_id"):
            by_id[str(s.get("entity_id"))] = s

    payload = {"w_icon": "cloud", "w_cond": "", "w_temp": "", "w_hum": ""}
    w = None
    if HA_WEATHER_ENTITY:
        w = by_id.get(HA_WEATHER_ENTITY)
    if not w:
        for s in states:
            if isinstance(s, dict) and str(s.get("entity_id", "")).startswith("weather."):
                w = s
                break
    if w:
        st = str(w.get("state", "")).lower()
        attrs = w.get("attributes", {}) or {}
        icon, cond = WEATHER_MAP.get(st, ("cloud", "特殊"))
        payload["w_icon"] = icon
        payload["w_cond"] = cond
        try:
            t = float(attrs.get("temperature"))
            tu = str(attrs.get("temperature_unit", "°C"))
            if tu in ("°F", "F"):
                t = (t - 32.0) * 5.0 / 9.0
            payload["w_temp"] = "%d℃" % int(round(t))
        except Exception:
            payload["w_temp"] = "--"
        try:
            payload["w_hum"] = "%d%%" % int(round(float(attrs.get("humidity"))))
        except Exception:
            pass

    sensor_ids = list(HA_SENSORS[:3])
    if not sensor_ids:
        chosen = []
        seen = set()
        for priority in ("温度", "湿度", "PM2.5", "CO2", "空气", "光照", "噪声"):
            for s in states:
                if not isinstance(s, dict):
                    continue
                eid = str(s.get("entity_id", ""))
                if not eid.startswith("sensor.") or eid in chosen:
                    continue
                state = str(s.get("state", "")).strip()
                attrs = s.get("attributes", {}) or {}
                unit = str(attrs.get("unit_of_measurement", ""))
                if not _is_number(state) or unit not in ("°C", "°F", "%", "ppm", "μg/m³", "lx", "Lux"):
                    continue
                if _sensor_label(eid, attrs) == priority:
                    chosen.append(eid)
                    break
            if len(chosen) >= 3:
                break
        sensor_ids = chosen

    for idx, sid in enumerate(sensor_ids[:3]):
        s = by_id.get(sid)
        if not s:
            continue
        attrs = s.get("attributes", {}) or {}
        payload["i%d_label" % (idx + 1)] = _sensor_label(sid, attrs)
        payload["i%d_value" % (idx + 1)] = _sensor_value(s)

    STATE["dashboard"] = payload
    return payload


def refresh_dashboard(force=False):
    if not HA_API_BASE or not HA_AUTH:
        return False
    payload = build_dashboard_payload()
    if not payload:
        return False
    try:
        device_call("POST", "/api/dashboard", payload, timeout=4.0)
        return True
    except Exception:
        return False


def probe_xclock(ip, port=8090, timeout=1.5):
    """检查指定 IP 是否为 xclock 设备（/api/status 特征）"""
    if not ip:
        return None
    try:
        url = "http://%s:%d/api/status" % (ip, port)
        with urllib.request.urlopen(url, timeout=timeout) as resp:
            data = json.loads(resp.read().decode("utf-8"))
        if isinstance(data, dict) and data.get("ok") and "style" in data and "clock_sec" in data:
            return data
    except Exception:
        return None
    return None


def resolve_scan_subnet(subnet=None):
    s = str(subnet or SCAN_SUBNET or "").strip()
    if not s:
        try:
            host = urlparse(XCLOCK_URL).hostname or ""
            parts = host.split(".")
            if len(parts) == 4 and all(p.isdigit() for p in parts):
                s = ".".join(parts[:3]) + ".0/24"
        except Exception:
            pass
    if not s:
        s = "192.168.1.0/24"
    if "/" not in s:
        s += "/24"
    return s


def scan_xclock_subnet(subnet=None, port=8090, timeout=0.35, workers=64):
    """并发扫描局域网 /24 网段内开放的 xclock 设备"""
    net_str = resolve_scan_subnet(subnet)
    try:
        net = ipaddress.ip_network(net_str, strict=False)
    except Exception:
        net = ipaddress.ip_network("192.168.1.0/24")
    hosts = [str(ip) for ip in net.hosts()]
    if len(hosts) > 1024:
        hosts = hosts[:1024]

    def check(ip):
        try:
            with socket.create_connection((ip, port), timeout=timeout):
                pass
        except Exception:
            return None
        info = probe_xclock(ip, port, timeout=1.5)
        if not info:
            return None
        return {
            "ip": ip,
            "style": info.get("style"),
            "style_name": info.get("style_name"),
            "pct": info.get("pct"),
            "state": info.get("state"),
        }

    found = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
        for r in ex.map(check, hosts):
            if r:
                found.append(r)
    found.sort(key=lambda x: tuple(int(p) for p in x["ip"].split(".")) if all(p.isdigit() for p in x["ip"].split(".")) else (0,))
    return found


def apply_device_host(host):
    """切换设备 IP，并通知同容器内的 Panel 后端重连"""
    global XCLOCK_URL
    new_url = "http://%s:8090" % host
    old = XCLOCK_URL
    XCLOCK_URL = new_url
    if old != new_url:
        log("device host -> %s" % host)
    try:
        body = json.dumps({"host": host}).encode("utf-8")
        conn = http.client.HTTPConnection("127.0.0.1", 3000, timeout=5)
        conn.request("POST", "/api/connect", body=body,
                     headers={"Content-Type": "application/json", "Content-Length": str(len(body))})
        resp = conn.getresponse()
        resp.read()
        conn.close()
    except Exception:
        pass


def auto_discover_if_needed(force=False):
    """启动/离线自动发现：先试当前地址，不通再扫描网段"""
    if not AUTO_DISCOVER and not force:
        return []
    u = urlparse(XCLOCK_URL)
    host = u.hostname
    port = u.port or 8090
    if host and not force and probe_xclock(host, port, timeout=1.5):
        return []
    log("scanning LAN for xclock device (%s)..." % resolve_scan_subnet())
    found = scan_xclock_subnet()
    if found:
        apply_device_host(found[0]["ip"])
        log("discovered xclock device: %s" % ", ".join(x["ip"] for x in found))
    else:
        log("no xclock device found in %s" % resolve_scan_subnet())
    return found


def poll_once(fetch_styles=True):
    global MQTT_DISCOVERY_SENT_FOR
    try:
        status = device_call("GET", "/api/status", timeout=3.0)
        styles = device_call("GET", "/api/styles", timeout=3.0) if fetch_styles else None
        with STATE_LOCK:
            STATE["online"] = True
            STATE["device"] = status
            if styles:
                STATE["styles"] = styles
            STATE["last_update"] = time.time()
            STATE["error"] = None
        if styles and MQTT_STATUS.get("connected"):
            ids = ",".join([s.get("id", "") for s in styles.get("styles", [])])
            if ids != MQTT_DISCOVERY_SENT_FOR:
                publish_mqtt_discovery()
    except Exception as e:
        with STATE_LOCK:
            STATE["online"] = False
            STATE["error"] = str(e)
            STATE["last_update"] = time.time()


def snapshot():
    with STATE_LOCK:
        data = {
            "ok": True,
            "online": STATE["online"],
            "device": dict(STATE["device"]),
            "styles": dict(STATE["styles"]),
            "last_update": STATE["last_update"],
            "error": STATE["error"],
        }
    data["mqtt"] = dict(MQTT_STATUS)
    data["xclock_url"] = XCLOCK_URL
    data["device_host"] = urlparse(XCLOCK_URL).hostname or ""
    data["auto_discover"] = AUTO_DISCOVER
    data["scan_subnet"] = resolve_scan_subnet()
    data["ha_bridge"] = bool(HA_API_BASE and HA_AUTH)
    data["dashboard"] = dict(STATE.get("dashboard", {}))
    return data


# ---------------- MQTT / Home Assistant Discovery ----------------
DEVICE_INFO = {
    "identifiers": ["xclock_gs705b"],
    "name": "智伴1X 待机时钟",
    "manufacturer": "xclock",
    "model": "GS705B 待机时钟屏保",
    "sw_version": "xclock-hub",
}


def ha_entity_common():
    return {
        "availability_topic": TOPIC_ST_ONLINE,
        "payload_available": "ON",
        "payload_not_available": "OFF",
        "device": DEVICE_INFO,
    }


def publish_mqtt_discovery():
    global MQTT_DISCOVERY_SENT_FOR
    client = MQTT_CLIENT
    if not client or not MQTT_STATUS.get("connected"):
        return
    with STATE_LOCK:
        styles = dict(STATE["styles"])
    style_ids = [s.get("id") for s in styles.get("styles", []) if s.get("id")]
    if not style_ids:
        style_ids = ["forest", "aurora", "gradient", "neon", "pixel", "eink", "flip", "smart", "led"]
    MQTT_DISCOVERY_SENT_FOR = ",".join(style_ids)

    def pub(topic, obj):
        client.publish(topic, json.dumps(obj, ensure_ascii=False), retain=True)

    d = HA_DISCOVERY_PREFIX
    c = ha_entity_common()

    select_style = dict(c)
    select_style.update({
        "name": "时钟风格",
        "unique_id": "xclock_style",
        "command_topic": TOPIC_CMD_STYLE,
        "state_topic": TOPIC_ST_STYLE,
        "options": style_ids,
        "icon": "mdi:palette",
    })
    pub(d + "/select/xclock_style/config", select_style)

    button_show = dict(c)
    button_show.update({
        "name": "立即显示时钟",
        "unique_id": "xclock_show_now",
        "command_topic": TOPIC_CMD_SHOW,
        "payload_press": "PRESS",
        "icon": "mdi:clock-play",
    })
    pub(d + "/button/xclock_show_now/config", button_show)

    sensor_pct = dict(c)
    sensor_pct.update({
        "name": "电量",
        "unique_id": "xclock_battery_pct",
        "state_topic": TOPIC_ST_PCT,
        "unit_of_measurement": "%",
        "device_class": "battery",
        "state_class": "measurement",
    })
    pub(d + "/sensor/xclock_battery_pct/config", sensor_pct)

    sensor_name = dict(c)
    sensor_name.update({
        "name": "当前风格",
        "unique_id": "xclock_style_name",
        "state_topic": TOPIC_ST_STYLE_NAME,
        "icon": "mdi:image-frame",
    })
    pub(d + "/sensor/xclock_style_name/config", sensor_name)

    sensor_state = dict(c)
    sensor_state.update({
        "name": "设备状态",
        "unique_id": "xclock_device_state",
        "state_topic": TOPIC_ST_STATE,
        "icon": "mdi:information-outline",
    })
    pub(d + "/sensor/xclock_device_state/config", sensor_state)

    for eid, name, topic, dclass, icon in [
        ("xclock_online", "设备在线", TOPIC_ST_ONLINE, "connectivity", "mdi:lan-connect"),
        ("xclock_charging", "充电中", TOPIC_ST_CHARGING, "battery_charging", "mdi:battery-charging"),
        ("xclock_wifi", "WiFi 连接", TOPIC_ST_WIFI, "connectivity", "mdi:wifi"),
        ("xclock_clock_active", "时钟显示中", TOPIC_ST_CLOCK_ACTIVE, None, "mdi:clock-digital"),
    ]:
        cfg = dict(c)
        cfg.update({
            "name": name,
            "unique_id": eid,
            "state_topic": topic,
            "payload_on": "ON",
            "payload_off": "OFF",
            "icon": icon,
        })
        if dclass:
            cfg["device_class"] = dclass
        pub(d + "/binary_sensor/%s/config" % eid, cfg)

    log("MQTT discovery published (%d styles)" % len(style_ids))


def on_mqtt_connect(client, userdata, flags, rc, properties=None):
    code = getattr(rc, "value", rc)
    failed = bool(getattr(rc, "is_failure", False))
    if not failed and isinstance(code, int) and code != 0:
        failed = True
    if failed:
        MQTT_STATUS["connected"] = False
        label = str(rc) if rc is not None else str(code)
        if label in ("", "0") and isinstance(code, int):
            label = str(code)
        auth_failed = ("not authorized" in label.lower()) or ("bad user" in label.lower()) or (code in (4, 5, 134, 135))
        if auth_failed:
            msg = "MQTT 账号或密码错误（%s）" % label
            if not MQTT_USER or not MQTT_PASS:
                msg = "未填写 MQTT 账号/密码，请在加载项配置中填写 mqtt_user 和 mqtt_pass"
        else:
            msg = "MQTT 连接被拒绝：%s" % label
        MQTT_STATUS["error"] = msg
        log("MQTT connect failed: %s (user_set=%s pass_set=%s)" %
            (label, bool(MQTT_USER), bool(MQTT_PASS)))
        return
    MQTT_STATUS["connected"] = True
    MQTT_STATUS["error"] = None
    log("MQTT connected")
    client.publish(TOPIC_HUB, "online", retain=True)
    client.subscribe(TOPIC_CMD_STYLE)
    client.subscribe(TOPIC_CMD_SHOW)
    publish_mqtt_discovery()
    publish_mqtt_state()


def on_mqtt_disconnect(client, userdata, *args):
    MQTT_STATUS["connected"] = False
    reason = args[1] if len(args) >= 2 else (args[0] if args else None)
    code = getattr(reason, "value", reason)
    if isinstance(code, int) and code != 0:
        if not MQTT_STATUS.get("error"):
            MQTT_STATUS["error"] = "MQTT disconnected: %s" % (str(reason) if reason is not None else code)
    log("MQTT disconnected: %s" % (str(reason) if reason is not None else "unknown"))


def on_mqtt_message(client, userdata, msg):
    topic = msg.topic
    payload = msg.payload.decode("utf-8", "replace").strip()
    if topic == TOPIC_CMD_STYLE and payload:
        threading.Thread(target=mqtt_handle_style, args=(payload,), daemon=True).start()
    elif topic == TOPIC_CMD_SHOW:
        threading.Thread(target=mqtt_handle_show, daemon=True).start()


def mqtt_handle_style(style_id):
    try:
        device_call("POST", "/api/style", {"style": style_id}, timeout=5.0)
        log("MQTT style -> %s" % style_id)
        poll_once(fetch_styles=True)
        publish_mqtt_state()
    except Exception as e:
        log("MQTT style failed: %s" % e)
        MQTT_STATUS["error"] = str(e)


def mqtt_handle_show():
    try:
        device_call("POST", "/api/show", {}, timeout=5.0)
        log("MQTT show request")
        poll_once(fetch_styles=False)
        publish_mqtt_state()
    except Exception as e:
        log("MQTT show failed: %s" % e)
        MQTT_STATUS["error"] = str(e)


def publish_mqtt_state():
    client = MQTT_CLIENT
    if not client or not MQTT_STATUS.get("connected"):
        return
    with STATE_LOCK:
        online = STATE["online"]
        dev = dict(STATE["device"])
    on_off = lambda v: "ON" if v else "OFF"
    try:
        client.publish(TOPIC_ST_ONLINE, on_off(online), retain=True)
        client.publish(TOPIC_ST_STYLE, str(dev.get("style", "")), retain=True)
        client.publish(TOPIC_ST_STYLE_NAME, str(dev.get("style_name", "")), retain=True)
        client.publish(TOPIC_ST_PCT, str(dev.get("pct", 0) if online else 0), retain=True)
        client.publish(TOPIC_ST_CHARGING, on_off(dev.get("charging", 0)), retain=True)
        client.publish(TOPIC_ST_WIFI, on_off(dev.get("wifi", 0)), retain=True)
        client.publish(TOPIC_ST_CLOCK_ACTIVE, on_off(dev.get("clock_active", 0)), retain=True)
        client.publish(TOPIC_ST_STATE, str(dev.get("state", "offline")) if online else "offline", retain=True)
        client.publish(TOPIC_ST_ENABLED, on_off(dev.get("enabled", 0)), retain=True)
    except Exception as e:
        MQTT_STATUS["error"] = str(e)


def start_mqtt():
    global MQTT_CLIENT
    if not MQTT_HOST:
        return
    try:
        import paho.mqtt.client as mqtt
    except Exception as e:
        MQTT_STATUS["enabled"] = True
        MQTT_STATUS["error"] = "paho-mqtt not installed: %s" % e
        log(MQTT_STATUS["error"])
        return
    MQTT_STATUS["enabled"] = True
    try:
        MQTT_CLIENT = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="xclock-hub-%d" % int(time.time()))
    except Exception:
        MQTT_CLIENT = mqtt.Client(client_id="xclock-hub-%d" % int(time.time()))
    if MQTT_USER:
        MQTT_CLIENT.username_pw_set(MQTT_USER, MQTT_PASS)
    MQTT_CLIENT.will_set(TOPIC_HUB, "offline", retain=True)
    MQTT_CLIENT.on_connect = on_mqtt_connect
    MQTT_CLIENT.on_disconnect = on_mqtt_disconnect
    MQTT_CLIENT.on_message = on_mqtt_message
    try:
        MQTT_CLIENT.connect_async(MQTT_HOST, MQTT_PORT, 30)
        MQTT_CLIENT.loop_start()
        log("MQTT bridge starting -> %s:%s (user_set=%s pass_set=%s)" %
            (MQTT_HOST, MQTT_PORT, bool(MQTT_USER), bool(MQTT_PASS)))
        if not MQTT_USER or not MQTT_PASS:
            log("MQTT warning: mqtt_user / mqtt_pass 未填写，请在加载项配置页填写后重启")
    except Exception as e:
        MQTT_STATUS["error"] = str(e)
        log("MQTT init failed: %s" % e)


def poll_loop():
    last_scan = time.time()
    last_dash = 0.0
    while True:
        poll_once(fetch_styles=True)
        publish_mqtt_state()
        if HA_API_BASE and HA_AUTH and time.time() - last_dash >= 20:
            last_dash = time.time()
            refresh_dashboard()
        if AUTO_DISCOVER and not STATE.get("online") and time.time() - last_scan >= 30:
            last_scan = time.time()
            if auto_discover_if_needed(force=False):
                poll_once(fetch_styles=True)
                publish_mqtt_state()
                refresh_dashboard()
        time.sleep(POLL_SEC)


# ---------------- HTTP server ----------------
PANEL_BACKEND = os.environ.get("PANEL_BACKEND", "127.0.0.1:3000")


class HubHandler(BaseHTTPRequestHandler):
    server_version = "xclock-hub/1.0"
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def _proxy_panel(self, method):
        parsed = urlparse(self.path)
        if not parsed.path.startswith("/panel/"):
            self._json(404, {"ok": False, "error": "not found"})
            return
        target = parsed.path[len("/panel"):]
        if parsed.query:
            target += "?" + parsed.query
        length = 0
        try:
            length = int(self.headers.get("Content-Length", "0") or "0")
        except Exception:
            length = 0
        body = self.rfile.read(length) if length > 0 else None
        headers = {}
        for h in ("Content-Type", "Accept"):
            v = self.headers.get(h)
            if v:
                headers[h] = v
        if body is not None:
            headers["Content-Length"] = str(len(body))
        host, _, port = PANEL_BACKEND.partition(":")
        conn = http.client.HTTPConnection(host or "127.0.0.1", int(port or 3000), timeout=300)
        try:
            conn.request(method, target, body=body, headers=headers)
            resp = conn.getresponse()
            self.send_response(resp.status)
            ctype = resp.getheader("Content-Type")
            if ctype:
                self.send_header("Content-Type", ctype)
            cc = resp.getheader("Cache-Control")
            if cc:
                self.send_header("Cache-Control", cc)
            clen = resp.getheader("Content-Length")
            if clen is not None:
                self.send_header("Content-Length", clen)
                self.end_headers()
                while True:
                    chunk = resp.read(8192)
                    if not chunk:
                        break
                    self.wfile.write(chunk)
                self.wfile.flush()
            else:
                self.send_header("Transfer-Encoding", "chunked")
                self.end_headers()
                try:
                    while True:
                        chunk = resp.read1(4096) if hasattr(resp, "read1") else resp.read(1)
                        if not chunk:
                            break
                        self.wfile.write(("%x\r\n" % len(chunk)).encode("ascii") + chunk + b"\r\n")
                        self.wfile.flush()
                except Exception:
                    pass
                try:
                    self.wfile.write(b"0\r\n\r\n")
                    self.wfile.flush()
                except Exception:
                    pass
        except (BrokenPipeError, ConnectionAbortedError, ConnectionResetError, OSError):
            pass
        finally:
            try:
                conn.close()
            except Exception:
                pass

    def _send(self, code, ctype, body, extra_headers=None):
        if isinstance(body, str):
            body = body.encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type")
        if extra_headers:
            for k, v in extra_headers.items():
                self.send_header(k, v)
        self.end_headers()
        try:
            self.wfile.write(body)
        except Exception:
            pass

    def _json(self, code, obj):
        self._send(code, "application/json; charset=utf-8", json.dumps(obj, ensure_ascii=False))

    def do_OPTIONS(self):
        self._send(204, "text/plain", b"")

    def do_GET(self):
        parsed = urlparse(self.path)
        path = parsed.path
        if path == "/panel":
            self.send_response(302)
            self.send_header("Location", "panel/")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if path.startswith("/panel/"):
            self._proxy_panel("GET")
            return
        if path in ("/", "/index.html"):
            try:
                with open(os.path.join(STATIC_DIR, "index.html"), "rb") as f:
                    body = f.read()
                self._send(200, "text/html; charset=utf-8", body)
            except Exception as e:
                self._send(500, "text/plain; charset=utf-8", "dashboard missing: %s" % e)
            return
        if path == "/api/hub":
            self._json(200, snapshot())
            return
        if path == "/api/scan":
            found = scan_xclock_subnet()
            if found:
                apply_device_host(found[0]["ip"])
                poll_once(fetch_styles=True)
                publish_mqtt_state()
            self._json(200, {"ok": True, "devices": found, "xclock_url": XCLOCK_URL,
                             "device_host": urlparse(XCLOCK_URL).hostname or ""})
            return
        if path == "/api/status":
            try:
                data = device_call("GET", "/api/status", timeout=3.0)
                self._json(200, data)
            except Exception as e:
                self._json(502, {"ok": False, "online": False, "error": str(e)})
            return
        if path == "/api/styles":
            try:
                data = device_call("GET", "/api/styles", timeout=3.0)
                self._json(200, data)
            except Exception as e:
                with STATE_LOCK:
                    cached = dict(STATE["styles"])
                if cached:
                    self._json(200, cached)
                else:
                    self._json(502, {"ok": False, "error": str(e)})
            return
        if path.startswith("/previews/"):
            name = path[len("/previews/"):]
            if not name or "/" in name or "\\" in name or ".." in name:
                self._json(400, {"ok": False, "error": "bad name"})
                return
            try:
                _, ctype, body = device_call("GET", "/previews/" + name, timeout=4.0, raw=True)
                self._send(200, ctype, body)
            except Exception as e:
                self._json(502, {"ok": False, "error": str(e)})
            return
        if path == "/favicon.ico":
            self._send(204, "image/x-icon", b"")
            return
        self._json(404, {"ok": False, "error": "not found"})

    def do_PUT(self):
        if urlparse(self.path).path.startswith("/panel/"):
            self._proxy_panel("PUT")
            return
        self._json(404, {"ok": False, "error": "not found"})

    def do_DELETE(self):
        if urlparse(self.path).path.startswith("/panel/"):
            self._proxy_panel("DELETE")
            return
        self._json(404, {"ok": False, "error": "not found"})

    def do_PATCH(self):
        if urlparse(self.path).path.startswith("/panel/"):
            self._proxy_panel("PATCH")
            return
        self._json(404, {"ok": False, "error": "not found"})

    def do_POST(self):
        parsed = urlparse(self.path)
        path = parsed.path
        if path.startswith("/panel/"):
            self._proxy_panel("POST")
            return
        length = 0
        try:
            length = int(self.headers.get("Content-Length", "0") or "0")
        except Exception:
            length = 0
        raw = self.rfile.read(length) if length > 0 else b""
        body = {}
        if raw:
            try:
                body = json.loads(raw.decode("utf-8"))
            except Exception:
                body = {}
        if path == "/api/style":
            style = (body.get("style") or "").strip()
            if not style:
                self._json(400, {"ok": False, "error": "style required"})
                return
            try:
                r = device_call("POST", "/api/style", {"style": style}, timeout=6.0)
                poll_once(fetch_styles=True)
                publish_mqtt_state()
                self._json(200, r)
            except Exception as e:
                self._json(502, {"ok": False, "error": str(e)})
            return
        if path == "/api/show":
            try:
                r = device_call("POST", "/api/show", {}, timeout=6.0)
                poll_once(fetch_styles=False)
                publish_mqtt_state()
                self._json(200, r)
            except Exception as e:
                self._json(502, {"ok": False, "error": str(e)})
            return
        if path == "/api/config":
            try:
                r = device_call("POST", "/api/config", body, timeout=6.0)
                poll_once(fetch_styles=True)
                publish_mqtt_state()
                self._json(200, r)
            except Exception as e:
                self._json(502, {"ok": False, "error": str(e)})
            return
        if path == "/api/refresh":
            poll_once(fetch_styles=True)
            self._json(200, snapshot())
            return
        self._json(404, {"ok": False, "error": "not found"})


# ---------------- MCP Server (Streamable HTTP + legacy SSE) ----------------
MCP_TOOLS = [
    {
        "name": "clock_status",
        "description": "查询待机时钟设备状态：当前风格、电量、是否充电、WiFi、时钟是否显示中。Get xclock device status.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "clock_list_styles",
        "description": "列出待机时钟支持的风格和当前正在使用的风格。List available clock styles.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "clock_set_style",
        "description": "切换待机时钟显示风格。style 可以是英文ID(forest/aurora/gradient/neon/pixel/eink/flip/smart/led)或中文名称(如 极光幻境/霓虹渐变/翻页时钟)。Set clock watch face style.",
        "inputSchema": {
            "type": "object",
            "properties": {"style": {"type": "string", "description": "风格ID或中文名"}},
            "required": ["style"],
        },
    },
    {
        "name": "clock_show_now",
        "description": "立即在设备上显示待机时钟。Show the standby clock on device now.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "ha_weather",
        "description": "查询 Home Assistant 天气实体当前天气、温度、湿度。Get weather from Home Assistant.",
        "inputSchema": {
            "type": "object",
            "properties": {"entity_id": {"type": "string", "description": "可选天气实体ID"}},
        },
    },
    {
        "name": "ha_get_state",
        "description": "查询 Home Assistant 指定实体的状态和属性，例如 sensor.indoor_temperature、light.living_room。Get HA entity state.",
        "inputSchema": {
            "type": "object",
            "properties": {"entity_id": {"type": "string", "description": "HA 实体 ID"}},
            "required": ["entity_id"],
        },
    },
    {
        "name": "ha_list_entities",
        "description": "列出 Home Assistant 实体（可按 domain 过滤，如 light/switch/sensor/climate）。List HA entities.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "domain": {"type": "string", "description": "可选域名，如 light、switch、sensor"},
                "limit": {"type": "integer", "description": "最多返回数量，默认 40"},
            },
        },
    },
    {
        "name": "ha_call_service",
        "description": "调用 Home Assistant 服务控制设备，例如开灯/关灯/调空调/开关插座。Call HA service, e.g. domain=light service=turn_on entity_id=light.xxx.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "domain": {"type": "string", "description": "服务域，如 light/switch/climate/cover/media_player"},
                "service": {"type": "string", "description": "服务名，如 turn_on/turn_off/toggle/set_temperature"},
                "entity_id": {"type": "string", "description": "目标实体ID，可选"},
                "data": {"type": "object", "description": "附加服务参数，可选"},
            },
            "required": ["domain", "service"],
        },
    },
    {
        "name": "ha_dashboard_data",
        "description": "获取待机时钟仪表盘当前使用的天气和传感器数据。Get dashboard weather/sensor data.",
        "inputSchema": {"type": "object", "properties": {}},
    },
]

MCP_SAFE_DOMAINS = {
    "light", "switch", "climate", "media_player", "cover", "fan", "lock", "vacuum",
    "scene", "script", "automation", "input_boolean", "input_select", "input_number",
    "input_text", "input_button", "button", "number", "select", "humidifier",
    "water_heater", "notify", "siren", "valve", "lawn_mower", "camera",
}

STYLE_CN_ALIAS = {
    "森系绿植": "forest", "极光幻境": "aurora", "渐变圆体": "gradient",
    "霓虹渐变": "neon", "像素点阵": "pixel", "墨水屏": "eink",
    "翻页时钟": "flip", "渐变手表": "smart", "LED 表盘": "led",
    "LED表盘": "led",
}


def _mcp_find_style(query):
    q = str(query or "").strip()
    if not q:
        return None, None
    low = q.lower()
    if low in STYLE_CN_ALIAS:
        low = STYLE_CN_ALIAS[low]
    data = device_call("GET", "/api/styles", timeout=4.0)
    for s in data.get("styles", []):
        if low == str(s.get("id", "")).lower() or q == s.get("name"):
            return s.get("id"), s.get("name")
    for s in data.get("styles", []):
        if low in str(s.get("id", "")).lower() or q in str(s.get("name", "")):
            return s.get("id"), s.get("name")
    return None, None


def _mcp_call_tool(name, args):
    args = args or {}
    try:
        if name == "clock_status":
            st = device_call("GET", "/api/status", timeout=4.0)
            state_cn = {"normal": "待机", "clock": "时钟显示中", "screen_off": "息屏"}.get(st.get("state"), st.get("state"))
            txt = "当前风格：%s（%s）；设备状态：%s；电量：%s%%；充电：%s；WiFi：%s；待机进入时钟：%s秒；显示时长：%s秒" % (
                st.get("style_name", st.get("style")), st.get("style"), state_cn,
                st.get("pct"), "是" if st.get("charging") else "否",
                "已连接" if st.get("wifi") else "未连接",
                st.get("idle_sec"), st.get("clock_sec"))
            return txt, False
        if name == "clock_list_styles":
            d = device_call("GET", "/api/styles", timeout=4.0)
            lines = ["当前风格：%s（%s）" % (d.get("current"), next((s.get("name") for s in d.get("styles", []) if s.get("id") == d.get("current")), ""))]
            for s in d.get("styles", []):
                lines.append("- %s：%s（%s）" % (s.get("id"), s.get("name"), s.get("desc", "")))
            return "\n".join(lines), False
        if name == "clock_set_style":
            sid, sname = _mcp_find_style(args.get("style"))
            if not sid:
                return "未找到风格：%s" % args.get("style"), True
            device_call("POST", "/api/style", {"style": sid}, timeout=6.0)
            poll_once(fetch_styles=True)
            publish_mqtt_state()
            return "已切换待机时钟风格为：%s（%s）" % (sname or sid, sid), False
        if name == "clock_show_now":
            device_call("POST", "/api/show", {}, timeout=6.0)
            poll_once(fetch_styles=False)
            publish_mqtt_state()
            return "已发送立即显示待机时钟指令", False
        if name == "ha_weather":
            if not HA_API_BASE or not HA_AUTH:
                return "HA API 未配置", True
            states = ha_api_get("/states", timeout=6.0)
            if not isinstance(states, list):
                return "读取 HA 状态失败", True
            eid = str(args.get("entity_id") or HA_WEATHER_ENTITY or "").strip()
            w = None
            for s in states:
                if not isinstance(s, dict):
                    continue
                if eid and s.get("entity_id") == eid:
                    w = s
                    break
                if not eid and str(s.get("entity_id", "")).startswith("weather."):
                    w = s
                    break
            if not w:
                return "未找到天气实体", True
            state = str(w.get("state", ""))
            cond = WEATHER_MAP.get(state.lower(), ("cloud", state))[1]
            attrs = w.get("attributes", {}) or {}
            parts = ["天气：%s（%s）" % (attrs.get("friendly_name") or w.get("entity_id"), cond)]
            if attrs.get("temperature") is not None:
                parts.append("温度：%s%s" % (attrs.get("temperature"), attrs.get("temperature_unit", "")))
            if attrs.get("humidity") is not None:
                parts.append("湿度：%s%%" % attrs.get("humidity"))
            if attrs.get("wind_speed") is not None:
                parts.append("风速：%s%s" % (attrs.get("wind_speed"), attrs.get("wind_speed_unit", "")))
            return "，".join(parts), False
        if name == "ha_get_state":
            eid = str(args.get("entity_id") or "").strip()
            if not eid:
                return "缺少 entity_id", True
            st = ha_api_get("/states/" + quote(eid, safe=""), timeout=5.0)
            if not isinstance(st, dict):
                return "未找到实体：%s" % eid, True
            attrs = st.get("attributes", {}) or {}
            keep = {}
            for k in ("friendly_name", "unit_of_measurement", "device_class", "temperature",
                      "humidity", "current_position", "brightness"):
                if k in attrs:
                    keep[k] = attrs[k]
            if len(json.dumps(attrs, ensure_ascii=False)) < 600:
                keep = attrs
            txt = "%s（%s）状态=%s%s" % (
                st.get("entity_id"), attrs.get("friendly_name", ""), st.get("state"),
                "" if not attrs.get("unit_of_measurement") else " " + str(attrs.get("unit_of_measurement")))
            if keep:
                txt += "；属性=" + json.dumps(keep, ensure_ascii=False)
            return txt, False
        if name == "ha_list_entities":
            domain = str(args.get("domain") or "").strip().lower()
            try:
                limit = int(args.get("limit") or 40)
            except Exception:
                limit = 40
            limit = max(1, min(limit, 200))
            states = ha_api_get("/states", timeout=6.0)
            if not isinstance(states, list):
                return "读取 HA 状态失败", True
            lines = []
            for s in states:
                if not isinstance(s, dict):
                    continue
                eid = str(s.get("entity_id", ""))
                if domain and not eid.startswith(domain + "."):
                    continue
                attrs = s.get("attributes", {}) or {}
                lines.append("%s | %s | %s %s" % (eid, attrs.get("friendly_name", ""),
                                                  s.get("state", ""), attrs.get("unit_of_measurement", "")))
                if len(lines) >= limit:
                    break
            return ("共列出 %d 个实体：\n" % len(lines) + "\n".join(lines)) if lines else "没有匹配的实体", False
        if name == "ha_call_service":
            if not HA_API_BASE or not HA_AUTH:
                return "HA API 未配置", True
            domain = str(args.get("domain") or "").strip().lower()
            service = str(args.get("service") or "").strip().lower()
            if domain not in MCP_SAFE_DOMAINS:
                return "不允许调用该服务域：%s" % domain, True
            if not service:
                return "缺少 service 参数", True
            payload = args.get("data") if isinstance(args.get("data"), dict) else {}
            payload = dict(payload)
            eid = args.get("entity_id")
            if eid and "entity_id" not in payload:
                payload["entity_id"] = eid
            result, err = ha_api_post("/services/%s/%s" % (domain, service), payload, timeout=6.0)
            if err:
                return "调用失败：%s" % err, True
            return "已调用 %s.%s%s" % (domain, service, "" if not eid else "（%s）" % eid), False
        if name == "ha_dashboard_data":
            d = refresh_dashboard(force=True)
            with STATE_LOCK:
                payload = dict(STATE.get("dashboard", {}))
            if not payload:
                return "暂无仪表盘数据（HA API 未配置或读取失败）", True
            return json.dumps(payload, ensure_ascii=False), False
        return "未知工具：%s" % name, True
    except Exception as e:
        return "执行失败：%s" % e, True


def _mcp_process_message(msg):
    if not isinstance(msg, dict):
        return {"jsonrpc": "2.0", "id": None, "error": {"code": -32600, "message": "Invalid Request"}}
    mid = msg.get("id")
    method = str(msg.get("method") or "")
    params = msg.get("params") if isinstance(msg.get("params"), dict) else {}
    if method.startswith("notifications/"):
        return None
    result = None
    error = None
    if method == "initialize":
        proto = str(params.get("protocolVersion") or "2024-11-05")
        result = {
            "protocolVersion": proto,
            "capabilities": {"tools": {"listChanged": False}},
            "serverInfo": {"name": "xclock-ha-mcp", "version": "1.0.0"},
        }
    elif method == "ping":
        result = {}
    elif method == "tools/list":
        result = {"tools": MCP_TOOLS}
    elif method == "tools/call":
        tname = str(params.get("name") or "")
        text, is_err = _mcp_call_tool(tname, params.get("arguments") or {})
        result = {"content": [{"type": "text", "text": text}], "isError": bool(is_err)}
    elif method in ("resources/list",):
        result = {"resources": []}
    elif method in ("prompts/list",):
        result = {"prompts": []}
    else:
        error = {"code": -32601, "message": "Method not found: %s" % method}
    if mid is None and method.startswith("notifications/"):
        return None
    resp = {"jsonrpc": "2.0", "id": mid}
    if error is not None:
        resp["error"] = error
    else:
        resp["result"] = result
    return resp


MCP_SSE_SESSIONS = {}


class MCPHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "xclock-mcp/1.0"

    def log_message(self, fmt, *args):
        pass

    def _json(self, code, obj):
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type, Accept, Mcp-Session-Id")
        self.end_headers()
        try:
            self.wfile.write(body)
        except Exception:
            pass

    def do_OPTIONS(self):
        self.send_response(204)
        self.send_header("Content-Length", "0")
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type, Accept, Mcp-Session-Id")
        self.end_headers()

    def do_POST(self):
        parsed = urlparse(self.path)
        path = parsed.path
        try:
            length = int(self.headers.get("Content-Length", "0") or "0")
        except Exception:
            length = 0
        raw = self.rfile.read(length) if length > 0 else b""
        try:
            msg = json.loads(raw.decode("utf-8")) if raw else {}
        except Exception:
            self._json(400, {"jsonrpc": "2.0", "id": None, "error": {"code": -32700, "message": "Parse error"}})
            return
        if isinstance(msg, list):
            responses = []
            for m in msg:
                r = _mcp_process_message(m)
                if r is not None:
                    responses.append(r)
            resp = responses
        else:
            resp = _mcp_process_message(msg)
        if path == "/messages":
            qs = parse_qs(parsed.query)
            sid = (qs.get("session_id") or [None])[0]
            with MCP_SSE_LOCK:
                q = MCP_SSE_SESSIONS.get(sid)
            if q is not None and resp is not None:
                q.put(resp)
            self.send_response(202)
            self.send_header("Content-Length", "0")
            self.send_header("Access-Control-Allow-Origin", "*")
            self.end_headers()
            return
        if path not in ("/mcp", "/"):
            self._json(404, {"error": "not found"})
            return
        if resp is None:
            self.send_response(202)
            self.send_header("Content-Length", "0")
            self.send_header("Access-Control-Allow-Origin", "*")
            self.end_headers()
            return
        self._json(200, resp)

    def _sse_stream(self, sid, send_endpoint):
        q = queue.Queue()
        with MCP_SSE_LOCK:
            MCP_SSE_SESSIONS[sid] = q
        try:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-cache")
            self.send_header("Connection", "keep-alive")
            self.send_header("Access-Control-Allow-Origin", "*")
            self.end_headers()
            if send_endpoint:
                data = "event: endpoint\ndata: /messages?session_id=%s\n\n" % sid
                self.wfile.write(data.encode("utf-8"))
                self.wfile.flush()
            else:
                self.wfile.write(b": connected\n\n")
                self.wfile.flush()
            while True:
                try:
                    item = q.get(timeout=15)
                    data = "event: message\ndata: %s\n\n" % json.dumps(item, ensure_ascii=False)
                    self.wfile.write(data.encode("utf-8"))
                    self.wfile.flush()
                except queue.Empty:
                    self.wfile.write(b": ping\n\n")
                    self.wfile.flush()
        except Exception:
            pass
        finally:
            with MCP_SSE_LOCK:
                MCP_SSE_SESSIONS.pop(sid, None)

    def do_GET(self):
        parsed = urlparse(self.path)
        path = parsed.path
        if path == "/health":
            self._json(200, {"ok": True, "service": "xclock-mcp", "ha_bridge": bool(HA_API_BASE and HA_AUTH)})
            return
        if path in ("/sse", "/"):
            self._sse_stream(uuid.uuid4().hex, True)
            return
        if path == "/mcp":
            self._sse_stream(uuid.uuid4().hex, False)
            return
        self._json(404, {"error": "not found"})


MCP_SSE_LOCK = threading.Lock()


def run_mcp_server():
    try:
        httpd = ThreadingHTTPServer(("0.0.0.0", MCP_PORT), MCPHandler)
        log("MCP server listening on :%d (/mcp streamable, /sse legacy)" % MCP_PORT)
        httpd.serve_forever()
    except Exception as e:
        log("MCP server failed on :%d: %s" % (MCP_PORT, e))


def main():
    if AUTO_DISCOVER:
        u = urlparse(XCLOCK_URL)
        host = u.hostname
        if not host or not probe_xclock(host, u.port or 8090, timeout=1.5):
            auto_discover_if_needed(force=False)
    log("xclock-hub listening on :%d -> device %s" % (HUB_PORT, XCLOCK_URL))
    poll_once(fetch_styles=True)
    if HA_API_BASE and HA_AUTH:
        refresh_dashboard()
    threading.Thread(target=poll_loop, daemon=True).start()
    threading.Thread(target=run_mcp_server, daemon=True).start()
    start_mqtt()
    httpd = ThreadingHTTPServer(("0.0.0.0", HUB_PORT), HubHandler)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
