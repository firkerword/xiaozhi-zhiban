#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成“凯伦风”像素电脑脸 SWF 风格包（800x480）与 PNG 表情包。

设计：
- 青色像素大眼 + 白色高光 + 深色瞳孔；眼睛整体上移，嘴巴与底部字幕留出足够间距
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
PX = 16
GAP = 4

COLORS = {
    '#': (1, (0, 229, 255)),     # 青色主像素
    '*': (2, (235, 250, 255)),   # 白色高光
    'p': (3, (255, 105, 150)),   # 粉色（爱心/腮红/嘴）
    'd': (4, (0, 120, 150)),     # 暗青（辅助）
    'o': None,                    # 瞳孔留空（露出背景）
}

EYE_W, EYE_H = 7, 8
EYE_GRID_W = EYE_W * PX + (EYE_W - 1) * GAP
EYE_GRID_H = EYE_H * PX + (EYE_H - 1) * GAP
LEFT_X = 195
RIGHT_X = 429
EYE_Y = 68
MOUTH_Y = 286

OPEN = [
    "..###..",
    ".#####.",
    "#######",
    "##*oo##",
    "###oo##",
    "#######",
    ".#####.",
    "..###..",
]
BLINK_HALF = [
    ".......",
    ".......",
    "..###..",
    ".#####.",
    "##*oo##",
    "###oo##",
    ".......",
    ".......",
]
BLINK_CLOSED = [
    ".......",
    ".......",
    ".......",
    ".......",
    "#######",
    ".......",
    ".......",
    ".......",
]
HAPPY_EYES = [
    ".......",
    ".......",
    "..###..",
    ".#...#.",
    "#.....#",
    ".......",
    ".......",
    ".......",
]
RELAXED_EYES = [
    ".......",
    ".......",
    ".......",
    "..###..",
    ".#...#.",
    ".......",
    ".......",
    ".......",
]
ANGRY_EYES = [
    ".......",
    ".......",
    "#######",
    "##*oo##",
    "###oo##",
    ".#####.",
    "..###..",
    ".......",
]
LOVE_EYES = [
    ".pp.pp.",
    "ppppppp",
    "pp*pppp",
    "ppppppp",
    ".ppppp.",
    "..ppp..",
    "...p...",
    ".......",
]
COOL_EYES = [
    ".......",
    ".......",
    "#######",
    "##*oooo",
    "#######",
    ".......",
    ".......",
    ".......",
]
SLEEP_EYES = [
    ".......",
    ".......",
    ".......",
    ".......",
    "#######",
    ".......",
    ".......",
    ".......",
]
DIZZY_EYES_A = [
    "..###..",
    ".#...#.",
    "#..##..",
    "#.#....",
    "#.#..##",
    ".#...#.",
    "..###..",
    ".......",
]
DIZZY_EYES_B = [
    "..###..",
    ".#...#.",
    "..#.#..",
    "...#.#.",
    "##..#.#",
    ".#...#.",
    "..###..",
    ".......",
]

MOUTH_LINE = ["..###.."]
MOUTH_SMILE = [".#...#.", "..###.."]
MOUTH_HAPPY = ["##...##", ".#####."]
MOUTH_FROWN = [".#####.", "##...##"]
MOUTH_SMALL_FROWN = ["..###..", ".#...#."]
MOUTH_OPEN = [".#####.", "#.....#", ".#####."]
MOUTH_O = ["..###..", ".#...#.", "..###.."]
MOUTH_KISS = ["..ppp.."]
MOUTH_WAVY = ["#.#.#.#"]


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
        sw.sb(eb, ex); sw.sb(eb, ey)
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


def eyes_cells(left_pat, right_pat=None, y=EYE_Y):
    if right_pat is None:
        right_pat = left_pat
    return pattern_cells(left_pat, LEFT_X, y) + pattern_cells(right_pat, RIGHT_X, y)


