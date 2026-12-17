#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Generate OLED geometric-eye SWF pack from esp32-sh1106-oled-emojis-web.

Ports the 128x64 SH1106 EyeDrawer + 18 FaceExpression presets from
lsa709680-source/esp32-sh1106-oled-emojis-web (MIT).

Device player compatibility: every block is a simple single-rectangle
DefineShape placed with translate-only matrices (same scheme as the Karen
pixel pack; avoids complex multi-edge shapes that make Swfdec/MMM stall).
Smooth edges come from 2px scanline strips merged vertically where possible.
Default/idle eyes also get gaze drift + blink; other expressions blink.
"""
import math
import os
import struct
import sys

from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gen_karen as G  # noqa: E402
from oled_presets import EXPRESSIONS, PRESETS  # noqa: E402

OW, OH = 128, 64
SCALE = 4.2
DEV_CX, DEV_CY = 400.0, 212.0
STRIP_H = 2
BLINK_H = 6
EYE_RGB = (235, 250, 255)
BG_RGB = (0, 0, 0)
LEFT_CX, RIGHT_CX, EYE_CY = 40, 88, 32


def apply_preset(preset, mirrored):
    c = dict(PRESETS[preset])
    c["OffsetX"] = -c["OffsetX"] if mirrored else c["OffsetX"]
    c["OffsetY"] = -c["OffsetY"]
    c["Slope_Top"] = c["Slope_Top"] if mirrored else -c["Slope_Top"]
    c["Slope_Bottom"] = c["Slope_Bottom"] if mirrored else -c["Slope_Bottom"]
    return c


def eye_geometry(cfg, cx, cy):
    c = dict(cfg)
    delta_y_top = int(c["Height"] * c["Slope_Top"] / 2.0)
    delta_y_bottom = int(c["Height"] * c["Slope_Bottom"] / 2.0)
    total_h = c["Height"] + delta_y_top - delta_y_bottom
    if c["Radius_Bottom"] > 0 and c["Radius_Top"] > 0 and \
       total_h - 1 < c["Radius_Bottom"] + c["Radius_Top"]:
        rt = int(c["Radius_Top"] * (total_h - 1) / (c["Radius_Bottom"] + c["Radius_Top"]))
        rb = int(c["Radius_Bottom"] * (total_h - 1) / (c["Radius_Bottom"] + c["Radius_Top"]))
        c["Radius_Top"] = rt
        c["Radius_Bottom"] = rb
    w2 = int(c["Width"] / 2)
    h2 = int(c["Height"] / 2)
    ox, oy = c["OffsetX"], c["OffsetY"]
    rt, rb = c["Radius_Top"], c["Radius_Bottom"]
    TLc_y = int(cy + oy - h2 + rt - delta_y_top)
    TLc_x = int(cx + ox - w2 + rt)
    TRc_y = int(cy + oy - h2 + rt + delta_y_top)
    TRc_x = int(cx + ox + w2 - rt)
    BLc_y = int(cy + oy + h2 - rb - delta_y_bottom)
    BLc_x = int(cx + ox - w2 + rb)
    BRc_y = int(cy + oy + h2 - rb + delta_y_bottom)
    BRc_x = int(cx + ox + w2 - rb)
    return {
        "TL": (TLc_x, TLc_y), "TR": (TRc_x, TRc_y),
        "BL": (BLc_x, BLc_y), "BR": (BRc_x, BRc_y),
        "rt": rt, "rb": rb,
    }


def _arc(pts, cx, cy, r, a0, a1, steps=12):
    for i in range(1, steps + 1):
        t = a0 + (a1 - a0) * i / steps
        pts.append((cx + r * math.cos(t), cy + r * math.sin(t)))


def eye_polygon(cfg, cx, cy):
    g = eye_geometry(cfg, cx, cy)
    TLx, TLy = g["TL"]
    TRx, TRy = g["TR"]
    BLx, BLy = g["BL"]
    BRx, BRy = g["BR"]
    rt, rb = g["rt"], g["rb"]
    pts = [(TLx, TLy - rt), (TRx, TRy - rt)]
    if rt > 0:
        _arc(pts, TRx, TRy, rt, -math.pi / 2, 0)
    pts.append((BRx + rb, BRy))
    if rb > 0:
        _arc(pts, BRx, BRy, rb, 0, math.pi / 2)
    pts.append((BLx, BLy + rb))
    if rb > 0:
        _arc(pts, BLx, BLy, rb, math.pi / 2, math.pi)
    pts.append((TLx - rt, TLy))
    if rt > 0:
        _arc(pts, TLx, TLy, rt, math.pi, 3 * math.pi / 2)
        pts.pop()
    out = []
    for p in pts:
        if not out or abs(p[0] - out[-1][0]) > 1e-6 or abs(p[1] - out[-1][1]) > 1e-6:
            out.append(p)
    if len(out) > 1 and abs(out[0][0] - out[-1][0]) < 1e-6 and abs(out[0][1] - out[-1][1]) < 1e-6:
        out.pop()
    return out


def poly_to_device(poly):
    return [((x - OW / 2.0) * SCALE + DEV_CX, (y - OH / 2.0) * SCALE + DEV_CY) for x, y in poly]


def poly_to_strips(pts):
    rects = []
    prev = None
    y = 0
    while y < G.H:
        yc = y + STRIP_H / 2.0
        xs = []
        n = len(pts)
        for i in range(n):
            x1, y1 = pts[i]
            x2, y2 = pts[(i + 1) % n]
            if (y1 <= yc < y2) or (y2 <= yc < y1):
                xs.append(x1 + (yc - y1) * (x2 - x1) / (y2 - y1))
        if xs:
            xs.sort()
            x0 = int(round(xs[0]))
            x1 = int(round(xs[-1]))
            x0 = max(0, min(G.W, x0))
            x1 = max(0, min(G.W, x1))
        else:
            x0 = x1 = 0
        if x1 > x0:
            if prev and prev[0] == x0 and prev[1] == x1 and prev[3] == y:
                prev = (x0, x1, prev[2], y + STRIP_H)
            else:
                if prev:
                    rects.append((prev[0], prev[2], prev[1] - prev[0], prev[3] - prev[2]))
                prev = (x0, x1, y, y + STRIP_H)
        elif prev:
            rects.append((prev[0], prev[2], prev[1] - prev[0], prev[3] - prev[2]))
            prev = None
        y += STRIP_H
    if prev:
        rects.append((prev[0], prev[2], prev[1] - prev[0], prev[3] - prev[2]))
    return rects


def expr_rects(expr):
    ex = EXPRESSIONS[expr]
    left = apply_preset(ex["left"], True)
    right = apply_preset(ex["right"], False)
    lr = poly_to_strips(poly_to_device(eye_polygon(left, LEFT_CX, EYE_CY)))
    rr = poly_to_strips(poly_to_device(eye_polygon(right, RIGHT_CX, EYE_CY)))
    return lr, rr


def blink_bars(lr, rr):
    bars = []
    for side in (lr, rr):
        if not side:
            continue
        xmin = min(r[0] for r in side)
        xmax = max(r[0] + r[2] for r in side)
        ymin = min(r[1] for r in side)
        ymax = max(r[1] + r[3] for r in side)
        cy = int(round((ymin + ymax) / 2.0 - BLINK_H / 2.0))
        bars.append((xmin, cy, xmax - xmin, BLINK_H))
    return bars


def shift_rects(rects, dx, dy):
    return [(r[0] + dx, r[1] + dy, r[2], r[3]) for r in rects]


def define_rect_shape(cid, w_px, h_px, rgb):
    w = int(round(w_px * 20))
    h = int(round(h_px * 20))
    out = bytearray()
    out += struct.pack("<H", cid)
    out += G.rect_bits(0, w, 0, h)
    out += bytes([1, 0]) + bytes(rgb) + bytes([0, 0x10])
    sw = G.BitWriter()
    for b in (0, 0, 0, 1, 0, 1):
        sw.bit(b)
    sw.ub(5, 15)
    sw.sb(15, 0)
    sw.sb(15, 0)
    sw.ub(1, 1)
    maxd = max(abs(w), abs(h))
    eb = max(3, maxd.bit_length() + 1)
    for ex, ey in ((w, 0), (0, h), (-w, 0), (0, -h)):
        sw.bit(1)
        sw.bit(1)
        sw.ub(4, eb - 2)
        sw.bit(1)
        sw.sb(eb, ex)
        sw.sb(eb, ey)
    for _ in range(6):
        sw.bit(0)
    out += sw.bytes()
    return G.tag(22, bytes(out))


def build_swf(frames, fps=12):
    shape_ids = {}
    shape_defs = []
    for fr in frames:
        for (x, y, w, h) in fr:
            key = (w, h)
            if key not in shape_ids:
                cid = len(shape_ids) + 1
                shape_ids[key] = cid
                shape_defs.append((cid, w, h))
    body = bytearray()
    body += G.tag(69, b"\x10\x00\x00\x00")
    body += G.tag(9, bytes(BG_RGB))
    for cid, w, h in shape_defs:
        body += define_rect_shape(cid, w, h, EYE_RGB)
    prev_n = 0
    prev_frame = None
    for fr in frames:
        if fr != prev_frame:
            for d in range(1, prev_n + 1):
                body += G.remove_at(d)
            for idx, (x, y, w, h) in enumerate(fr, 1):
                body += G.place_at(shape_ids[(w, h)], idx, x, y)
            prev_n = len(fr)
            prev_frame = fr
        body += G.show_frame()
    body += G.tag(0, b"")
    rect = G.rect_bits(0, G.W * 20, 0, G.H * 20)
    tail = struct.pack("<H", int(fps * 256)) + struct.pack("<H", len(frames))
    total = 8 + len(rect) + len(tail) + len(body)
    return b"FWS\x08" + struct.pack("<I", total) + rect + tail + bytes(body)


ROOT_MAP = {
    "idle.swf": "Normal",
    "recognize.swf": "Normal",
    "sleep.swf": "Sleepy",
    "happy.swf": "Happy",
    "sad.swf": "Sad",
    "cry.swf": "Sad",
    "angery.swf": "Angry",
    "be_cool.swf": "Unimpressed",
    "complacent.swf": "Glee",
    "Confused.swf": "Skeptic",
    "worship.swf": "Awe",
    "百科问答形象.swf": "Normal",
    "gsensor/dizziness.swf": "Surprised",
    "gsensor/fear.swf": "Scared",
    "gsensor/pitiful.swf": "Sad",
    "idle/hit_mouth.swf": "Surprised",
    "idle/hit_nose.swf": "Skeptic",
    "idle/poke_eye_angry.swf": "Furious",
    "idle/touch_face_cute.swf": "Happy",
    "idle/touch_forehead.swf": "Worried",
    "touch_face_cute.swf": "Happy",
    "touch_face_angery.swf": "Angry",
    "touch_forehead.swf": "Worried",
    "dizziness.swf": "Surprised",
    "fear.swf": "Scared",
    "hit_mouth.swf": "Surprised",
    "serious.swf": "Focused",
    "cmd_emotion/happy.swf": "Happy",
    "cmd_emotion/cry.swf": "Sad",
    "cmd_emotion/angry.swf": "Angry",
    "cmd_emotion/sad.swf": "Sad",
    "cmd_emotion/serious.swf": "Focused",
    "cmd_emotion/grim.swf": "Frustrated",
    "cmd_emotion/fear.swf": "Scared",
    "cmd_emotion/shy.swf": "Glee",
}

SENTIMENT_MAP = {
    "hai_pa.swf": "Scared", "hai_xiu.swf": "Glee", "wei_qu.swf": "Worried",
    "ke_lian.swf": "Sad", "kai_xin.swf": "Happy", "nan_guo.swf": "Sad",
    "zhu_fu.swf": "Glee", "sheng_qi.swf": "Angry", "jing_ya.swf": "Surprised",
    "ji_du.swf": "Suspicious", "jing_ti.swf": "Suspicious", "an_xin.swf": "Normal",
    "fang_song.swf": "Squint", "cong_bai.swf": "Awe", "si_nian.swf": "Awe",
    "qi_dai.swf": "Awe", "mi_mang.swf": "Skeptic", "hun_shui.swf": "Sleepy",
    "de_yi.swf": "Glee", "fan_zao.swf": "Annoyed", "jiao_lv.swf": "Worried",
    "leng_ku.swf": "Unimpressed", "tong_ku.swf": "Sad", "yan_su.swf": "Focused",
    "zeng_hen.swf": "Furious",
}


def write_preview(path, expr):
    ex = EXPRESSIONS[expr]
    left = apply_preset(ex["left"], True)
    right = apply_preset(ex["right"], False)
    im = Image.new("RGB", (256, 256), (0, 0, 0))
    dr = ImageDraw.Draw(im)
    s = 2.0
    oy = (256 - OH * s) / 2.0
    for cfg, cx in ((left, LEFT_CX), (right, RIGHT_CX)):
        poly = eye_polygon(cfg, cx, EYE_CY)
        dr.polygon([(x * s, oy + y * s) for x, y in poly], fill=EYE_RGB)
    im.save(path)


def main():
    plugin_dir = os.path.dirname(HERE)
    out_dir = os.path.join(plugin_dir, "files-oled")
    sticker_dir = os.path.join(plugin_dir, "stickers-oled")
    os.makedirs(out_dir, exist_ok=True)
    os.makedirs(sticker_dir, exist_ok=True)

    cache = {}

    def swf_for(expr, animated):
        key = (expr, animated)
        if key in cache:
            return cache[key]
        lr, rr = expr_rects(expr)
        open_rects = lr + rr
        bars = blink_bars(lr, rr)
        if animated:
            frames = []
            n = 48
            for i in range(n):
                t = 2.0 * math.pi * i / n
                dx = int(round(math.sin(t) * 4.2))
                dy = int(round(math.sin(2.0 * t) * 1.6))
                if i in (30, 31):
                    frames.append(shift_rects(bars, dx, dy))
                else:
                    frames.append(shift_rects(open_rects, dx, dy))
        else:
            frames = [open_rects] * 10 + [bars, bars] + [open_rects] * 8
        data = build_swf(frames, fps=12)
        cache[key] = data
        return data

    outputs = dict(ROOT_MAP)
    for fn, expr in SENTIMENT_MAP.items():
        outputs["sentiment/" + fn] = expr

    total = 0
    max_size = 0
    for target, expr in outputs.items():
        animated = target in ("idle.swf", "recognize.swf")
        data = swf_for(expr, animated)
        path = os.path.join(out_dir, target)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data)
        total += len(data)
        max_size = max(max_size, len(data))
    print("oled strip swf files", len(outputs), "bytes", total, "max", max_size)

    for expr in sorted(EXPRESSIONS.keys()):
        write_preview(os.path.join(sticker_dir, expr.lower() + ".png"), expr)
    print("oled previews", len(EXPRESSIONS))


if __name__ == "__main__":
    main()
