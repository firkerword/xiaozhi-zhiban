#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""从经典 emo 像素表情 PNG 生成与凯伦像素眼同结构的 emo SWF 风格包。

输出到 plugins/eyes-karen/files-emo/，与 files/ 使用相同的 60 个目标路径，
xwplug-eyes 可以把 karen 或 emo 作为独立风格目录挂载/切换。
"""
import os
import sys
from collections import deque

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gen_karen as G  # noqa: E402

CELL = 20          # SWF 单元块像素
SRC_STEP = 11.2    # emo PNG 原始网格步长（20 列覆盖 224px）
SCALE = (CELL + 4) / SRC_STEP
CENTER = 128.0

COLOR_IDS = {
    (0, 229, 255): 1,     # 青色主线
    (235, 250, 255): 2,   # 白色高光
    (255, 105, 150): 3,   # 粉色点缀
    (0, 120, 150): 4,
}


def nearest_cid(rgb):
    cid = COLOR_IDS.get(rgb)
    if cid is not None:
        return cid
    return min(COLOR_IDS.items(), key=lambda kv: sum((kv[0][i] - rgb[i]) ** 2 for i in range(3)))[1]


def extract_cells(path):
    """按同色连通域提取每个像素格（保持原始像素画布局）。"""
    im = Image.open(path).convert("RGBA")
    w, h = im.size
    pix = im.load()
    seen = [[False] * w for _ in range(h)]
    comps = []
    for y in range(h):
        for x in range(w):
            if seen[y][x]:
                continue
            r, g, b, a = pix[x, y]
            if a < 50:
                continue
            cid = nearest_cid((r, g, b))
            q = deque([(x, y)])
            seen[y][x] = True
            minx = maxx = x
            miny = maxy = y
            while q:
                cx, cy = q.popleft()
                minx = min(minx, cx); maxx = max(maxx, cx)
                miny = min(miny, cy); maxy = max(maxy, cy)
                for nx, ny in ((cx + 1, cy), (cx - 1, cy), (cx, cy + 1), (cx, cy - 1)):
                    if 0 <= nx < w and 0 <= ny < h and not seen[ny][nx]:
                        pr, pg, pb, pa = pix[nx, ny]
                        if pa >= 50 and nearest_cid((pr, pg, pb)) == cid:
                            seen[ny][nx] = True
                            q.append((nx, ny))
            comps.append(((minx + maxx) / 2.0, (miny + maxy) / 2.0, cid))
    return comps


def to_swf_cells(comps):
    out = []
    for cx, cy, cid in comps:
        x = round((cx - CENTER) * SCALE + 400 - CELL / 2.0)
        y = round((cy - CENTER) * SCALE + 240 - CELL / 2.0)
        out.append((x, y, cid))
    return sorted(set(out), key=lambda t: (t[1], t[0], t[2]))


ROOT_MAP = {
    "idle.swf": "neutral",
    "recognize.swf": "surprised",
    "sleep.swf": "sleepy",
    "happy.swf": "happy",
    "sad.swf": "sad",
    "cry.swf": "cry",
    "angery.swf": "angry",
    "be_cool.swf": "cool",
    "complacent.swf": "confident",
    "Confused.swf": "confused",
    "worship.swf": "loving",
    "百科问答形象.swf": "neutral",
    "gsensor/dizziness.swf": "dizzy",
    "gsensor/fear.swf": "fear",
    "gsensor/pitiful.swf": "sad",
    "idle/hit_mouth.swf": "surprised",
    "idle/hit_nose.swf": "confused",
    "idle/poke_eye_angry.swf": "angry",
    "idle/touch_face_cute.swf": "shy",
    "idle/touch_forehead.swf": "relaxed",
    "touch_face_cute.swf": "shy",
    "touch_face_angery.swf": "angry",
    "touch_forehead.swf": "relaxed",
    "dizziness.swf": "dizzy",
    "fear.swf": "fear",
    "hit_mouth.swf": "surprised",
    "serious.swf": "serious",
    "cmd_emotion/happy.swf": "happy",
    "cmd_emotion/cry.swf": "cry",
    "cmd_emotion/angry.swf": "angry",
    "cmd_emotion/sad.swf": "sad",
    "cmd_emotion/serious.swf": "serious",
    "cmd_emotion/grim.swf": "grim",
    "cmd_emotion/fear.swf": "fear",
    "cmd_emotion/shy.swf": "shy",
}

SENTIMENT_MAP = {
    "hai_pa.swf": "fear", "hai_xiu.swf": "shy", "wei_qu.swf": "cry",
    "ke_lian.swf": "cry", "kai_xin.swf": "happy", "nan_guo.swf": "sad",
    "zhu_fu.swf": "loving", "sheng_qi.swf": "angry", "jing_ya.swf": "surprised",
    "ji_du.swf": "angry", "jing_ti.swf": "surprised", "an_xin.swf": "relaxed",
    "fang_song.swf": "relaxed", "cong_bai.swf": "loving", "si_nian.swf": "loving",
    "qi_dai.swf": "loving", "mi_mang.swf": "confused", "hun_shui.swf": "sleepy",
    "de_yi.swf": "confident", "fan_zao.swf": "angry", "jiao_lv.swf": "fear",
    "leng_ku.swf": "cool", "tong_ku.swf": "cry", "yan_su.swf": "serious",
    "zeng_hen.swf": "angry",
}


def main():
    repo = os.path.dirname(os.path.dirname(HERE))
    src_dir = os.path.join(repo, "eyes-emo", "stickers")
    out_dir = os.path.join(os.path.dirname(HERE), "files-emo")
    os.makedirs(out_dir, exist_ok=True)

    faces = {}
    for fn in sorted(os.listdir(src_dir)):
        if fn.endswith(".png"):
            faces[os.path.splitext(fn)[0]] = to_swf_cells(extract_cells(os.path.join(src_dir, fn)))
    print("emo faces", len(faces), sorted(faces.keys()))

    G.PX = CELL
    outputs = dict(ROOT_MAP)
    for fn, face in SENTIMENT_MAP.items():
        outputs["sentiment/" + fn] = face

    total = 0
    for target, face in outputs.items():
        cells = faces.get(face)
        if not cells:
            raise RuntimeError("missing emo face: " + face)
        data = G.build_swf([cells] * 12, fps=12)
        path = os.path.join(out_dir, target)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data)
        total += len(data)
    print("emo swf files", len(outputs), "bytes", total)


if __name__ == "__main__":
    main()