def mouth_cells(pattern):
    if not pattern:
        return []
    cols = max(len(r) for r in pattern)
    x0 = int((W - (cols * PX + (cols - 1) * GAP)) / 2)
    return pattern_cells(pattern, x0, MOUTH_Y)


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
    cells += mouth_cells(face.get('mouth'))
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
    look_left = list(OPEN)
    look_left[3] = "#*oo###"
    look_left[4] = "#ooo###"
    look_right = list(OPEN)
    look_right[3] = "###*oo#"
    look_right[4] = "###ooo#"
    base = {'eyes': OPEN, 'mouth': MOUTH_O}
    left = {'eyes': look_left, 'mouth': MOUTH_O}
    right = {'eyes': look_right, 'mouth': MOUTH_O}
    frames = []
    seq = [base, left, left, base, right, right, base, base]
    for i, f in enumerate(seq):
        cells = cells_for_face(f)
        # 粉色像素声波条（左侧 3 格，右侧 2 格上下跳动）
        cells += [(104, 168 + k * (PX + GAP), 3) for k in range(3)]
        off = 0 if i % 2 == 0 else (PX + GAP)
        cells += [(664, 196 + off + k * (PX + GAP), 3) for k in range(2)]
        frames.append(cells)
        for _ in range(2):
            frames.append(cells)
    half = {'eyes': BLINK_HALF, 'mouth': MOUTH_O}
    closed = {'eyes': BLINK_CLOSED, 'mouth': MOUTH_O}
    frames += [cells_for_face(half), cells_for_face(closed), cells_for_face(half), cells_for_face(base)]
    return frames


def make_sleep_frames():
    z1 = ["#####", "...#.", "..#..", ".#...", "#####"]
    z2 = ["####", "..#.", ".#..", "####"]
    face = {'eyes': SLEEP_EYES, 'mouth': MOUTH_LINE,
            'extras': [(z1, 628, 60), (z2, 694, 24)]}
    face2 = {'eyes': SLEEP_EYES, 'mouth': MOUTH_LINE,
             'extras': [(z2, 636, 52), (z1, 700, 18)]}
    return [cells_for_face(face if i % 2 == 0 else face2) for i in range(8)]


def make_dizzy_frames():
    # 螺旋眼 + 头顶旋转星星
    star = ["p.p", ".p.", "p.p"]
    frames = []
    for i in range(8):
        eyes = DIZZY_EYES_A if i % 2 == 0 else DIZZY_EYES_B
        face = {'eyes': eyes, 'mouth': MOUTH_WAVY}
        cells = cells_for_face(face)
        # 两颗环绕星星
        positions = [(150, 40), (596, 40), (620, 96), (150, 96)]
        for k in range(2):
            x, y = positions[(i + k * 2) % 4]
            cells += pattern_cells(star, x, y)
        frames.append(cells)
    return frames


# 表情定义
EXPRESSIONS = {
    'neutral': {'eyes': OPEN, 'mouth': MOUTH_LINE},
    'happy': {'eyes': HAPPY_EYES, 'mouth': MOUTH_HAPPY,
              'extras': [(["p", "p"], 196, 240), (["p", "p"], 574, 240)]},
    'sad': {'eyes': OPEN, 'mouth': MOUTH_FROWN,
            'extras': [(["p"], 210, 240), (["p"], 560, 240)]},
    'cry': {'eyes': BLINK_HALF, 'mouth': MOUTH_FROWN,
            'extras': [(["p", "*"], 200, 232), (["p", "*"], 552, 232)]},
    'angry': {'eyes': ANGRY_EYES, 'mouth': MOUTH_FROWN,
              'extras': [(["ppp", ".pp"], 180, 36), (["ppp", "pp."], 540, 36)]},
    'serious': {'eyes': COOL_EYES, 'mouth': MOUTH_LINE},
    'surprised': {'eyes': OPEN, 'mouth': MOUTH_OPEN,
                  'extras': [(["##"], 196, 40), (["##"], 556, 40)]},
    'shy': {'eyes': OPEN, 'mouth': MOUTH_SMILE,
            'extras': [(["ppp"], 190, 238), (["ppp"], 566, 238)]},
    'loving': {'eyes': LOVE_EYES, 'mouth': MOUTH_SMILE},
    'kiss': {'eyes': HAPPY_EYES, 'mouth': MOUTH_KISS},
    'confident': {'eyes': COOL_EYES, 'mouth': MOUTH_HAPPY},
    'sleepy': {'eyes': BLINK_HALF, 'mouth': MOUTH_LINE},
    'confused': {'left': OPEN, 'right': BLINK_HALF, 'mouth': MOUTH_WAVY,
                 'extras': [(["ppp", "..p", ".p.", "ppp"], 640, 50)]},
    'relaxed': {'eyes': RELAXED_EYES, 'mouth': MOUTH_SMILE},
    'cool': {'eyes': COOL_EYES, 'mouth': MOUTH_HAPPY},
    'fear': {'eyes': OPEN, 'mouth': MOUTH_OPEN,
             'extras': [(["#", "#"], 238, 226), (["#", "#"], 514, 226)]},
    'dizzy': {'eyes': DIZZY_EYES_A, 'mouth': MOUTH_WAVY},
    'grim': {'eyes': ANGRY_EYES, 'mouth': MOUTH_LINE},
}

