# -*- coding: utf-8 -*-
"""整本使用手册：配图生成（裁剪 + 细红框 + 右上角图号）。

只做裁剪与图框，不往图上压小字——截图分辨率不统一，硬猜像素画箭头必然框偏。
具体点哪里由正文说明承担。
"""
import os
from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(ROOT, "src")
OUT = os.path.join(ROOT, "img")
FONT_B = r"C:\Windows\Fonts\msyhbd.ttc"
RED = (229, 72, 77)
WHITE = (255, 255, 255)


def fig(src, crop, out, num=None, scale=1.0, pad=10):
    im = Image.open(os.path.join(SRC, src)).convert("RGB")
    W, H = im.size
    l, t, r, b = crop
    im = im.crop((int(l * W), int(t * H), int(r * W), int(b * H)))
    if scale != 1.0:
        im = im.resize((max(1, int(im.width * scale)), max(1, int(im.height * scale))),
                       Image.LANCZOS)
    canvas = Image.new("RGB", (im.width + pad * 2, im.height + pad * 2), WHITE)
    canvas.paste(im, (pad, pad))
    d = ImageDraw.Draw(canvas)
    d.rounded_rectangle([pad - 2, pad - 2, canvas.width - pad + 1, canvas.height - pad + 1],
                        radius=6, outline=RED, width=3)
    if num is not None:
        f = ImageFont.truetype(FONT_B, max(18, int(min(canvas.size) / 22)))
        r0 = max(18, int(min(canvas.size) / 30))
        cx, cy = canvas.width - pad - r0 - 2, pad + r0 + 2
        d.ellipse([cx - r0, cy - r0, cx + r0, cy + r0], fill=RED, outline=WHITE, width=3)
        tb = d.textbbox((0, 0), str(num), font=f)
        d.text((cx - (tb[2] - tb[0]) / 2 - tb[0], cy - (tb[3] - tb[1]) / 2 - tb[1]),
               str(num), font=f, fill=WHITE)
    canvas.save(os.path.join(OUT, out), optimize=True)
    print("wrote", out, canvas.size)


FIGS = [
    ("case_open.jpg", (0.0, 0.02, 1.0, 1.0), "f_overview.png", None, 0.62),
    ("shell.png", (0.0, 0.025, 0.55, 0.08), "f_stage.png", 1, 0.62),
    ("case_open.jpg", (0.0, 0.09, 0.14, 0.46), "f_tree.png", 2, 1.15),
    ("case_open.jpg", (0.0, 0.24, 0.145, 0.47), "f_inspector.png", 3, 1.3),
    ("prepare.png", (0.0, 0.0, 1.0, 1.0), "f_prepare.png", 4, 0.62),
    ("calib_panel.png", (0.0, 0.0, 1.0, 0.30), "f_autocal.png", 5, 0.95),
    ("calib_panel.png", (0.0, 0.30, 1.0, 0.63), "f_truth.png", 6, 0.95),
    ("case_open.jpg", (0.13, 0.50, 1.0, 0.87), "f_timeline.png", 7, 0.62),
    ("eventcalib.png", (0.0, 0.0, 1.0, 0.58), "f_eventcalib.png", 8, 0.62),
    ("grid.png", (0.0, 0.04, 1.0, 1.0), "f_grid.png", 9, 0.62),
    ("export_single.png", (0.0, 0.0, 1.0, 1.0), "f_export.png", 10, 0.72),
    ("produce.png", (0.0, 0.02, 1.0, 0.075), "f_produce_bar.png", 11, 0.62),
]

if __name__ == "__main__":
    os.makedirs(OUT, exist_ok=True)
    for src, crop, out, num, sc in FIGS:
        fig(src, crop, out, num, sc)
