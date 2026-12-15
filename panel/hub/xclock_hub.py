#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
xclock-hub — 智伴 1X 待机时钟 xclock 的轻量控制/监控中心

- 只依赖 Python 标准库（MQTT 桥接需要 paho-mqtt，可选）
- 代理设备 xclock 的 Web API（:8090），供手机/平板/HAOS iframe 使用
- 可选 MQTT Discovery：接入 Home Assistant OS，自动发现实体
"""
import http.client
import json
import os
import threading
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse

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

XCLOCK_URL = str(OPTS.get("xclock_url") or os.environ.get("XCLOCK_URL") or "http://192.168.1.143:8090").rstrip("/")
HUB_PORT = int(os.environ.get("HUB_PORT", "8091"))
POLL_SEC = float(OPTS.get("poll_sec") or os.environ.get("POLL_SEC", "3"))
STATIC_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "static")

MQTT_HOST = str(OPTS.get("mqtt_host") or os.environ.get("MQTT_HOST", "")).strip()
MQTT_PORT = int(OPTS.get("mqtt_port") or os.environ.get("MQTT_PORT", "1883"))
MQTT_USER = str(OPTS.get("mqtt_user") or os.environ.get("MQTT_USER", ""))
MQTT_PASS = str(OPTS.get("mqtt_pass") or os.environ.get("MQTT_PASS", ""))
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
        data = json.dumps(payload).encode("utf-8")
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
    log("MQTT disconnected")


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
        log("MQTT bridge starting -> %s:%s" % (MQTT_HOST, MQTT_PORT))
    except Exception as e:
        MQTT_STATUS["error"] = str(e)
        log("MQTT init failed: %s" % e)


def poll_loop():
    while True:
        poll_once(fetch_styles=True)
        publish_mqtt_state()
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
        if path == "/api/refresh":
            poll_once(fetch_styles=True)
            self._json(200, snapshot())
            return
        self._json(404, {"ok": False, "error": "not found"})


def main():
    log("xclock-hub listening on :%d -> device %s" % (HUB_PORT, XCLOCK_URL))
    poll_once(fetch_styles=True)
    threading.Thread(target=poll_loop, daemon=True).start()
    start_mqtt()
    httpd = ThreadingHTTPServer(("0.0.0.0", HUB_PORT), HubHandler)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
