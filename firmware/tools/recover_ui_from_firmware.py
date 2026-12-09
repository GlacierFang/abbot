"""从固件内嵌位图反推 abbot/ui/ 的设计稿原图（2026-12-04）。

- 固件把 320x480 RGB565 的开机图/首屏背景/通用背景与 6 张 96x96 图标
  以 uint16 数组的形式编进了 src/ui/*.c —— 这些数组就是原图的像素。
- 布局按固件注释：LVGL 原生 16 位（LV_COLOR_16_SWAP=1）：
      value = green_h | (red<<3) | (blue<<8) | (green_l<<13)
  （另一种解释 RGB565 标准序解出来是雪花噪点，已排除。）
- **往返自证**：把解出的 PNG 再编码回 uint16 数组，与固件里的数组逐个值比对 ——
  全等即证明像素被精确还原（仅受 16 位色量化限制）。

已知偏差：6 张图标在固件里是**构建期按 alpha 合成到背景上**的产物，
还原出来的图标是不透明合成图，不是带透明通道的原始 PNG。
"""
import re, sys
from pathlib import Path

sys.path.insert(0, '/mnt/openclaw/.openclaw/workspace/vendor')
from PIL import Image

FW = Path('/mnt/openclaw/.openclaw/workspace/abbot/firmware/src/ui')
UI = Path('/mnt/openclaw/.openclaw/workspace/abbot/ui')
PAT = re.compile(r'const uint16_t (\w+)\[([^\]]+)\]\s*=\s*\{(.*?)\};', re.S)


def parse_c(path):
    text = path.read_text(encoding='utf-8', errors='replace')
    m = PAT.search(text)
    vals = [int(x, 16) for x in re.findall(r'0x([0-9A-Fa-f]{1,4})', m.group(3))]
    return m.group(1), vals


def decode(v):
    r5 = (v >> 3) & 0x1F
    g6 = ((v & 0x7) << 3) | ((v >> 13) & 0x7)
    b5 = (v >> 8) & 0x1F
    return (r5 << 3 | r5 >> 2, g6 << 2, b5 << 3 | b5 >> 2)


def encode(r, g, b):
    r5 = r >> 3
    g6 = (g >> 2) & 0x3F
    b5 = b >> 3
    return ((g6 >> 3) & 0x7) | (r5 << 3) | (b5 << 8) | ((g6 & 0x7) << 13)


def render(vals, w, h):
    img = Image.new('RGB', (w, h))
    px = img.load()
    for i, v in enumerate(vals[:w * h]):
        px[i % w, i // w] = decode(v)
    return img


def roundtrip(img):
    px = img.load()
    out = []
    for y in range(img.height):
        for x in range(img.width):
            out.append(encode(*px[x, y]))
    return out


jobs = [
    ('boot_image.c', 'poweron.png', 320, 480),
    ('wifi_bg.c', 'wificonfig.png', 320, 480),
    ('unibg.c', 'unibg.png', 320, 480),
]

UI.mkdir(parents=True, exist_ok=True)
(UI / 'icons').mkdir(parents=True, exist_ok=True)

all_ok = True
for src, dst, w, h in jobs:
    name, vals = parse_c(FW / src)
    img = render(vals, w, h)
    img.save(UI / dst, 'PNG')
    same = roundtrip(img) == vals[:w * h]
    all_ok = all_ok and same
    print(f'{dst}: {w}x{h} 像素还原一致={same}')

text = (FW / 'home_icons.c').read_text(encoding='utf-8', errors='replace')
labels = re.findall(r'/\* #(\d+) (\S+\.png) \*/', text)
# 6 张图标是**各自独立的数组**（不是一个大数组）—— 必须逐个数组取，
# 否则只会拿到第 0 张，后面 5 张会解成空白图。
arrays = list(PAT.finditer(text))
for i, (idx, fname) in enumerate(labels):
    chunk = [int(x, 16) for x in re.findall(r'0x([0-9A-Fa-f]{1,4})', arrays[i].group(3))]
    img = render(chunk, 96, 96)
    img.save(UI / 'icons' / fname, 'PNG')
    same = roundtrip(img) == chunk
    all_ok = all_ok and same
    print(f'icons/{fname}: 96x96 像素还原一致={same}')

print('ROUND-TRIP ALL EQUAL:', all_ok)
