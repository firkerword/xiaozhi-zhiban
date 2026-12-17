#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Generate vector OLED geometric-eye SWF pack from esp32-sh1106-oled-emojis-web.

Ports the 128x64 SH1106 EyeDrawer + 18 FaceExpression presets from
lsa709680-source/esp32-sh1106-oled-emojis-web (MIT) and emits smooth SWF
vector shapes (one polygon shape per eye, animated via placement matrices).
Black background, white eyes, gentle breathing/look, periodic blink.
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
SCALE = 7.0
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


def _arc(pts, cx, cy, r, a0, a1, steps=12, include_start=False):
    for i in range(0 if include_start else 1, steps + 1):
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
        _arc(pts, TLx, TLy, rt, math.pi, 3 * math.pi / 2, include_start=False)
        pts.pop()  # last arc point equals start point
    out = []
    for p in pts:
        if not out or abs(p[0] - out[-1][0]) > 1e-6 or abs(p[1] - out[-1][1]) > 1e-6:
            out.append(p)
    if len(out) > 1 and abs(out[0][0] - out[-1][0]) < 1e-6 and abs(out[0][1] - out[-1][1]) < 1e-6:
        out.pop()
    return out


def shape_local_points(poly, cx, cy):
    pts = []
    for x, y in poly:
        dx = int(round((x - cx) * SCALE * 20))
        dy = int(round((y - cy) * SCALE * 20))
        if not pts or (pts[-1][0] != dx or pts[-1][1] != dy):
            pts.append((dx, dy))
    if len(pts) > 1 and pts[0] == pts[-1]:
        pts.pop()
    return pts


def define_polygon_shape(cid, pts, rgb):
    xs = [p[0] for p in pts]
    ys = [p[1] for p in pts]
    out = bytearray()
    out += struct.pack("<H", cid)
    out += G.rect_bits(min(xs), max(xs), min(ys), max(ys), 15)
    out += bytes([1, 0]) + bytes(rgb) + bytes([0, 0x10])
    sw = G.BitWriter()
    for b in (0, 0, 0, 1, 0, 1):
        sw.bit(b)
    sw.ub(5, 15)
    sw.sb(15, pts[0][0])
    sw.sb(15, pts[0][1])
    sw.ub(1, 1)
    edges = []
    n = len(pts)
    for i in range(n):
        x0, y0 = pts[i]
        x1, y1 = pts[(i + 1) % n]
        dx, dy = x1 - x0, y1 - y0
        if dx or dy:
            edges.append((dx, dy))
    maxd = max(max(abs(dx), abs(dy)) for dx, dy in edges)
    eb = max(3, maxd.bit_length() + 1)
    for dx, dy in edges:
        sw.bit(1)
        sw.bit(1)
        sw.ub(4, eb - 2)
        sw.bit(1)
        sw.sb(eb, dx)
        sw.sb(eb, dy)
    for _ in range(6):
        sw.bit(0)
    out += sw.bytes()
    return G.tag(22, bytes(out))


def matrix_full(tx_px, ty_px, sx, sy):
    bw = G.BitWriter()
    if abs(sx - 1.0) < 1e-5 and abs(sy - 1.0) < 1e-5:
        bw.bit(0)
    else:
        bw.bit(1)
        bw.ub(5, 20)
        bw.sb(20, int(round(sx * 65536)))
        bw.sb(20, int(round(sy * 65536)))
    bw.bit(0)
    bw.ub(5, 15)
    bw.sb(15, int(round(tx_px * 20)))
    bw.sb(15, int(round(ty_px * 20)))
    return bw.bytes()


def place_full(char_id, depth, x_px, y_px, sx, sy):
    payload = bytes([0x06]) + struct.pack("<HH", depth, char_id) + matrix_full(x_px, y_px, sx, sy)
    return G.tag(26, payload)


def build_swf(shape_defs, frames, fps=12):
    body = bytearray()
    body += G.tag(69, b"\x10\x00\x00\x00")
    body += G.tag(9, bytes(BG_RGB))
    shape_ids = {}
    for idx, (key, pts) in enumerate(shape_defs, 1):
        shape_ids[key] = idx
        body += define_polygon_shape(idx, pts, EYE_RGB)
    prev_n = 0
    prev_frame = None
    for fr in frames:
        if fr != prev_frame:
            for d in range(1, prev_n + 1):
                body += G.remove_at(d)
            for idx, (key, x, y, sx, sy) in enumerate(fr, 1):
                body += place_full(shape_ids[key], idx, x, y, sx, sy)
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


def eye_centers():
    lx = (LEFT_CX - OW / 2.0) * SCALE + G.W / 2.0
    rx = (RIGHT_CX - OW / 2.0) * SCALE + G.W / 2.0
    cy = (EYE_CY - OH / 2.0) * SCALE + G.H / 2.0
    return lx, rx, cy


def make_animation_frames(expr, configs):
    left_cfg, right_cfg = configs
    lcx, rcx, cy = eye_centers()
    normal = (expr == "Normal")
    n_frames = 48 if normal else 24
    blink_at = {30: 0.45, 31: 1.0, 32: 0.45} if normal else {18: 0.45, 19: 1.0, 20: 0.45}
    frames = []
    for i in range(n_frames):
        t = 2.0 * math.pi * i / n_frames
        sy_b = 1.0 + 0.028 * math.sin(t * 2.0)
        sx_b = 1.0 + 0.012 * math.sin(t + 0.7)
        b = blink_at.get(i, 0.0)
        lx_off = 2.2 * math.sin(t) if normal else 0.0
        ly_off = 0.7 * math.sin(t * 2.0) if normal else 0.0
        fr = []
        for key, cx, cfg in (("L", lcx, left_cfg), ("R", rcx, right_cfg)):
            target = min(1.0, 2.0 / max(1.0, float(cfg["Height"])))
            sy = sy_b * (1.0 - b * (1.0 - target))
            sx = sx_b
            fr.append((key, round(cx + lx_off * SCALE, 3), round(cy + ly_off * SCALE, 3),
                       round(sx, 4), round(sy, 4)))
        frames.append(fr)
    return frames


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

    def build_for_expr(expr):
        if expr in cache:
            return cache[expr]
        ex = EXPRESSIONS[expr]
        left = apply_preset(ex["left"], True)
        right = apply_preset(ex["right"], False)
        lpoly = eye_polygon(left, LEFT_CX, EYE_CY)
        rpoly = eye_polygon(right, RIGHT_CX, EYE_CY)
        lpts = shape_local_points(lpoly, LEFT_CX, EYE_CY)
        rpts = shape_local_points(rpoly, RIGHT_CX, EYE_CY)
        shape_defs = [("L", lpts), ("R", rpts)]
        frames = make_animation_frames(expr, (left, right))
        data = build_swf(shape_defs, frames, fps=12)
        cache[expr] = data
        return data

    outputs = dict(ROOT_MAP)
    for fn, expr in SENTIMENT_MAP.items():
        outputs["sentiment/" + fn] = expr

    total = 0
    for target, expr in outputs.items():
        data = build_for_expr(expr)
        path = os.path.join(out_dir, target)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data)
        total += len(data)
    print("oled vector swf files", len(outputs), "bytes", total)

    for expr in sorted(EXPRESSIONS.keys()):
        write_preview(os.path.join(sticker_dir, expr.lower() + ".png"), expr)
    print("oled previews", len(EXPRESSIONS))


if __name__ == "__main__":
    main()
