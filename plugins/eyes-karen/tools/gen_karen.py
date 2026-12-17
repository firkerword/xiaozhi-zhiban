#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成“凯伦风”像素电脑脸 SWF 风格包（800x480）与 PNG 表情包。

设计：
- 仅保留眼睛表情，去掉嘴巴；9x10 像素眼 PX=14（单眼 158x176，再缩小一档并居中）左右完全对称
- 瞳孔与白色高光放大（lively_pattern），眼神更有神、不呆板；聆听时瞳孔左右移动
- 青色像素大眼 + 白色高光 + 深色瞳孔；表情主要通过眼型、眉毛、腮红、汗滴、眼泪、星星表达
- 表情命名与眼型参考 esp32-sh1106-oled-emojis-web 的 18 种情绪
  （normal / angry / glee / happy / sad / worried / focused / annoyed /
    surprised / skeptic / frustrated / unimpressed / sleepy / suspicious /
    squint / furious / scared / awe），重绘为凯伦像素风
- 每个像素块定义为一个单矩形 DefineShape，用 PlaceObject2 矩阵平移到目标位置
  （避开设备 Swfdec/MMM 播放器对单 shape 多路径的兼容问题）
- 支持待机眨眼、聆听左右看、睡眠 Zzz、18 种情绪表情，以及触摸/重力感应表情
"""
import os
import struct
import sys
import zlib

W, H = 800, 480
BG = (8, 31, 44)
PX = 14
GAP = 4

COLORS = {
    '#': (1, (0, 229, 255)),     # 青色主像素
    '*': (2, (235, 250, 255)),   # 白色高光
    'p': (3, (255, 105, 150)),   # 粉色（眉毛/腮红/眼泪/汗滴/星星）
    'd': (4, (0, 120, 150)),     # 暗青（辅助）
    'o': None,                    # 瞳孔留空（露出背景）
}

EYE_W, EYE_H = 9, 10
EYE_GRID_W = EYE_W * PX + (EYE_W - 1) * GAP   # 158
EYE_GRID_H = EYE_H * PX + (EYE_H - 1) * GAP   # 176
LEFT_X = 190
RIGHT_X = 452
EYE_Y = 124

OPEN = [
    "...###...",
    "..#####..",
    ".#######.",
    "#########",
    "###*oo###",
    "####oo###",
    "#########",
    ".#######.",
    "..#####..",
    "...###...",
]
BLINK_HALF = [
    ".........",
    ".........",
    ".........",
    "...###...",
    "..#####..",
    ".#######.",
    "###*oo###",
    "####oo###",
    "..#####..",
    "...###...",
]
BLINK_CLOSED = [
    ".........",
    ".........",
    ".........",
    ".........",
    ".........",
    "#########",
    ".........",
    ".........",
    ".........",
    ".........",
]
HAPPY_EYES = [
    ".........",
    ".........",
    ".........",
    "...###...",
    "..#####..",
    ".##...##.",
    "##.....##",
    "#.......#",
    ".........",
    ".........",
]
GLEE_EYES = [
    ".........",
    ".........",
    "..#####..",
    ".##...##.",
    "##.....##",
    "#.......#",
    ".........",
    ".........",
    ".........",
    ".........",
]
ANGRY_L = [
    ".........",
    "##.......",
    "####.....",
    "######...",
    "#########",
    "###*oo###",
    "####oo###",
    "#########",
    ".#######.",
    "..#####..",
]
ANGRY_R = [
    ".........",
    ".......##",
    ".....####",
    "...######",
    "#########",
    "###*oo###",
    "####oo###",
    "#########",
    ".#######.",
    "..#####..",
]
FRUSTRATED_L = [
    ".........",
    ".##......",
    "####.....",
    "#######..",
    "#########",
    "###*oo###",
    "####oo###",
    "#########",
    ".#######.",
    "..#####..",
]
FRUSTRATED_R = [
    ".........",
    "......##.",
    ".....####",
    "..#######",
    "#########",
    "###*oo###",
    "####oo###",
    "#########",
    ".#######.",
    "..#####..",
]
FURIOUS_L = [
    "##.......",
    "####.....",
    "######...",
    "#########",
    "###*oo###",
    "####oo###",
    "#########",
    ".#######.",
    "..#####..",
    "...###...",
]
FURIOUS_R = [
    ".......##",
    ".....####",
    "...######",
    "#########",
    "###*oo###",
    "####oo###",
    "#########",
    ".#######.",
    "..#####..",
    "...###...",
]
SAD_L = [
    ".........",
    ".....##..",
    "...####..",
    "..#####..",
    ".#######.",
    "###*oo###",
    "####oo###",
    "#########",
    ".#######.",
    "..#####..",
]
SAD_R = [
    ".........",
    "..##.....",
    "..####...",
    "..#####..",
    ".#######.",
    "###*oo###",
    "####oo###",
    "#########",
    ".#######.",
    "..#####..",
]
SCARED_L = [
    ".....##..",
    "...#####.",
    ".#######.",
    "#########",
    "###*oo###",
    "####oo###",
    "#########",
    ".#######.",
    "..#####..",
    "...###...",
]
SCARED_R = [
    "..##.....",
    ".#####...",
    ".#######.",
    "#########",
    "###*oo###",
    "####oo###",
    "#########",
    ".#######.",
    "..#####..",
    "...###...",
]
WORRIED_SMALL = [
    ".........",
    ".........",
    "..#####..",
    ".#######.",
    "###*oo###",
    "####oo###",
    "#########",
    ".#######.",
    "..#####..",
    ".........",
]
FOCUSED_EYES = [
    ".........",
    ".........",
    ".........",
    ".#######.",
    "#########",
    "###*oo###",
    "####oo###",
    "#########",
    ".#######.",
    ".........",
]
ANNOYED_L = [
    ".........",
    ".........",
    ".........",
    "#########",
    "###*oo###",
    "#########",
    ".........",
    ".........",
    ".........",
    ".........",
]
ANNOYED_R = [
    ".........",
    ".........",
    ".........",
    "..#####..",
    ".###oo##.",
    "..#####..",
    ".........",
    ".........",
    ".........",
    ".........",
]
SURPRISED_EYES = [
    "...###...",
    "..#####..",
    ".#######.",
    "#########",
    "##**oo###",
    "##*ooo###",
    "#########",
    ".#######.",
    "..#####..",
    "...###...",
]
SKEPTIC_SMALL = [
    ".........",
    ".........",
    ".........",
    "..#####..",
    ".#######.",
    "###*oo###",
    "####oo###",
    ".#######.",
    "..#####..",
    ".........",
]
UNIMPRESSED_L = [
    ".........",
    ".........",
    ".........",
    "#########",
    "###*oo###",
    ".###oo###",
    "..#####..",
    ".........",
    ".........",
    ".........",
]
UNIMPRESSED_R = [
    ".........",
    ".........",
    "..#####..",
    ".#######.",
    "###*oo###",
    "####oo###",
    "#########",
    ".#######.",
    "..#####..",
    ".........",
]
SLEEPY_L = [
    ".........",
    ".........",
    ".........",
    ".........",
    "..#####..",
    ".#######.",
    "###*oo###",
    "####oo###",
    ".#######.",
    ".........",
]
SLEEPY_R = [
    ".........",
    ".........",
    ".........",
    "..#####..",
    ".#######.",
    "###*oo###",
    "####oo###",
    "#########",
    ".#######.",
    ".........",
]
SUSPICIOUS_L = [
    ".........",
    ".........",
    "..#####..",
    ".#######.",
    "###*oo###",
    "####oo###",
    "#########",
    ".#######.",
    "..#####..",
    ".........",
]
SUSPICIOUS_R = [
    ".........",
    ".........",
    ".........",
    "#########",
    "###*oo###",
    "#########",
    ".........",
    ".........",
    ".........",
    ".........",
]
SQUINT_SMALL = [
    ".........",
    ".........",
    ".........",
    "...###...",
    "..#####..",
    ".##*oo##.",
    "..#####..",
    "...###...",
    ".........",
    ".........",
]
DIZZY_EYES_A = [
    "..#####..",
    ".#.....#.",
    "#..###..#",
    "#.#...#.#",
    "#.#...#.#",
    "#..#.#..#",
    ".#.....#.",
    "..#####..",
    ".........",
    ".........",
]
DIZZY_EYES_B = [
    "..#####..",
    ".#.....#.",
    "#..###..#",
    "#...#...#",
    "#..#.#..#",
    "#.#...#.#",
    ".#.....#.",
    "..#####..",
    ".........",
    ".........",
]


class BitWriter:
    def __init__(self):
        self.bits = []

    def bit(self, v):
        self.bits.append(1 if v else 0)

    def ub(self, n, v):
        for i in range(n - 1, -1, -1):
            self.bit((v >> i) & 1)

    def sb(self, n, v):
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
    bw.sb(nbits, int(xmin))
    bw.sb(nbits, int(xmax))
    bw.sb(nbits, int(ymin))
    bw.sb(nbits, int(ymax))
    return bw.bytes()


def tag(code, payload=b""):
    n = len(payload)
    if n < 0x3f:
        head = struct.pack("<H", (code << 6) | n)
    else:
        head = struct.pack("<HI", (code << 6) | 0x3f, n)
    return head + payload


def define_block_shape(cid, rgb):
    out = bytearray()
    out += struct.pack("<H", cid)
    out += rect_bits(0, PX * 20, 0, PX * 20)
    out += bytes([1, 0]) + bytes(rgb) + bytes([0, 0x10])
    sw = BitWriter()
    for b in (0, 0, 0, 1, 0, 1):
        sw.bit(b)
    sw.ub(5, 15)
    sw.sb(15, 0)
    sw.sb(15, 0)
    sw.ub(1, 1)
    eb = 12
    for ex, ey in ((PX * 20, 0), (0, PX * 20), (-PX * 20, 0), (0, -PX * 20)):
        sw.bit(1); sw.bit(1); sw.ub(4, eb - 2); sw.bit(1)
        sw.sb(eb, ex)
        sw.sb(eb, ey)
    for _ in range(6):
        sw.bit(0)
    out += sw.bytes()
    return tag(22, bytes(out))


def matrix_translate(x_px, y_px):
    bw = BitWriter()
    bw.bit(0)
    bw.bit(0)
    bw.ub(5, 15)
    bw.sb(15, int(round(x_px * 20)))
    bw.sb(15, int(round(y_px * 20)))
    return bw.bytes()


def place_at(char_id, depth, x_px, y_px):
    payload = bytes([0x06]) + struct.pack("<HH", depth, char_id) + matrix_translate(x_px, y_px)
    return tag(26, payload)


def remove_at(depth):
    return tag(28, struct.pack("<H", depth))


def show_frame():
    return tag(1, b"")


def pattern_cells(pattern, x0, y0):
    cells = []
    for r, row in enumerate(pattern):
        for c, ch in enumerate(row):
            info = COLORS.get(ch)
            if not info:
                continue
            cid, _ = info
            cells.append((x0 + c * (PX + GAP), y0 + r * (PX + GAP), cid))
    return cells


_LIVELY_CACHE = {}


def lively_pattern(pat):
    """放大高光与瞳孔，让像素眼更有神、不呆板。"""
    key = tuple(pat)
    cached = _LIVELY_CACHE.get(key)
    if cached is not None:
        return cached
    p = list(pat)
    for i, row in enumerate(p):
        if "oo" not in row:
            continue
        if row == "###*oo###":
            p[i] = "##**oo###"
        elif row == "####oo###":
            p[i] = "##*ooo###"
        elif row == ".##*oo##.":
            p[i] = ".#**oo##."
        elif "*" not in row and "###oo" in row:
            p[i] = row.replace("###oo", "##*oo", 1)
    last = -1
    for i, row in enumerate(p):
        if "oo" in row:
            last = i
    if last >= 0 and last + 1 < len(p) and p[last + 1] == "#########":
        p[last + 1] = "###ooo###"
    _LIVELY_CACHE[key] = p
    return p


def eyes_cells(left_pat, right_pat=None, y=EYE_Y):
    if right_pat is None:
        right_pat = left_pat
    lp = lively_pattern(left_pat)
    rp = lively_pattern(right_pat)
    return pattern_cells(lp, LEFT_X, y) + pattern_cells(rp, RIGHT_X, y)


def extras_cells(extras):
    cells = []
    for pat, x0, y0 in extras:
        cells += pattern_cells(pat, x0, y0)
    return cells


def cells_for_face(face):
    cells = []
    lp = face.get('left', face.get('eyes', OPEN))
    rp = face.get('right', lp)
    cells += eyes_cells(lp, rp, face.get('eye_y', EYE_Y))
    if face.get('extras'):
        cells += extras_cells(face['extras'])
    return cells


def build_swf(frames_cells, fps=12):
    body = bytearray()
    body += tag(69, b"\x10\x00\x00\x00")
    body += tag(9, bytes(BG))
    for info in COLORS.values():
        if info is None:
            continue
        cid, rgb = info
        body += define_block_shape(cid, rgb)

    prev_n = 0
    prev_cells = None
    for cells in frames_cells:
        if cells != prev_cells:
            for d in range(1, prev_n + 1):
                body += remove_at(d)
            for idx, (x, y, cid) in enumerate(cells, 1):
                body += place_at(cid, idx, x, y)
            prev_n = len(cells)
            prev_cells = cells
        body += show_frame()
    body += tag(0, b"")

    rect = rect_bits(0, W * 20, 0, H * 20)
    tail = struct.pack("<H", int(fps * 256)) + struct.pack("<H", len(frames_cells))
    total = 8 + len(rect) + len(tail) + len(body)
    return b"FWS\x08" + struct.pack("<I", total) + rect + tail + bytes(body)


def blink_timeline(face, open_frames=12):
    base = cells_for_face(face)
    frames = [base] * open_frames
    half = dict(face)
    half['left'] = BLINK_HALF
    half['right'] = BLINK_HALF
    closed = dict(face)
    closed['left'] = BLINK_CLOSED
    closed['right'] = BLINK_CLOSED
    frames += [cells_for_face(half), cells_for_face(closed), cells_for_face(half), base, base]
    return frames


def make_listening_frames():
    look_left = list(lively_pattern(OPEN))
    look_left[4] = "#**oo####"
    look_left[5] = "#*ooo####"
    look_left[6] = "##ooo####"
    look_right = list(lively_pattern(OPEN))
    look_right[4] = "###**oo##"
    look_right[5] = "###*ooo##"
    look_right[6] = "####ooo##"
    base = {'eyes': OPEN}
    left = {'eyes': look_left}
    right = {'eyes': look_right}
    frames = []
    seq = [base, left, left, base, right, right, base, base]
    for i, f in enumerate(seq):
        cells = cells_for_face(f)
        # 粉色像素声波条（左侧 3 格，右侧 2 格上下跳动）
        cells += [(112, 182 + k * (PX + GAP), 3) for k in range(3)]
        off = 0 if i % 2 == 0 else (PX + GAP)
        cells += [(668, 196 + off + k * (PX + GAP), 3) for k in range(2)]
        frames.append(cells)
        for _ in range(2):
            frames.append(cells)
    half = {'left': BLINK_HALF, 'right': BLINK_HALF}
    closed = {'left': BLINK_CLOSED, 'right': BLINK_CLOSED}
    frames += [cells_for_face(half), cells_for_face(closed), cells_for_face(half), cells_for_face(base)]
    return frames


def make_sleep_frames():
    z_big = ["####", "..#.", ".#..", "####"]
    z_small = ["###", ".#.", "###"]
    face = {'left': SLEEPY_L, 'right': SLEEPY_R,
            'extras': [(z_big, 708, 30), (z_small, 728, 82)]}
    face2 = {'left': SLEEPY_L, 'right': SLEEPY_R,
             'extras': [(z_big, 716, 22), (z_small, 730, 92)]}
    return [cells_for_face(face if i % 2 == 0 else face2) for i in range(8)]


def make_dizzy_frames():
    star = ["p.p", ".p.", "p.p"]
    frames = []
    for i in range(8):
        eyes = DIZZY_EYES_A if i % 2 == 0 else DIZZY_EYES_B
        face = {'eyes': eyes}
        cells = cells_for_face(face)
        positions = [(24, 128), (710, 128), (710, 236), (24, 236)]
        for k in range(2):
            x, y = positions[(i + k * 2) % 4]
            cells += pattern_cells(star, x, y)
        frames.append(cells)
    return frames


# 公共小装饰（14px 像素格，按缩小后的表情大小排布）
CHEEKS = [(["pp"], 154, 262), (["pp"], 614, 262)]
TEARS = [(["p", "*"], 172, 246), (["p", "*"], 614, 246)]
SWEAT = [(["p", "p"], 624, 152)]
SWEAT2 = [(["p", "p"], 624, 152), (["p", "p"], 648, 230)]
ANGRY_BROWS = [(["ppp", ".pp"], 164, 78), (["ppp", "pp."], 586, 78)]
RAISED_BROWS = [(["###"], 244, 80), (["###"], 506, 80)]
ONE_BROW = [(["ppp"], 506, 80)]
SPARKLE_R = (["*.*", ".*.", "*.*"], 700, 96)
SPARKLE_L = (["*.*", ".*.", "*.*"], 24, 140)

# 18 种情绪表情（仅眼睛，命名参考 esp32-sh1106-oled-emojis-web）
EXPRESSIONS = {
    'normal': {'eyes': OPEN},
    'angry': {'left': ANGRY_L, 'right': ANGRY_R, 'extras': ANGRY_BROWS},
    'glee': {'eyes': GLEE_EYES, 'extras': CHEEKS + [SPARKLE_R]},
    'happy': {'eyes': HAPPY_EYES, 'extras': CHEEKS},
    'sad': {'left': SAD_L, 'right': SAD_R, 'extras': TEARS},
    'worried': {'left': WORRIED_SMALL, 'right': OPEN, 'extras': SWEAT},
    'focused': {'eyes': FOCUSED_EYES},
    'annoyed': {'left': ANNOYED_L, 'right': ANNOYED_R},
    'surprised': {'eyes': SURPRISED_EYES, 'extras': RAISED_BROWS},
    'skeptic': {'left': OPEN, 'right': SKEPTIC_SMALL, 'extras': ONE_BROW},
    'frustrated': {'left': FRUSTRATED_L, 'right': FRUSTRATED_R, 'extras': ANGRY_BROWS},
    'unimpressed': {'left': UNIMPRESSED_L, 'right': UNIMPRESSED_R},
    'sleepy': {'left': SLEEPY_L, 'right': SLEEPY_R},
    'suspicious': {'left': SUSPICIOUS_L, 'right': SUSPICIOUS_R, 'extras': ONE_BROW},
    'squint': {'left': OPEN, 'right': SQUINT_SMALL},
    'furious': {'left': FURIOUS_L, 'right': FURIOUS_R, 'extras': ANGRY_BROWS},
    'scared': {'left': SCARED_L, 'right': SCARED_R, 'extras': SWEAT2},
    'awe': {'eyes': OPEN, 'extras': CHEEKS + [SPARKLE_R, SPARKLE_L]},
}

# 内部衍生表情（不单独出贴纸）
DERIVED = {
    'cry': {'left': SAD_L, 'right': SAD_R, 'extras': TEARS},
    'loving': {'eyes': OPEN, 'extras': CHEEKS + [SPARKLE_R, SPARKLE_L]},
}

# 触摸/重力感应单独动画
TOUCH_EXPRESSIONS = {
    'touch_face_cute': {'eyes': HAPPY_EYES, 'extras': CHEEKS},
    'touch_face_angery': {'left': ANGRY_L, 'right': ANGRY_R, 'extras': ANGRY_BROWS},
    'touch_forehead': {'left': WORRIED_SMALL, 'right': OPEN, 'extras': SWEAT},
    'hit_mouth': {'eyes': SURPRISED_EYES, 'extras': RAISED_BROWS},
    'hit_nose': {'left': OPEN, 'right': SKEPTIC_SMALL},
    'poke_eye_angry': {'left': FURIOUS_L, 'right': FURIOUS_R, 'extras': ANGRY_BROWS},
}


def write_png(path, cells, out_size=256):
    if not cells:
        return
    xs = [c[0] for c in cells] + [c[0] + PX for c in cells]
    ys = [c[1] for c in cells] + [c[1] + PX for c in cells]
    x0, x1, y0, y1 = min(xs), max(xs), min(ys), max(ys)
    bw, bh = x1 - x0, y1 - y0
    pad = 16
    s = min((out_size - pad * 2) / bw, (out_size - pad * 2) / bh)
    canvas = [[(0, 0, 0, 0) for _ in range(out_size)] for _ in range(out_size)]
    color_map = {info[0]: info[1] for info in COLORS.values() if info is not None}
    ox = (out_size - bw * s) / 2
    oy = (out_size - bh * s) / 2
    for (x, y, cid) in cells:
        rgb = color_map[cid]
        px0 = int(ox + (x - x0) * s)
        py0 = int(oy + (y - y0) * s)
        px1 = int(ox + (x + PX - x0) * s)
        py1 = int(oy + (y + PX - y0) * s)
        for yy in range(max(0, py0), min(out_size, py1)):
            for xx in range(max(0, px0), min(out_size, px1)):
                canvas[yy][xx] = (rgb[0], rgb[1], rgb[2], 255)
    raw = bytearray()
    for row in canvas:
        raw.append(0)
        for (r, g, b, a) in row:
            raw += bytes((r, g, b, a))

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", out_size, out_size, 8, 6, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 6))
    png += chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


def main():
    out_dir = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "files")
    files_dir = out_dir
    stickers_dir = os.path.join(os.path.dirname(files_dir), "stickers")
    os.makedirs(files_dir, exist_ok=True)
    os.makedirs(stickers_dir, exist_ok=True)

    all_faces = dict(EXPRESSIONS)
    all_faces.update(DERIVED)
    all_faces.update(TOUCH_EXPRESSIONS)

    outputs = {
        "idle.swf": blink_timeline(EXPRESSIONS['normal'], 14),
        "recognize.swf": make_listening_frames(),
        "sleep.swf": make_sleep_frames(),
    }
    root_map = {
        "happy.swf": "happy",
        "sad.swf": "sad",
        "cry.swf": "cry",
        "angery.swf": "angry",
        "be_cool.swf": "unimpressed",
        "complacent.swf": "glee",
        "Confused.swf": "skeptic",
        "worship.swf": "awe",
        "百科问答形象.swf": "normal",
        "gsensor/dizziness.swf": "__DIZZY__",
        "gsensor/fear.swf": "scared",
        "gsensor/pitiful.swf": "sad",
        "idle/hit_mouth.swf": "hit_mouth",
        "idle/hit_nose.swf": "hit_nose",
        "idle/poke_eye_angry.swf": "poke_eye_angry",
        "idle/touch_face_cute.swf": "touch_face_cute",
        "idle/touch_forehead.swf": "touch_forehead",
        # wiki.so 的 emoj_flash 表使用根目录下的触摸/头晕/受击动画路径，
        # 原厂根目录缺少这些文件；风格包同时提供根目录别名供合并目录挂载使用。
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
            outputs[fname] = blink_timeline(TOUCH_EXPRESSIONS[ex], 8)
        else:
            outputs[fname] = blink_timeline(all_faces[ex], 10)
    cmd_map = {
        "cmd_emotion/happy.swf": "happy",
        "cmd_emotion/cry.swf": "cry",
        "cmd_emotion/angry.swf": "angry",
        "cmd_emotion/sad.swf": "sad",
        "cmd_emotion/serious.swf": "focused",
        "cmd_emotion/grim.swf": "frustrated",
        "cmd_emotion/fear.swf": "scared",
        "cmd_emotion/shy.swf": "happy",
    }
    for fname, ex in cmd_map.items():
        outputs[fname] = blink_timeline(all_faces[ex], 10)
    sentiment_map = {
        "hai_pa.swf": "scared", "hai_xiu.swf": "happy", "wei_qu.swf": "worried",
        "ke_lian.swf": "sad", "kai_xin.swf": "happy", "nan_guo.swf": "sad",
        "zhu_fu.swf": "glee", "sheng_qi.swf": "angry", "jing_ya.swf": "surprised",
        "ji_du.swf": "suspicious", "jing_ti.swf": "suspicious", "an_xin.swf": "normal",
        "fang_song.swf": "squint", "cong_bai.swf": "awe", "si_nian.swf": "loving",
        "qi_dai.swf": "loving", "mi_mang.swf": "skeptic", "hun_shui.swf": "sleepy",
        "de_yi.swf": "glee", "fan_zao.swf": "annoyed",
        "jiao_lv.swf": "worried", "leng_ku.swf": "unimpressed", "tong_ku.swf": "cry",
        "yan_su.swf": "focused", "zeng_hen.swf": "furious",
    }
    for fname, ex in sentiment_map.items():
        outputs[f"sentiment/{fname}"] = blink_timeline(all_faces[ex], 10)

    # 原厂 serious.swf 在根目录也有引用，保持补齐
    outputs["serious.swf"] = blink_timeline(all_faces["focused"], 10)

    total = 0
    for rel, frames in outputs.items():
        path = os.path.join(files_dir, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        data = build_swf(frames, fps=12)
        with open(path, "wb") as f:
            f.write(data)
        total += len(data)
        if rel in ("idle.swf", "recognize.swf", "sleep.swf", "gsensor/dizziness.swf"):
            print(rel, len(data), "frames", len(frames))
    print("total files", len(outputs), "bytes", total)

    for name, face in EXPRESSIONS.items():
        write_png(os.path.join(stickers_dir, name + ".png"), cells_for_face(face))
    print("stickers", len(EXPRESSIONS))


if __name__ == "__main__":
    main()