# 触摸/重力感应单独动画
TOUCH_EXPRESSIONS = {
    'touch_face_cute': {'eyes': HAPPY_EYES, 'mouth': MOUTH_HAPPY,
                        'extras': [(["p.p"], 190, 242), (["p.p"], 566, 242)]},
    'touch_face_angery': {'eyes': ANGRY_EYES, 'mouth': MOUTH_FROWN,
                          'extras': [(["ppp", ".pp"], 180, 36), (["ppp", "pp."], 540, 36)]},
    'touch_forehead': {'eyes': BLINK_HALF, 'mouth': MOUTH_OPEN,
                       'extras': [(["ppp"], 640, 50), (["#"], 400, 238)]},
    'hit_mouth': {'eyes': OPEN, 'mouth': MOUTH_OPEN},
    'hit_nose': {'eyes': OPEN, 'mouth': MOUTH_O},
    'poke_eye_angry': {'eyes': ANGRY_EYES, 'mouth': MOUTH_FROWN},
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

    outputs = {
        "idle.swf": blink_timeline(EXPRESSIONS['neutral'], 14),
        "recognize.swf": make_listening_frames(),
        "sleep.swf": make_sleep_frames(),
    }
    root_map = {
        "happy.swf": "happy",
        "sad.swf": "sad",
        "cry.swf": "cry",
        "angery.swf": "angry",
        "serious.swf": "serious",
        "be_cool.swf": "cool",
        "complacent.swf": "relaxed",
        "Confused.swf": "confused",
        "worship.swf": "happy",
        "\u767e\u79d1\u95ee\u7b54\u5f62\u8c61.swf": "neutral",
        "gsensor/dizziness.swf": "__DIZZY__",
        "gsensor/fear.swf": "fear",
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
        "fear.swf": "fear",
        "hit_mouth.swf": "hit_mouth",
    }
    for fname, ex in root_map.items():
        if ex == "__DIZZY__":
            outputs[fname] = make_dizzy_frames()
        elif ex in TOUCH_EXPRESSIONS:
            outputs[fname] = blink_timeline(TOUCH_EXPRESSIONS[ex], 8)
        else:
            outputs[fname] = blink_timeline(EXPRESSIONS[ex], 10)
    cmd_map = {
        "cmd_emotion/happy.swf": "happy",
        "cmd_emotion/cry.swf": "cry",
        "cmd_emotion/angry.swf": "angry",
        "cmd_emotion/sad.swf": "sad",
        "cmd_emotion/serious.swf": "serious",
        "cmd_emotion/grim.swf": "grim",
        "cmd_emotion/fear.swf": "fear",
        "cmd_emotion/shy.swf": "shy",
    }
    for fname, ex in cmd_map.items():
        outputs[fname] = blink_timeline(EXPRESSIONS[ex], 10)
    sentiment_map = {
        "hai_pa.swf": "fear", "hai_xiu.swf": "shy", "wei_qu.swf": "sad",
        "ke_lian.swf": "sad", "kai_xin.swf": "happy", "nan_guo.swf": "sad",
        "zhu_fu.swf": "happy", "sheng_qi.swf": "angry", "jing_ya.swf": "surprised",
        "ji_du.swf": "loving", "jing_ti.swf": "fear", "an_xin.swf": "relaxed",
        "fang_song.swf": "relaxed", "cong_bai.swf": "shy", "si_nian.swf": "loving",
        "qi_dai.swf": "loving", "mi_mang.swf": "confused", "hun_shui.swf": "dizzy",
        "de_yi.swf": "confident", "fan_zao.swf": "angry",
        "jiao_lv.swf": "fear", "leng_ku.swf": "cool", "tong_ku.swf": "cry",
        "yan_su.swf": "serious", "zeng_hen.swf": "angry",
    }
    for fname, ex in sentiment_map.items():
        outputs[f"sentiment/{fname}"] = blink_timeline(EXPRESSIONS[ex], 10)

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
