#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Generate OLED geometric eyes SWF pack from esp32-sh1106-oled-emojis-web.

Faithfully ports the 128x64 SH1106 EyeDrawer + 18 FaceExpression presets from
lsa709680-source/esp32-sh1106-oled-emojis-web (MIT). Each OLED pixel is scaled
to a 6x6 block on the 800x480 screen, black background with white eyes.
"""
import os
import struct
import sys
import zlib

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gen_karen as G  # noqa: E402
from oled_presets import EXPRESSIONS, PRESETS  # noqa: E402

OW, OH = 128, 64
CELL = 6
X0 = (G.W - OW * CELL) // 2
Y0 = (G.H - OH * CELL) // 2
EYE_RGB = (235, 250, 255)
BG_RGB = (0, 0, 0)
LEFT_CX, RIGHT_CX, EYE_CY = 40, 88, 32


class Canvas:
    def __init__(self):
        self.px = [[0] * OH for _ in range(OW)]

    def set(self, x, y, v):
        if 0 <= x < OW and 0 <= y < OH:
            self.px[x][y] = v

    def hline(self, x, y, w, v=1):
        if w <= 0 or y < 0 or y >= OH:
            return
        for i in range(w):
            self.set(x + i, y, v)

    def box(self, x, y, w, h, v=1):
        if w <= 0 or h <= 0:
            return
        for yy in range(y, y + h):
            for xx in range(x, x + w):
                self.set(xx, yy, v)

    def triangle(self, x0, y0, x1, y1, x2, y2, v):
        minx = max(0, int(min(x0, x1, x2)))
        maxx = min(OW - 1, int(max(x0, x1, x2)))
        miny = max(0, int(min(y0, y1, y2)))
        maxy = min(OH - 1, int(max(y0, y1, y2)))

        def edge(ax, ay, bx, by, px, py):
            return (bx - ax) * (py - ay) - (by - ay) * (px - ax)

        area = edge(x0, y0, x1, y1, x2, y2)
        if area == 0:
            return
        for yy in range(miny, maxy + 1):
            for xx in range(minx, maxx + 1):
                px, py = xx + 0.5, yy + 0.5
                w0 = edge(x0, y0, x1, y1, px, py)
                w1 = edge(x1, y1, x2, y2, px, py)
                w2 = edge(x2, y2, x0, y0, px, py)
                if (area > 0 and w0 >= 0 and w1 >= 0 and w2 >= 0) or \
                   (area < 0 and w0 <= 0 and w1 <= 0 and w2 <= 0):
                    self.px[xx][yy] = v


def fill_rect(c, x0, y0, x1, y1, color):
    l = min(x0, x1)
    r = max(x0, x1)
    t = min(y0, y1)
    b = max(y0, y1)
    c.box(l, t, r - l, b - t, color)


def fill_rect_triangle(c, x0, y0, x1, y1, color):
    c.triangle(x0, y0, x1, y1, x1, y0, color)


def fill_ellipse_corner(c, corner, x0, y0, rx, ry, color):
    if rx < 2 or ry < 2:
        return
    rx2 = rx * rx
    ry2 = ry * ry
    fx2 = 4 * rx2
    fy2 = 4 * ry2
    if corner == "T_R":
        x, y = 0, ry
        s = 2 * ry2 + rx2 * (1 - 2 * ry)
        while ry2 * x <= rx2 * y and x < 512:
            c.hline(x0, y0 - y, x, color)
            if s >= 0:
                s += fx2 * (1 - y)
                y -= 1
            s += ry2 * ((4 * x) + 6)
            x += 1
        x, y = rx, 0
        s = 2 * rx2 + ry2 * (1 - 2 * rx)
        while rx2 * y <= ry2 * x and y < 512:
            c.hline(x0, y0 - y, x, color)
            if s >= 0:
                s += fy2 * (1 - x)
                x -= 1
            s += rx2 * ((4 * y) + 6)
            y += 1
    elif corner == "B_R":
        x, y = 0, ry
        s = 2 * ry2 + rx2 * (1 - 2 * ry)
        while ry2 * x <= rx2 * y and x < 512:
            c.hline(x0, y0 + y - 1, x, color)
            if s >= 0:
                s += fx2 * (1 - y)
                y -= 1
            s += ry2 * ((4 * x) + 6)
            x += 1
        x, y = rx, 0
        s = 2 * rx2 + ry2 * (1 - 2 * rx)
        while rx2 * y <= ry2 * x and y < 512:
            c.hline(x0, y0 + y - 1, x, color)
            if s >= 0:
                s += fy2 * (1 - x)
                x -= 1
            s += rx2 * ((4 * y) + 6)
            y += 1
    elif corner == "T_L":
        x, y = 0, ry
        s = 2 * ry2 + rx2 * (1 - 2 * ry)
        while ry2 * x <= rx2 * y and x < 512:
            c.hline(x0 - x, y0 - y, x, color)
            if s >= 0:
                s += fx2 * (1 - y)
                y -= 1
            s += ry2 * ((4 * x) + 6)
            x += 1
        x, y = rx, 0
        s = 2 * rx2 + ry2 * (1 - 2 * rx)
        while rx2 * y <= ry2 * x and y < 512:
            c.hline(x0 - x, y0 - y, x, color)
            if s >= 0:
                s += fy2 * (1 - x)
                x -= 1
            s += rx2 * ((4 * y) + 6)
            y += 1
    elif corner == "B_L":
        x, y = 0, ry
        s = 2 * ry2 + rx2 * (1 - 2 * ry)
        while ry2 * x <= rx2 * y and x < 512:
            c.hline(x0 - x, y0 + y - 1, x, color)
            if s >= 0:
                s += fx2 * (1 - y)
                y -= 1
            s += ry2 * ((4 * x) + 6)
            x += 1
        x, y = rx, 0
        s = 2 * rx2 + ry2 * (1 - 2 * rx)
        while rx2 * y <= ry2 * x and y < 512:
            c.hline(x0 - x, y0 + y, x, color)
            if s >= 0:
                s += fy2 * (1 - x)
                x -= 1
            s += rx2 * ((4 * y) + 6)
            y += 1


def draw_eye(c, cx, cy, cfg):
    cfg = dict(cfg)
    delta_y_top = int(cfg["Height"] * cfg["Slope_Top"] / 2.0)
    delta_y_bottom = int(cfg["Height"] * cfg["Slope_Bottom"] / 2.0)
    total_h = cfg["Height"] + delta_y_top - delta_y_bottom
    if cfg["Radius_Bottom"] > 0 and cfg["Radius_Top"] > 0 and \
       total_h - 1 < cfg["Radius_Bottom"] + cfg["Radius_Top"]:
        rt = int(cfg["Radius_Top"] * (total_h - 1) / (cfg["Radius_Bottom"] + cfg["Radius_Top"]))
        rb = int(cfg["Radius_Bottom"] * (total_h - 1) / (cfg["Radius_Bottom"] + cfg["Radius_Top"]))
        cfg["Radius_Top"] = rt
        cfg["Radius_Bottom"] = rb

    w2 = int(cfg["Width"] / 2)
    h2 = int(cfg["Height"] / 2)
    ox, oy = cfg["OffsetX"], cfg["OffsetY"]
    rt, rb = cfg["Radius_Top"], cfg["Radius_Bottom"]
    TLc_y = int(cy + oy - h2 + rt - delta_y_top)
    TLc_x = int(cx + ox - w2 + rt)
    TRc_y = int(cy + oy - h2 + rt + delta_y_top)
    TRc_x = int(cx + ox + w2 - rt)
    BLc_y = int(cy + oy + h2 - rb - delta_y_bottom)
    BLc_x = int(cx + ox - w2 + rb)
    BRc_y = int(cy + oy + h2 - rb + delta_y_bottom)
    BRc_x = int(cx + ox + w2 - rb)

    min_c_x = min(TLc_x, BLc_x)
    max_c_x = max(TRc_x, BRc_x)
    min_c_y = min(TLc_y, TRc_y)
    max_c_y = max(BLc_y, BRc_y)

    fill_rect(c, min_c_x, min_c_y, max_c_x, max_c_y, 1)
    fill_rect(c, TRc_x, TRc_y, BRc_x + rb, BRc_y, 1)
    fill_rect(c, TLc_x - rt, TLc_y, BLc_x, BLc_y, 1)
    fill_rect(c, TLc_x, TLc_y - rt, TRc_x, TRc_y, 1)
    fill_rect(c, BLc_x, BLc_y, BRc_x, BRc_y + rb, 1)

    if cfg["Slope_Top"] > 0:
        fill_rect_triangle(c, TLc_x, TLc_y - rt, TRc_x, TRc_y - rt, 0)
        fill_rect_triangle(c, TRc_x, TRc_y - rt, TLc_x, TLc_y - rt, 1)
    elif cfg["Slope_Top"] < 0:
        fill_rect_triangle(c, TRc_x, TRc_y - rt, TLc_x, TLc_y - rt, 0)
        fill_rect_triangle(c, TLc_x, TLc_y - rt, TRc_x, TRc_y - rt, 1)

    if cfg["Slope_Bottom"] > 0:
        fill_rect_triangle(c, BRc_x + rb, BRc_y + rb, BLc_x - rb, BLc_y + rb, 0)
        fill_rect_triangle(c, BLc_x - rb, BLc_y + rb, BRc_x + rb, BRc_y + rb, 1)
    elif cfg["Slope_Bottom"] < 0:
        fill_rect_triangle(c, BLc_x - rb, BLc_y + rb, BRc_x + rb, BRc_y + rb, 0)
        fill_rect_triangle(c, BRc_x + rb, BRc_y + rb, BLc_x - rb, BLc_y + rb, 1)

    if rt > 0:
        fill_ellipse_corner(c, "T_L", TLc_x, TLc_y, rt, rt, 1)
        fill_ellipse_corner(c, "T_R", TRc_x, TRc_y, rt, rt, 1)
    if rb > 0:
        fill_ellipse_corner(c, "B_L", BLc_x, BLc_y, rb, rb, 1)
        fill_ellipse_corner(c, "B_R", BRc_x, BRc_y, rb, rb, 1)


def apply_preset(preset, mirrored):
    c = dict(PRESETS[preset])
    c["OffsetX"] = -c["OffsetX"] if mirrored else c["OffsetX"]
    c["OffsetY"] = -c["OffsetY"]
    c["Slope_Top"] = c["Slope_Top"] if mirrored else -c["Slope_Top"]
    c["Slope_Bottom"] = c["Slope_Bottom"] if mirrored else -c["Slope_Bottom"]
    return c


def blink_cfg(cfg, t):
    out = dict(cfg)
    out["Height"] = int((2 - cfg["Height"]) * t + cfg["Height"])
    out["Slope_Top"] = cfg["Slope_Top"] * (1.0 - t)
    out["Slope_Bottom"] = cfg["Slope_Bottom"] * (1.0 - t)
    for k in ("Radius_Top", "Radius_Bottom", "Inverse_Radius_Top", "Inverse_Radius_Bottom"):
        out[k] = int(cfg[k] * (1.0 - t))
    return out


def render_canvas(expr, blink_t=None):
    ex = EXPRESSIONS[expr]
    left = apply_preset(ex["left"], True)
    right = apply_preset(ex["right"], False)
    if blink_t is not None:
        left = blink_cfg(left, blink_t)
        right = blink_cfg(right, blink_t)
    c = Canvas()
    draw_eye(c, LEFT_CX, EYE_CY, left)
    draw_eye(c, RIGHT_CX, EYE_CY, right)
    return c


def canvas_to_rects(c):
    rects = []
    for y in range(OH):
        x = 0
        while x < OW:
            if c.px[x][y]:
                sx = x
                while x < OW and c.px[x][y]:
                    x += 1
                rects.append((X0 + sx * CELL, Y0 + y * CELL, (x - sx) * CELL, CELL))
            else:
                x += 1
    return rects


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
    eb = max(2, max(w, h).bit_length() + 1)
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
    body = bytearray()
    body += G.tag(69, b"\x10\x00\x00\x00")
    body += G.tag(9, bytes(BG_RGB))
    shape_ids = {}
    next_id = 1
    prev_n = 0
    prev_rects = None
    for rects in frames:
        if rects != prev_rects:
            for d in range(1, prev_n + 1):
                body += G.remove_at(d)
            for (x, y, w, h) in rects:
                key = (w, h)
                if key not in shape_ids:
                    cid = next_id
                    next_id += 1
                    shape_ids[key] = cid
                    body += define_rect_shape(cid, w, h, EYE_RGB)
            for idx, (x, y, w, h) in enumerate(rects, 1):
                body += G.place_at(shape_ids[(w, h)], idx, x, y)
            prev_n = len(rects)
            prev_rects = rects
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


def write_preview_png(path, canvas):
    im = Image.new("RGB", (256, 256), (0, 0, 0))
    px = im.load()
    scale = 2
    oy = (256 - OH * scale) // 2
    for y in range(OH):
        for x in range(OW):
            if canvas.px[x][y]:
                for dy in range(scale):
                    for dx in range(scale):
                        px[x * scale + dx, oy + y * scale + dy] = EYE_RGB
    im.save(path)


def main():
    plugin_dir = os.path.dirname(HERE)
    out_dir = os.path.join(plugin_dir, "files-oled")
    sticker_dir = os.path.join(plugin_dir, "stickers-oled")
    os.makedirs(out_dir, exist_ok=True)
    os.makedirs(sticker_dir, exist_ok=True)

    cache = {}

    def frames_for(expr):
        if expr not in cache:
            base = canvas_to_rects(render_canvas(expr, None))
            half = canvas_to_rects(render_canvas(expr, 0.5))
            closed = canvas_to_rects(render_canvas(expr, 1.0))
            cache[expr] = [base] * 12 + [half, closed, half, base, base]
        return cache[expr]

    outputs = dict(ROOT_MAP)
    for fn, expr in SENTIMENT_MAP.items():
        outputs["sentiment/" + fn] = expr

    total = 0
    for target, expr in outputs.items():
        data = build_swf(frames_for(expr), fps=12)
        path = os.path.join(out_dir, target)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data)
        total += len(data)
    print("oled swf files", len(outputs), "bytes", total)

    for expr in sorted(EXPRESSIONS.keys()):
        write_preview_png(os.path.join(sticker_dir, expr.lower() + ".png"), render_canvas(expr, None))
    print("oled previews", len(EXPRESSIONS))


if __name__ == "__main__":
    main()
