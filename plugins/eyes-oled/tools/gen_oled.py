#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成“OLED 灵动大眼”表情包（平滑矢量重绘版）。

参考：https://github.com/lsa709680-source/esp32-sh1106-oled-emojis-web
- 使用其 18 种情绪的 EyeConfig（宽/高/斜度/上下圆角）与镜像规则；
- 用平滑矢量多边形（每段圆角 16 段近似）重绘到 800x480，避免 128x64 位图
  直接放大造成的锯齿；
- 每只眼加上黑色瞳孔与白色高光（细眼/闭眼表情自动省略瞳孔）；
- 保留参考项目的眨眼、左右看、睡觉、头晕、触摸/重力感应等动画，
  生成与凯伦像素眼相同目标文件名集合的 60 个 SWF + 18 张 PNG 预览。
"""
import hashlib
import json
import math
import os
import struct
import sys
import zlib

W, H = 800, 480
SRC_W, SRC_H = 128, 64
S = 4                               # 眼型缩到原来的约 2/3（常规眼睛约 160px 高）
LEFT_CX = 245                       # 两眼中心间距 310px，避免靠太近
RIGHT_CX = 555
EYE_CY = 210                        # 整体上移，底部约 300px，避开底部对话字幕
BG = (0, 0, 0)
EYE_RGB = (72, 228, 242)   # ???????
PUPIL_RGB = (0, 0, 0)
HILITE_RGB = (255, 255, 255)
SEG_CORNER = 16
SEG_CIRCLE = 28
BLINK_WIDTH = 60.0
BLINK_HEIGHT = 2.0

_STYLE_ID = "oled"
_STYLE_NAME = "OLED 灵动大眼"

# 参考 esp32-sh1106-oled-emojis-web / EyePresets.h 的 18 种情绪配置
_PRESETS_RAW = {
    "Normal": dict(OffsetX=0, OffsetY=0, Height=39, Width=42, Slope_Top=0, Slope_Bottom=0, Radius_Top=17, Radius_Bottom=10, Inv_Bottom=4),
    "Happy": dict(OffsetX=0, OffsetY=0, Height=10, Width=40, Slope_Top=0, Slope_Bottom=0, Radius_Top=10, Radius_Bottom=0),
    "Glee": dict(OffsetX=0, OffsetY=0, Height=8, Width=40, Slope_Top=0, Slope_Bottom=0, Radius_Top=8, Radius_Bottom=0),
    "Sad": dict(OffsetX=0, OffsetY=0, Height=15, Width=40, Slope_Top=-0.5, Slope_Bottom=0, Radius_Top=1, Radius_Bottom=10),
    "Worried": dict(OffsetX=0, OffsetY=0, Height=25, Width=40, Slope_Top=-0.1, Slope_Bottom=0, Radius_Top=6, Radius_Bottom=10),
    "Worried_Alt": dict(OffsetX=0, OffsetY=0, Height=35, Width=40, Slope_Top=-0.2, Slope_Bottom=0, Radius_Top=6, Radius_Bottom=10),
    "Focused": dict(OffsetX=0, OffsetY=0, Height=14, Width=40, Slope_Top=0.2, Slope_Bottom=0, Radius_Top=3, Radius_Bottom=1),
    "Annoyed": dict(OffsetX=0, OffsetY=0, Height=12, Width=40, Slope_Top=0, Slope_Bottom=0, Radius_Top=0, Radius_Bottom=10),
    "Annoyed_Alt": dict(OffsetX=0, OffsetY=0, Height=5, Width=40, Slope_Top=0, Slope_Bottom=0, Radius_Top=0, Radius_Bottom=4),
    "Surprised": dict(OffsetX=-2, OffsetY=0, Height=45, Width=45, Slope_Top=0, Slope_Bottom=0, Radius_Top=16, Radius_Bottom=16),
    "Skeptic": dict(OffsetX=0, OffsetY=0, Height=40, Width=40, Slope_Top=0, Slope_Bottom=0, Radius_Top=10, Radius_Bottom=10),
    "Skeptic_Alt": dict(OffsetX=0, OffsetY=-6, Height=26, Width=40, Slope_Top=0.3, Slope_Bottom=0, Radius_Top=1, Radius_Bottom=10),
    "Frustrated": dict(OffsetX=3, OffsetY=-5, Height=12, Width=40, Slope_Top=0, Slope_Bottom=0, Radius_Top=0, Radius_Bottom=10),
    "Unimpressed": dict(OffsetX=3, OffsetY=0, Height=12, Width=40, Slope_Top=0, Slope_Bottom=0, Radius_Top=1, Radius_Bottom=10),
    "Unimpressed_Alt": dict(OffsetX=3, OffsetY=-3, Height=22, Width=40, Slope_Top=0, Slope_Bottom=0, Radius_Top=1, Radius_Bottom=16),
    "Sleepy": dict(OffsetX=0, OffsetY=-2, Height=14, Width=40, Slope_Top=-0.5, Slope_Bottom=-0.5, Radius_Top=3, Radius_Bottom=3),
    "Sleepy_Alt": dict(OffsetX=0, OffsetY=-2, Height=8, Width=40, Slope_Top=-0.5, Slope_Bottom=-0.5, Radius_Top=3, Radius_Bottom=3),
    "Suspicious": dict(OffsetX=0, OffsetY=0, Height=22, Width=40, Slope_Top=0, Slope_Bottom=0, Radius_Top=8, Radius_Bottom=3),
    "Suspicious_Alt": dict(OffsetX=0, OffsetY=-3, Height=16, Width=40, Slope_Top=0.2, Slope_Bottom=0, Radius_Top=6, Radius_Bottom=3),
    "Squint": dict(OffsetX=-10, OffsetY=-3, Height=35, Width=35, Slope_Top=0, Slope_Bottom=0, Radius_Top=8, Radius_Bottom=8),
    "Squint_Alt": dict(OffsetX=5, OffsetY=0, Height=20, Width=20, Slope_Top=0, Slope_Bottom=0, Radius_Top=5, Radius_Bottom=5),
    "Angry": dict(OffsetX=-3, OffsetY=0, Height=20, Width=40, Slope_Top=0.3, Slope_Bottom=0, Radius_Top=2, Radius_Bottom=12),
    "Furious": dict(OffsetX=-2, OffsetY=0, Height=30, Width=40, Slope_Top=0.4, Slope_Bottom=0, Radius_Top=2, Radius_Bottom=8),
    "Scared": dict(OffsetX=-3, OffsetY=0, Height=40, Width=40, Slope_Top=-0.1, Slope_Bottom=0, Radius_Top=12, Radius_Bottom=8),
    "Awe": dict(OffsetX=2, OffsetY=0, Height=35, Width=45, Slope_Top=-0.1, Slope_Bottom=0.1, Radius_Top=12, Radius_Bottom=12),
}

# 表情名 -> (右眼 preset, 左眼 preset)，对应参考项目 FaceExpression
EXPRESSIONS = {
    "normal": ("Normal", "Normal"),
    "angry": ("Angry", "Angry"),
    "glee": ("Glee", "Glee"),
    "happy": ("Happy", "Happy"),
    "sad": ("Sad", "Sad"),
    "worried": ("Worried", "Worried_Alt"),
    "focused": ("Focused", "Focused"),
    "annoyed": ("Annoyed", "Annoyed_Alt"),
    "surprised": ("Surprised", "Surprised"),
    "skeptic": ("Skeptic", "Skeptic_Alt"),
    "frustrated": ("Frustrated", "Frustrated"),
    "unimpressed": ("Unimpressed", "Unimpressed_Alt"),
    "sleepy": ("Sleepy", "Sleepy_Alt"),
    "suspicious": ("Suspicious", "Suspicious_Alt"),
    "squint": ("Squint", "Squint_Alt"),
    "furious": ("Furious", "Furious"),
    "scared": ("Scared", "Scared"),
    "awe": ("Awe", "Awe"),
}

DERIVED = {"cry": "sad", "loving": "happy"}
TOUCH_EXPRESSIONS = {
    "touch_face_cute": "happy",
    "touch_face_angery": "angry",
    "touch_forehead": "worried",
    "hit_mouth": "surprised",
    "hit_nose": "skeptic",
    "poke_eye_angry": "furious",
}


class BitWriter:
    def __init__(self):
        self.bits = []

    def bit(self, v):
        self.bits.append(1 if v else 0)

    def ub(self, n, v):
        for i in range(n - 1, -1, -1):
            self.bit((v >> i) & 1)

    def sb(self, n, v):
        v = int(v)
        if v < 0:
            v += (1 << n)
        self.ub(n, v & ((1 << n) - 1))

    def align(self):
        while len(self.bits) % 8:
            self.bits.append(0)

    def bytes(self):
        self.align()
        out = bytearray()
        for i in range(0, len(self.bits), 8):
            b = 0
            for j in range(8):
                b = (b << 1) | self.bits[i + j]
            out.append(b)
        return bytes(out)


def rect_bits(xmin, xmax, ymin, ymax, nbits=15):
    bw = BitWriter()
    bw.ub(5, nbits)
    bw.sb(nbits, int(round(xmin)))
    bw.sb(nbits, int(round(xmax)))
    bw.sb(nbits, int(round(ymin)))
    bw.sb(nbits, int(round(ymax)))
    return bw.bytes()


def tag(code, payload=b""):
    n = len(payload)
    if n < 0x3f:
        head = struct.pack("<H", (code << 6) | n)
    else:
        head = struct.pack("<HI", (code << 6) | 0x3f, n)
    return head + payload


def matrix_translate(x_px, y_px):
    bw = BitWriter()
    bw.bit(0)
    bw.bit(0)
    bw.ub(5, 15)
    bw.sb(15, int(round(x_px * 20)))
    bw.sb(15, int(round(y_px * 20)))
    return bw.bytes()


def place_at(char_id, depth, x_px=0, y_px=0):
    payload = bytes([0x06]) + struct.pack("<HH", depth, char_id) + matrix_translate(x_px, y_px)
    return tag(26, payload)


def remove_at(depth):
    return tag(28, struct.pack("<H", depth))


def show_frame():
    return tag(1, b"")


def define_polygon_shape(cid, rgb, points):
    """把一块绝对坐标（屏幕像素）的多边形定义成单路径纯色 DefineShape。"""
    pts = []
    for (x, y) in points:
        tx = int(round(x * 20))
        ty = int(round(y * 20))
        if not pts or pts[-1] != (tx, ty):
            pts.append((tx, ty))
    if len(pts) > 1 and pts[0] == pts[-1]:
        pts.pop()
    if len(pts) < 3:
        return b""
    xs = [p[0] for p in pts]
    ys = [p[1] for p in pts]
    out = bytearray()
    out += struct.pack("<H", cid)
    out += rect_bits(min(xs), max(xs), min(ys), max(ys))
    out += bytes([1, 0]) + bytes(rgb) + bytes([0, 0x10])
    sw = BitWriter()
    for b in (0, 0, 0, 1, 0, 1):
        sw.bit(b)
    sw.ub(5, 15)
    sw.sb(15, pts[0][0])
    sw.sb(15, pts[0][1])
    sw.ub(1, 1)
    eb = 15
    prev = pts[0]
    for cur in pts[1:] + [pts[0]]:
        dx = cur[0] - prev[0]
        dy = cur[1] - prev[1]
        sw.bit(1)
        sw.bit(1)
        sw.ub(4, eb - 2)
        sw.bit(1)
        sw.sb(eb, dx)
        sw.sb(eb, dy)
        prev = cur
    for _ in range(6):
        sw.bit(0)
    out += sw.bytes()
    return tag(22, bytes(out))


# ---------------- 眼睛几何（复刻 EyeDrawer） ----------------

def apply_preset(name, mirrored):
    c = dict(_PRESETS_RAW[name])
    c["OffsetX"] = -c["OffsetX"] if mirrored else c["OffsetX"]
    c["OffsetY"] = -c["OffsetY"]
    c["Slope_Top"] = c["Slope_Top"] if mirrored else -c["Slope_Top"]
    c["Slope_Bottom"] = c["Slope_Bottom"] if mirrored else -c["Slope_Bottom"]
    c["Radius_Top"] = float(c["Radius_Top"])
    c["Radius_Bottom"] = float(c["Radius_Bottom"])
    c["Width"] = float(c["Width"])
    c["Height"] = float(c["Height"])
    c["OffsetX"] = float(c["OffsetX"])
    c["OffsetY"] = float(c["OffsetY"])
    c["Slope_Top"] = float(c["Slope_Top"])
    c["Slope_Bottom"] = float(c["Slope_Bottom"])
    c["Inv_Bottom"] = float(c.get("Inv_Bottom", 0))
    return c


def lerp_cfg(a, b, t):
    out = {}
    for k in ("OffsetX", "OffsetY", "Width", "Height", "Slope_Top", "Slope_Bottom", "Radius_Top", "Radius_Bottom", "Inv_Bottom"):
        out[k] = a[k] * (1.0 - t) + b[k] * t
    return out


def blink_cfg(cfg, t):
    out = dict(cfg)
    out["Width"] = (BLINK_WIDTH - cfg["Width"]) * t + cfg["Width"]
    out["Height"] = (BLINK_HEIGHT - cfg["Height"]) * t + cfg["Height"]
    out["Slope_Top"] = cfg["Slope_Top"] * (1.0 - t)
    out["Slope_Bottom"] = cfg["Slope_Bottom"] * (1.0 - t)
    out["Radius_Top"] = cfg["Radius_Top"] * (1.0 - t)
    out["Radius_Bottom"] = cfg["Radius_Bottom"] * (1.0 - t)
    out["Inv_Bottom"] = cfg.get("Inv_Bottom", 0) * (1.0 - t)
    return out


def look_cfg(cfg, x, y, is_left):
    """复刻参考项目 LookAssistant / EyeTransformation（缩放幅度作设备适配）。"""
    out = dict(cfg)
    move_x = -25.0 * x
    move_y = 20.0 * y
    scale_y = (1.0 + (0.2 * x if is_left else -0.2 * x)) * (1.0 - abs(y) * 0.4)
    out["OffsetX"] += move_x
    out["OffsetY"] -= move_y
    out["Height"] *= scale_y
    return out


def eye_outline(cx, cy, cfg, scale=S):
    """生成圆角斜眼睑多边形（屏幕像素坐标）。"""
    ox = cfg["OffsetX"]
    oy = cfg["OffsetY"]
    st = cfg["Slope_Top"]
    sb = cfg["Slope_Bottom"]
    h = cfg["Height"]
    w = cfg["Width"]
    rt = cfg["Radius_Top"]
    rb = cfg["Radius_Bottom"]
    inv = cfg.get("Inv_Bottom", 0.0)
    dyt = h * st / 2.0
    dyb = h * sb / 2.0
    total_h = h + dyt - dyb
    if rb > 0 and rt > 0 and total_h - 1 < rb + rt:
        k = (total_h - 1.0) / (rb + rt)
        rt *= k
        rb *= k
    x0 = cx + (ox - w / 2.0) * scale
    x1 = cx + (ox + w / 2.0) * scale
    yt0 = cy + (oy - h / 2.0 - dyt) * scale
    yt1 = cy + (oy - h / 2.0 + dyt) * scale
    yb0 = cy + (oy + h / 2.0 - dyb) * scale
    yb1 = cy + (oy + h / 2.0 + dyb) * scale
    rts = rt * scale
    rbs = rb * scale
    pts = []

    def arc(ccx, ccy, r, a0, a1):
        if r <= 0.01:
            return
        for i in range(SEG_CORNER + 1):
            a = a0 + (a1 - a0) * i / SEG_CORNER
            pts.append((ccx + r * math.cos(a), ccy + r * math.sin(a)))

    if rts > 0.01:
        pts.append((x0 + rts, yt0))
        pts.append((x1 - rts, yt1))
        arc(x1 - rts, yt1 + rts, rts, -math.pi / 2.0, 0.0)
        if rbs > 0.01:
            pts.append((x1, yb1 - rbs))
        else:
            pts.append((x1, yb1))
    else:
        pts.append((x0, yt0))
        pts.append((x1, yt1))
        if rbs > 0.01:
            pts.append((x1, yb1 - rbs))
        else:
            pts.append((x1, yb1))
    if rbs > 0.01:
        arc(x1 - rbs, yb1 - rbs, rbs, 0.0, math.pi / 2.0)
        # ??????????????????/?????
        xa = x1 - rbs
        xb = x0 + rbs
        if inv > 0.01 and xa > xb:
            steps = 20
            for j in range(1, steps):
                tt = j / steps
                xx = xa + (xb - xa) * tt
                base_y = yb1 + (yb0 - yb1) * tt
                yy = base_y - inv * S * math.sin(math.pi * tt)
                pts.append((xx, yy))
        pts.append((x0 + rbs, yb0))
        arc(x0 + rbs, yb0 - rbs, rbs, math.pi / 2.0, math.pi)
        if rts > 0.01:
            pts.append((x0, yt0 + rts))
    else:
        pts.append((x0, yb0))
        if rts > 0.01:
            pts.append((x0, yt0 + rts))
    if rts > 0.01:
        arc(x0 + rts, yt0 + rts, rts, math.pi, 3.0 * math.pi / 2.0)
    return pts


def circle_poly(cx, cy, r, n=SEG_CIRCLE):
    return [(cx + r * math.cos(2 * math.pi * i / n), cy + r * math.sin(2 * math.pi * i / n)) for i in range(n)]


def scene_shapes(left_cfg, right_cfg, show_pupils=True, look=None):
    """返回一帧需要绘制的形状列表 [(rgb, points), ...]，按叠放顺序。"""
    if look is not None:
        lx, ly = look
        left_cfg = look_cfg(left_cfg, lx, ly, True)
        right_cfg = look_cfg(right_cfg, lx, ly, False)
    shapes = []
    eyes = []
    for cx, cfg in ((LEFT_CX, left_cfg), (RIGHT_CX, right_cfg)):
        pts = eye_outline(cx, EYE_CY, cfg)
        shapes.append((EYE_RGB, pts))
        eyes.append((cx, cfg))
    return shapes


def build_swf(frames, fps=12):
    """frames: list[list[(rgb, points)]] -> 平滑矢量 SWF。"""
    key_to_cid = {}
    cid_shapes = {}
    shape_order = []
    frame_cids = []
    for shapes in frames:
        cids = []
        for rgb, pts in shapes:
            rounded = tuple((int(round(x * 20)), int(round(y * 20))) for (x, y) in pts)
            key = (rgb, rounded)
            cid = key_to_cid.get(key)
            if cid is None:
                cid = len(key_to_cid) + 1
                key_to_cid[key] = cid
                cid_shapes[cid] = (rgb, pts)
                shape_order.append(cid)
            cids.append(cid)
        frame_cids.append(cids)

    body = bytearray()
    body += tag(69, b"\x10\x00\x00\x00")
    body += tag(9, bytes(BG))
    for cid in shape_order:
        rgb, pts = cid_shapes[cid]
        body += define_polygon_shape(cid, rgb, pts)

    prev = []
    for cids in frame_cids:
        if cids != prev:
            for depth in range(1, len(prev) + 1):
                body += remove_at(depth)
            for depth, cid in enumerate(cids, 1):
                body += place_at(cid, depth, 0, 0)
            prev = cids
        body += show_frame()
    body += tag(0, b"")

    rect = rect_bits(0, W * 20, 0, H * 20)
    tail = struct.pack("<H", int(fps * 256)) + struct.pack("<H", len(frames))
    total = 8 + len(rect) + len(tail) + len(body)
    return b"FWS\x08" + struct.pack("<I", total) + rect + tail + bytes(body)


def expr_cfgs(expr, look=None, closed_scale=1.0):
    rname, lname = EXPRESSIONS[expr]
    left = apply_preset(lname, True)
    right = apply_preset(rname, False)
    if closed_scale != 1.0:
        for c in (left, right):
            c["Height"] *= closed_scale
            c["Radius_Top"] *= closed_scale
            c["Radius_Bottom"] *= closed_scale
    if look is not None:
        lx, ly = look
        left = look_cfg(left, lx, ly, True)
        right = look_cfg(right, lx, ly, False)
    return left, right


def frame_for(expr, pupils=None, look=None, closed_scale=1.0):
    left, right = expr_cfgs(expr, look=look, closed_scale=closed_scale)
    if pupils is None:
        pupils = min(left["Height"], right["Height"]) >= 10.0
    return scene_shapes(left, right, show_pupils=pupils)


def blink_frames(expr, hold_open=10, look=None):
    rname, lname = EXPRESSIONS[expr]
    left0 = apply_preset(lname, True)
    right0 = apply_preset(rname, False)
    pupils = min(left0["Height"], right0["Height"]) >= 10.0
    base = scene_shapes(left0, right0, show_pupils=pupils, look=look)
    frames = [base] * max(1, hold_open)
    # 闭眼速度：先快后慢，再恢复；t^2 与参考 EyeBlink 类似
    for t in (0.12, 0.35, 0.65, 0.9, 1.0, 1.0, 0.8, 0.5, 0.22):
        left = blink_cfg(left0, t)
        right = blink_cfg(right0, t)
        frames.append(scene_shapes(left, right, show_pupils=(pupils and t < 0.45), look=look))
    return frames


def hold_frames(expr, count=8, look=None):
    base = frame_for(expr, look=look)
    return [base] * count


def ease_in_out(t):
    t = max(0.0, min(1.0, t))
    return t * t * (3.0 - 2.0 * t)


def make_frame(expr, look=None, scale=1.0, closed_scale=1.0, y_shift=0.0, pupils=None):
    rname, lname = EXPRESSIONS[expr]
    left = apply_preset(lname, True)
    right = apply_preset(rname, False)
    for c in (left, right):
        if closed_scale != 1.0:
            c["Height"] *= closed_scale
            c["Radius_Top"] *= closed_scale
            c["Radius_Bottom"] *= closed_scale
        if scale != 1.0:
            c["Height"] *= scale
            c["Width"] *= (1.0 + (scale - 1.0) * 0.45)
            c["Radius_Top"] *= scale
            c["Radius_Bottom"] *= scale
        if y_shift:
            c["OffsetY"] += y_shift
    if pupils is None:
        pupils = min(left["Height"], right["Height"]) >= 10.0
    return scene_shapes(left, right, show_pupils=pupils, look=look)


def breath_frames(expr, count=6, look=None, amp=0.02):
    frames = []
    for i in range(max(1, count)):
        t = (i / (count - 1.0)) if count > 1 else 0.0
        s = 1.0 + amp * math.sin(math.pi * t)
        frames.append(make_frame(expr, look=look, scale=s))
    return frames


def glance_frames(expr, start_look, end_look, steps=6, hold=0):
    if start_look is None:
        start_look = (0.0, 0.0)
    if end_look is None:
        end_look = (0.0, 0.0)
    frames = []
    for i in range(max(2, steps)):
        t = ease_in_out(i / (steps - 1.0))
        lx = start_look[0] + (end_look[0] - start_look[0]) * t
        ly = start_look[1] + (end_look[1] - start_look[1]) * t
        frames.append(make_frame(expr, look=(lx, ly)))
    for _ in range(max(0, hold)):
        frames.append(make_frame(expr, look=end_look))
    return frames


def smooth_blink_frames(expr, look=None, closed_hold=2):
    rname, lname = EXPRESSIONS[expr]
    left0 = apply_preset(lname, True)
    right0 = apply_preset(rname, False)
    pupils = min(left0["Height"], right0["Height"]) >= 10.0
    frames = []
    for t in (0.10, 0.26, 0.48, 0.72, 0.90, 1.0):
        left = blink_cfg(left0, t)
        right = blink_cfg(right0, t)
        frames.append(scene_shapes(left, right, show_pupils=(pupils and t < 0.45), look=look))
    for _ in range(max(1, closed_hold)):
        frames.append(scene_shapes(blink_cfg(left0, 1.0), blink_cfg(right0, 1.0), show_pupils=False, look=look))
    for t in (0.88, 0.68, 0.44, 0.22, 0.08):
        left = blink_cfg(left0, t)
        right = blink_cfg(right0, t)
        frames.append(scene_shapes(left, right, show_pupils=(pupils and t < 0.45), look=look))
    return frames


def listen_dots(phase):
    """??????????????????????? SWF ????"""
    shapes = []
    for side_x in (94, 706):
        for i in range(3):
            ph = 2.0 * math.pi * (phase + i * 0.30)
            v = (math.sin(ph) + 1.0) / 2.0
            r = int(round(4.5 + 4.0 * v))
            shapes.append((EYE_RGB, circle_poly(side_x, 172 + i * 36, r, n=20)))
    return shapes


def make_idle_frames():
    frames = []
    frames += breath_frames("normal", 8, amp=0.015)
    frames += smooth_blink_frames("normal", closed_hold=2)
    frames += breath_frames("normal", 6, amp=0.015)
    frames += glance_frames("normal", (0.0, 0.0), (-0.16, 0.0), steps=6)
    frames += breath_frames("normal", 4, look=(-0.16, 0.0), amp=0.012)
    frames += smooth_blink_frames("normal", look=(-0.16, 0.0), closed_hold=1)
    frames += glance_frames("normal", (-0.16, 0.0), (0.16, 0.0), steps=10)
    frames += breath_frames("normal", 4, look=(0.16, 0.0), amp=0.012)
    frames += smooth_blink_frames("normal", look=(0.16, 0.0), closed_hold=1)
    frames += glance_frames("normal", (0.16, 0.0), (0.0, 0.0), steps=6)
    frames += breath_frames("normal", 8, amp=0.015)
    frames += smooth_blink_frames("normal", closed_hold=1)
    frames += breath_frames("normal", 4, amp=0.01)
    return frames


def make_listening_frames():
    frames = []
    phase = 0.0
    phase_step = 0.075
    # ?????????????????????????
    for i in range(5):
        t = ease_in_out(i / 4.0)
        s = 0.90 + 0.10 * t
        shapes = make_frame("normal", scale=s)
        shapes += listen_dots(phase)
        frames.append(shapes)
        phase += phase_step
    # ????????? + ?? + ???? + ??????
    frames += [make_frame("normal", scale=1.0 + 0.015 * math.sin(math.pi * i / 5.0)) + listen_dots(phase + i * phase_step) for i in range(5)]
    phase += 5 * phase_step
    for i in range(7):
        t = ease_in_out(i / 6.0)
        lx = -0.32 * t
        frames.append(make_frame("normal", look=(lx, 0.0)) + listen_dots(phase))
        phase += phase_step
    for i in range(3):
        frames.append(make_frame("normal", look=(-0.32, 0.0), scale=1.0 + 0.012 * math.sin(math.pi * (i + 1) / 4.0)) + listen_dots(phase))
        phase += phase_step
    for i in range(9):
        t = ease_in_out(i / 8.0)
        lx = -0.32 + 0.64 * t
        frames.append(make_frame("normal", look=(lx, 0.0)) + listen_dots(phase))
        phase += phase_step
    for i in range(3):
        frames.append(make_frame("normal", look=(0.32, 0.0), scale=1.0 + 0.012 * math.sin(math.pi * (i + 1) / 4.0)) + listen_dots(phase))
        phase += phase_step
    for i in range(7):
        t = ease_in_out(i / 6.0)
        lx = 0.32 * (1.0 - t)
        ly = -0.08 * t
        frames.append(make_frame("normal", look=(lx, ly)) + listen_dots(phase))
        phase += phase_step
    frames += [make_frame("normal", look=(0.0, -0.08), scale=1.0 + 0.014 * math.sin(math.pi * i / 4.0)) + listen_dots(phase + i * phase_step) for i in range(4)]
    phase += 4 * phase_step
    for f in smooth_blink_frames("normal", look=(0.0, -0.08), closed_hold=2):
        frames.append(f + listen_dots(phase))
        phase += phase_step
    for i in range(4):
        t = ease_in_out(i / 3.0)
        frames.append(make_frame("normal", look=(0.0, -0.08 * (1.0 - t))) + listen_dots(phase))
        phase += phase_step
    for i in range(5):
        frames.append(make_frame("normal", scale=1.0 + 0.012 * math.sin(math.pi * i / 4.0)) + listen_dots(phase))
        phase += phase_step
    return frames


def make_default_talk_frames():
    """?????????????????????????????????"""
    frames = []
    frames += breath_frames("normal", 6, amp=0.018)
    frames += smooth_blink_frames("normal", closed_hold=2)
    frames += breath_frames("normal", 5, amp=0.018)
    frames += glance_frames("normal", (0.0, 0.0), (-0.14, 0.02), steps=6, hold=2)
    frames += smooth_blink_frames("normal", look=(-0.14, 0.02), closed_hold=1)
    frames += glance_frames("normal", (-0.14, 0.02), (0.0, 0.0), steps=6)
    frames += breath_frames("normal", 4, amp=0.016)
    frames += glance_frames("normal", (0.0, 0.0), (0.14, 0.02), steps=6, hold=2)
    frames += smooth_blink_frames("normal", look=(0.14, 0.02), closed_hold=1)
    frames += glance_frames("normal", (0.14, 0.02), (0.0, 0.0), steps=6)
    frames += breath_frames("normal", 4, amp=0.016)
    frames += smooth_blink_frames("normal", closed_hold=1)
    frames += breath_frames("normal", 5, amp=0.012)
    return frames


def make_sleep_frames():
    frames = []
    # 缓慢呼吸：Sleepy 与稍闭上的形态之间缓动
    rname, lname = EXPRESSIONS["sleepy"]
    left0, right0 = expr_cfgs("sleepy")
    for i in range(24):
        phase = (math.sin(2.0 * math.pi * i / 24.0) + 1.0) / 2.0  # 0..1..0
        k = 0.72 + 0.28 * phase
        left = dict(left0)
        right = dict(right0)
        for c in (left, right):
            c["Height"] *= k
            c["Radius_Top"] *= k
            c["Radius_Bottom"] *= k
        frames.append(scene_shapes(left, right, show_pupils=False))
    return frames


def make_dizzy_frames():
    frames = []
    base_l = apply_preset("Squint_Alt", True)
    base_r = apply_preset("Squint", False)
    swap_l = apply_preset("Squint", True)
    swap_r = apply_preset("Squint_Alt", False)
    for i in range(12):
        k = (math.sin(2.0 * math.pi * i / 12.0) + 1.0) / 2.0
        left = lerp_cfg(base_l, swap_l, k)
        right = lerp_cfg(base_r, swap_r, k)
        frames.append(scene_shapes(left, right, show_pupils=True))
    return frames


def make_confused_frames():
    frames = []
    frames += hold_frames("skeptic", 8)
    frames += blink_frames("skeptic", hold_open=1)[2:]
    frames += hold_frames("skeptic", 4, look=(-0.2, 0.1))
    frames += hold_frames("skeptic", 6)
    return frames


def make_tired_frames():
    frames = []
    frames += hold_frames("sleepy", 10)
    frames += blink_frames("sleepy", hold_open=2)[2:]
    frames += hold_frames("sleepy", 8)
    return frames


def make_expr_frames(expr, open_frames=10):
    return blink_frames(expr, hold_open=open_frames)


# ---------------- 表情 PNG 预览 ----------------

def shapes_to_image(shapes, out_size=256):
    if not shapes:
        return None
    xs = []
    ys = []
    for rgb, pts in shapes:
        xs += [p[0] for p in pts]
        ys += [p[1] for p in pts]
    x0, x1, y0, y1 = min(xs), max(xs), min(ys), max(ys)
    bw, bh = max(1e-6, x1 - x0), max(1e-6, y1 - y0)
    pad = 14
    sc = min((out_size - pad * 2) / bw, (out_size - pad * 2) / bh)
    ox = (out_size - bw * sc) / 2.0
    oy = (out_size - bh * sc) / 2.0
    from PIL import Image, ImageDraw
    ss = 3
    im = Image.new("RGBA", (out_size * ss, out_size * ss), (0, 0, 0, 0))
    dr = ImageDraw.Draw(im)
    for rgb, pts in shapes:
        p = [((ox + (x - x0) * sc) * ss, (oy + (y - y0) * sc) * ss) for (x, y) in pts]
        dr.polygon(p, fill=(rgb[0], rgb[1], rgb[2], 255))
    return im.resize((out_size, out_size), Image.Resampling.LANCZOS)


def write_png(path, shapes, out_size=256):
    im = shapes_to_image(shapes, out_size)
    im.save(path)


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def main():
    pack_dir = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    out_dir = sys.argv[1] if len(sys.argv) > 1 else os.path.join(pack_dir, "files")
    files_dir = out_dir
    stickers_dir = os.path.join(pack_dir, "stickers")
    os.makedirs(files_dir, exist_ok=True)
    os.makedirs(stickers_dir, exist_ok=True)

    all_faces = dict(EXPRESSIONS)
    for k in DERIVED:
        all_faces[k] = None
    for k in TOUCH_EXPRESSIONS:
        all_faces[k] = None

    outputs = {
        "idle.swf": make_idle_frames(),
        "recognize.swf": make_listening_frames(),
        "百科问答形象.swf": make_default_talk_frames(),
        "sleep.swf": make_sleep_frames(),
        "Confused.swf": make_confused_frames(),
    }
    root_map = {
        "happy.swf": "happy",
        "sad.swf": "sad",
        "cry.swf": "sad",
        "angery.swf": "angry",
        "be_cool.swf": "unimpressed",
        "complacent.swf": "glee",
        "worship.swf": "awe",
        "serious.swf": "focused",
        "gsensor/dizziness.swf": "__DIZZY__",
        "gsensor/fear.swf": "scared",
        "gsensor/pitiful.swf": "sad",
        "idle/hit_mouth.swf": "hit_mouth",
        "idle/hit_nose.swf": "hit_nose",
        "idle/poke_eye_angry.swf": "poke_eye_angry",
        "idle/touch_face_cute.swf": "touch_face_cute",
        "idle/touch_forehead.swf": "touch_forehead",
        "touch_face_cute.swf": "touch_face_cute",
        "touch_face_angery.swf": "touch_face_angery",
        "touch_forehead.swf": "touch_forehead",
        "dizziness.swf": "__DIZZY__",
        "fear.swf": "scared",
        "hit_mouth.swf": "hit_mouth",
    }
    for fname, ex in root_map.items():
        if ex == "__DIZZY__":
            outputs[fname] = make_dizzy_frames()
        elif ex in TOUCH_EXPRESSIONS:
            outputs[fname] = make_expr_frames(TOUCH_EXPRESSIONS[ex], 8)
        elif ex in DERIVED:
            outputs[fname] = make_expr_frames(DERIVED[ex], 10)
        else:
            outputs[fname] = make_expr_frames(ex, 10)
    cmd_map = {
        "cmd_emotion/happy.swf": "happy",
        "cmd_emotion/cry.swf": "sad",
        "cmd_emotion/angry.swf": "angry",
        "cmd_emotion/sad.swf": "sad",
        "cmd_emotion/serious.swf": "focused",
        "cmd_emotion/grim.swf": "frustrated",
        "cmd_emotion/fear.swf": "scared",
        "cmd_emotion/shy.swf": "happy",
    }
    for fname, ex in cmd_map.items():
        outputs[fname] = make_expr_frames(ex, 10)
    sentiment_map = {
        "hai_pa.swf": "scared", "hai_xiu.swf": "happy", "wei_qu.swf": "worried",
        "ke_lian.swf": "sad", "kai_xin.swf": "happy", "nan_guo.swf": "sad",
        "zhu_fu.swf": "glee", "sheng_qi.swf": "angry", "jing_ya.swf": "surprised",
        "ji_du.swf": "suspicious", "jing_ti.swf": "suspicious", "an_xin.swf": "normal",
        "fang_song.swf": "squint", "cong_bai.swf": "awe", "si_nian.swf": "happy",
        "qi_dai.swf": "happy", "mi_mang.swf": "skeptic", "hun_shui.swf": "sleepy",
        "de_yi.swf": "glee", "fan_zao.swf": "annoyed",
        "jiao_lv.swf": "worried", "leng_ku.swf": "unimpressed", "tong_ku.swf": "sad",
        "yan_su.swf": "focused", "zeng_hen.swf": "furious",
    }
    for fname, ex in sentiment_map.items():
        outputs["sentiment/" + fname] = make_expr_frames(ex, 10)

    total = 0
    file_entries = []
    for rel in sorted(outputs):
        path = os.path.join(files_dir, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        data = build_swf(outputs[rel], fps=12)
        with open(path, "wb") as f:
            f.write(data)
        total += len(data)
        file_entries.append({
            "path": "files/" + rel,
            "target": rel,
            "size": len(data),
            "sha256": hashlib.sha256(data).hexdigest(),
        })
        if rel in ("idle.swf", "recognize.swf", "百科问答形象.swf", "sleep.swf", "gsensor/dizziness.swf", "Confused.swf"):
            print(rel, len(data), "frames", len(outputs[rel]))
    print("total files", len(outputs), "bytes", total)

    sticker_entries = []
    for name in sorted(EXPRESSIONS):
        path = os.path.join(stickers_dir, name + ".png")
        write_png(path, frame_for(name))
        sticker_entries.append({
            "path": "stickers/" + name + ".png",
            "size": os.path.getsize(path),
            "sha256": sha256_file(path),
        })
    print("stickers", len(sticker_entries))

    files_list_path = os.path.join(pack_dir, "files.list")
    with open(files_list_path, "w", encoding="utf-8", newline="\n") as f:
        for e in file_entries:
            f.write(e["target"] + "\n")

    plugin_bin = os.path.join(pack_dir, "xwplug-eyes")
    manifest = {
        "id": "eyes-oled",
        "name": "OLED 灵动大眼表情包",
        "version": "3.1.0",
        "type": "eyes_style",
        "description": "参考照片同款霓虹青纯色大眼与 esp32-sh1106-oled-emojis-web 的 18 种情绪眼型重新绘制：无瞳孔、圆弧凹底笑眼与圆角斜眼睑，800x480 平滑矢量 SWF；v3.1 优化对话默认表情与动态：更柔和的默认大眼造型、自然呼吸/平滑扫视/柔和眨眼，聆听时两侧三点脉冲光点，重新设计待机与问答默认动画；含 60 个动画与 18 张 PNG 预览；可与凯伦像素眼独立共存、切换。",
        "plugin_name": "eyes",
        "plugin_binary": "xwplug-eyes",
        "plugin_size": os.path.getsize(plugin_bin) if os.path.exists(plugin_bin) else 0,
        "plugin_sha256": sha256_file(plugin_bin) if os.path.exists(plugin_bin) else "",
        "style_id": _STYLE_ID,
        "style_root": "eyes/" + _STYLE_ID,
        "files_list": "files.list",
        "api": "/api/plugin/eyes/apply",
        "source": "esp32-sh1106-oled-emojis-web (lsa709680-source, MIT) / EyePresets + EyeDrawer",
        "generator": "plugins/eyes-oled/tools/gen_oled.py",
        "files": file_entries,
        "stickers": sticker_entries,
        "sticker_packs": [{
            "id": _STYLE_ID,
            "name": _STYLE_NAME,
            "dir": "stickers",
            "stickers": sticker_entries,
        }],
        "styles": [{
            "id": _STYLE_ID,
            "name": _STYLE_NAME,
            "dir": "files",
            "files": file_entries,
        }],
        "style_ids": [_STYLE_ID],
        "files_count": len(file_entries),
        "size": sum(e["size"] for e in file_entries),
        "stickers_count": len(sticker_entries),
        "sticker_packs_count": 1,
    }
    manifest_path = os.path.join(pack_dir, "manifest.json")
    with open(manifest_path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(manifest, f, ensure_ascii=False, indent=2)
        f.write("\n")
    print("manifest", manifest_path, "size", manifest["size"])


if __name__ == "__main__":
    main()
