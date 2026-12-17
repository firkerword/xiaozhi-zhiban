#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成 “OLED 灵动大眼” 表情包（参考 OLED-Moving-Eyes-Arduino 素材）。

素材来源：OLED_Moving_Eyes_Arduino / OLED_Eyes_ONLY_MEGA_Arduino.ino
- 128x64 单色 OLED 眼睛位图（29 帧）：左/右/上下/斜视、困惑、哭泣、难受、
  瞪眼、生气、眼镜、睡觉、眨眼、疲惫、夜眼、眼睑等。
- 参考 plugins/eyes-karen/tools/gen_karen.py 的 SWF 生成逻辑：
  每个横向像素段使用一个矩形 DefineShape，按像素块放大到 800x480 屏幕，
  避免 Swfdec/MMM 对复杂多路径 shape 的兼容问题。
"""
import base64
import hashlib
import json
import os
import struct
import sys
import zlib

W, H = 800, 480
SRC_W, SRC_H = 128, 64
S = 6                              # 128x64 -> 768x384
OX = (W - SRC_W * S) // 2          # 16
OY = (H - SRC_H * S) // 2          # 48
BG = (0, 0, 0)
WHITE = (236, 250, 255)

_STYLE_ID = "oled"
_STYLE_NAME = "OLED 灵动大眼"

# 29 帧 128x64 单色位图（原始 ino 数组，按名称顺序拼接后 zlib+base64）
_FRAME_NAMES = [
    "WORD_HELLO", "WORD_BYE", "WHAT_WORD", "EYES_FRONT", "EYES_MIDDLE",
    "EYES_NARROW", "EYES_WIDE", "EYES_CROSSED", "EYES_DOWN", "EYES_UP",
    "EYES_RIGHT", "EYES_RIGHT_DOWN", "EYES_RIGHT_UP", "EYES_LEFT",
    "EYES_LEFT_DOWN", "EYES_LEFT_UP", "CONFUSSED_1", "CONFUSSED_2",
    "EYES_CRY", "EYES_DISTRESSED", "EYES_GLARE", "EYES_MAD",
    "EYES_GLASSES", "EYES_SLEEP", "BLINK_UPPER", "EYES_TIRED",
    "EYES_NIGHT", "UPPER_LIDS", "LOWER_LIDS",
]
_DATA_B64 = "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"


def _load_raw_frames():
    raw = zlib.decompress(base64.b64decode(_DATA_B64))
    if len(raw) != len(_FRAME_NAMES) * 1024:
        raise RuntimeError("embedded OLED frame data corrupted")
    return {name: raw[i * 1024:(i + 1) * 1024] for i, name in enumerate(_FRAME_NAMES)}


_RAW_FRAMES = _load_raw_frames()
_RUNS_CACHE = {}


def frame_runs(name):
    """把 128x64 黑白位图转成横向白色像素段 (x, y, width)。"""
    cached = _RUNS_CACHE.get(name)
    if cached is not None:
        return cached
    raw = _RAW_FRAMES[name]
    runs = []
    for y in range(SRC_H):
        row = raw[y * 16:(y + 1) * 16]
        x = 0
        while x < SRC_W:
            if (row[x >> 3] >> (7 - (x & 7))) & 1:
                x0 = x
                x += 1
                while x < SRC_W and ((row[x >> 3] >> (7 - (x & 7))) & 1):
                    x += 1
                runs.append((x0, y, x - x0))
            else:
                x += 1
    result = tuple(runs)
    _RUNS_CACHE[name] = result
    return result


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


def define_rect_shape(cid, rgb, w_px, h_px):
    out = bytearray()
    out += struct.pack("<H", cid)
    out += rect_bits(0, w_px * 20, 0, h_px * 20)
    out += bytes([1, 0]) + bytes(rgb) + bytes([0, 0x10])
    sw = BitWriter()
    for b in (0, 0, 0, 1, 0, 1):
        sw.bit(b)
    sw.ub(5, 15)
    sw.sb(15, 0)
    sw.sb(15, 0)
    sw.ub(1, 1)
    eb = 15
    for ex, ey in ((w_px * 20, 0), (0, h_px * 20), (-w_px * 20, 0), (0, -h_px * 20)):
        sw.bit(1)
        sw.bit(1)
        sw.ub(4, eb - 2)
        sw.bit(1)
        sw.sb(eb, ex)
        sw.sb(eb, ey)
    for _ in range(6):
        sw.bit(0)
    out += sw.bytes()
    return tag(22, bytes(out))


def build_swf(frames, fps=12):
    widths = sorted({w for frame in frames for (_, _, w) in frame})
    cid_of = {w: i + 1 for i, w in enumerate(widths)}
    body = bytearray()
    body += tag(69, b"\x10\x00\x00\x00")
    body += tag(9, bytes(BG))
    for w in widths:
        body += define_rect_shape(cid_of[w], WHITE, w * S, S)

    prev_n = 0
    prev_cells = None
    for runs in frames:
        cells = [(OX + x * S, OY + y * S, cid_of[w]) for (x, y, w) in runs]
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
    tail = struct.pack("<H", int(fps * 256)) + struct.pack("<H", len(frames))
    total = 8 + len(rect) + len(tail) + len(body)
    return b"FWS\x08" + struct.pack("<I", total) + rect + tail + bytes(body)


# 18 种情绪 → OLED 原始帧（与凯伦像素眼相同的表情命名）
EXPRESSIONS = {
    "normal": "EYES_FRONT",
    "angry": "EYES_GLARE",
    "glee": "BLINK_UPPER",
    "happy": "BLINK_UPPER",
    "sad": "EYES_CRY",
    "worried": "EYES_DISTRESSED",
    "focused": "EYES_NARROW",
    "annoyed": "EYES_TIRED",
    "surprised": "EYES_WIDE",
    "skeptic": "CONFUSSED_1",
    "frustrated": "EYES_DISTRESSED",
    "unimpressed": "EYES_GLARE",
    "sleepy": "EYES_NIGHT",
    "suspicious": "EYES_LEFT",
    "squint": "EYES_GLASSES",
    "furious": "EYES_MAD",
    "scared": "EYES_WIDE",
    "awe": "EYES_UP",
}
DERIVED = {"cry": "EYES_CRY", "loving": "BLINK_UPPER"}
TOUCH_EXPRESSIONS = {
    "touch_face_cute": "BLINK_UPPER",
    "touch_face_angery": "EYES_MAD",
    "touch_forehead": "EYES_DISTRESSED",
    "hit_mouth": "EYES_WIDE",
    "hit_nose": "CONFUSSED_1",
    "poke_eye_angry": "EYES_MAD",
}


def blink_timeline(frame_name, open_frames=12):
    base = frame_runs(frame_name)
    if frame_name in ("BLINK_UPPER", "EYES_SLEEP"):
        return [base] * max(4, open_frames)
    frames = [base] * open_frames
    half = frame_runs("EYES_TIRED")
    closed = frame_runs("EYES_SLEEP")
    frames += [half, closed, half, base, base]
    return frames


def make_idle_frames():
    f = frame_runs
    return (
        [f("EYES_FRONT")] * 10 +
        [f("EYES_TIRED"), f("EYES_SLEEP"), f("EYES_SLEEP"), f("EYES_TIRED")] +
        [f("EYES_FRONT")] * 8 +
        [f("EYES_RIGHT")] * 3 +
        [f("EYES_FRONT")] * 6 +
        [f("EYES_LEFT")] * 3 +
        [f("EYES_FRONT")] * 7
    )


def make_listening_frames():
    f = frame_runs
    return (
        [f("EYES_FRONT")] * 4 +
        [f("EYES_RIGHT")] * 3 +
        [f("EYES_RIGHT_UP")] * 2 +
        [f("EYES_FRONT")] * 2 +
        [f("EYES_LEFT")] * 3 +
        [f("EYES_LEFT_UP")] * 2 +
        [f("EYES_FRONT")] * 4 +
        [f("EYES_TIRED"), f("EYES_SLEEP"), f("EYES_SLEEP"), f("EYES_TIRED")] +
        [f("EYES_FRONT")] * 2
    )


def make_sleep_frames():
    return [frame_runs("EYES_SLEEP")] * 8


def make_dizzy_frames():
    f = frame_runs
    seq = ["EYES_CROSSED", "CONFUSSED_1", "CONFUSSED_2", "EYES_CROSSED"]
    return [f(seq[i % len(seq)]) for i in range(12)]


def make_confused_frames():
    f = frame_runs
    return [f("CONFUSSED_1")] * 6 + [f("CONFUSSED_2")] * 6


def make_expr_frames(frame_name, open_frames=10):
    return blink_timeline(frame_name, open_frames)


def write_png(path, runs, out_size=256):
    if not runs:
        return
    xs0 = min(r[0] for r in runs)
    xs1 = max(r[0] + r[2] for r in runs)
    ys0 = min(r[1] for r in runs)
    ys1 = max(r[1] + 1 for r in runs)
    bw, bh = xs1 - xs0, ys1 - ys0
    pad = 16
    scale = min((out_size - pad * 2) / bw, (out_size - pad * 2) / bh)
    ox = (out_size - bw * scale) / 2
    oy = (out_size - bh * scale) / 2
    canvas = [[(0, 0, 0, 0) for _ in range(out_size)] for _ in range(out_size)]
    for (x, y, w) in runs:
        px0 = int(round(ox + (x - xs0) * scale))
        px1 = int(round(ox + (x + w - xs0) * scale))
        py0 = int(round(oy + (y - ys0) * scale))
        py1 = int(round(oy + (y + 1 - ys0) * scale))
        for yy in range(max(0, py0), min(out_size, py1)):
            for xx in range(max(0, px0), min(out_size, px1)):
                canvas[yy][xx] = (WHITE[0], WHITE[1], WHITE[2], 255)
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
    all_faces.update(DERIVED)
    all_faces.update(TOUCH_EXPRESSIONS)

    outputs = {
        "idle.swf": make_idle_frames(),
        "recognize.swf": make_listening_frames(),
        "sleep.swf": make_sleep_frames(),
        "Confused.swf": make_confused_frames(),
    }
    root_map = {
        "happy.swf": "happy",
        "sad.swf": "sad",
        "cry.swf": "cry",
        "angery.swf": "angry",
        "be_cool.swf": "unimpressed",
        "complacent.swf": "glee",
        "worship.swf": "awe",
        "百科问答形象.swf": "normal",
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
        else:
            outputs[fname] = make_expr_frames(all_faces[ex], 10)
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
        outputs[fname] = make_expr_frames(all_faces[ex], 10)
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
        outputs["sentiment/" + fname] = make_expr_frames(all_faces[ex], 10)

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
        if rel in ("idle.swf", "recognize.swf", "sleep.swf", "gsensor/dizziness.swf", "Confused.swf"):
            print(rel, len(data), "frames", len(outputs[rel]))
    print("total files", len(outputs), "bytes", total)

    # 表情预览 PNG：18 种情绪 + OLED 文字帧 HELLO/BYE/What?
    sticker_names = {}
    for name, frame_name in EXPRESSIONS.items():
        sticker_names[name] = frame_runs(frame_name)
    for name, frame_name in (("hello", "WORD_HELLO"), ("bye", "WORD_BYE"), ("what", "WHAT_WORD")):
        sticker_names[name] = frame_runs(frame_name)
    sticker_entries = []
    for name in sorted(sticker_names):
        path = os.path.join(stickers_dir, name + ".png")
        write_png(path, sticker_names[name])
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
        "version": "1.0.0",
        "type": "eyes_style",
        "description": "参考 OLED-Moving-Eyes-Arduino 128x64 单色大眼素材制作：白底大眼 + 黑色瞳孔，支持上下左右斜视、眨眼、睡眼、困惑、哭泣、生气、瞪眼、眼镜等表情，包含 60 个动画 SWF 与 21 张 PNG 预览；与凯伦像素眼可独立共存、切换。",
        "plugin_name": "eyes",
        "plugin_binary": "xwplug-eyes",
        "plugin_size": os.path.getsize(plugin_bin) if os.path.exists(plugin_bin) else 0,
        "plugin_sha256": sha256_file(plugin_bin) if os.path.exists(plugin_bin) else "",
        "style_id": _STYLE_ID,
        "style_root": "eyes/" + _STYLE_ID,
        "files_list": "files.list",
        "api": "/api/plugin/eyes/apply",
        "source": "OLED-Moving-Eyes-Arduino (Vin.X.Mod) / OLED_Eyes_ONLY_MEGA_Arduino.ino",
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
