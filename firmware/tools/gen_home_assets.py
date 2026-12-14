#!/usr/bin/env python3
"""生成首页通用背景图 + 6 个功能图标的 RGB565 静态数组。

用法:
    python3 tools/gen_home_assets.py [ui_dir]   # 一次生成全部
    python3 tools/gen_home_assets.py [ui_dir] --icons   # 只重建图标

`ui_dir` 默认为**固件目录的同级** `ui/`（仓内布局：abbot/firmware/ 与 abbot/ui/）。
固件与素材同仓（2026-12-09 起并回 GlacierFang/abbot），所以这个默认值直接可用；
在别的位置跑要显式传路径 —— 与 tools/gen_wifi_bg.py / tools/gen_boot_image.py 的
「源图由调用方给」约定一致。

产物:
    src/ui/unibg.c        + include/ui_unibg.h       通用背景图 (320x480)
    src/ui/home_icons.c   + include/ui_home_icons.h  6 个功能图标 (96x96)

约定（与 tools/gen_wifi_bg.py 完全一致）:
  * 像素按 **LVGL 原生 16 位色内存布局** 打包 ——
    lv_conf.h 里 LV_COLOR_DEPTH=16 / LV_COLOR_16_SWAP=1，
    位布局是 green_h | red<<3 | blue<<8 | green_l<<13。
  * 输出 uint16_t 数组，直接作为 lv_img_dsc_t (LV_IMG_CF_TRUE_COLOR) 的数据源。
  * LV_IMG_CACHE_DEF_SIZE=0 → 不进 LVGL 堆，只读 flash。

**为什么图标在构建期就合成到背景图上**:
  lv_conf.h 是 LV_COLOR_DEPTH 16，LVGL v8 的 LV_IMG_CF_TRUE_COLOR_ALPHA
  是 32bit 专属，16bit 下没有可靠的逐像素 alpha 真彩解码路径。
  所以这里把每张图标按 alpha 合成到「背景图上它实际所在的那 96x96 区域」，
  得到不透明 RGB565 图 —— 运行时与普通图片无差别，透明角与壁纸严丝合缝。
  代价：图标位置与壁纸绑定 → 下面的网格坐标是**单一真相源**，
  同时生成到 include/ui_home_icons.h 供固件 C 代码引用；
  改了布局必须重跑本脚本。
"""
import os
import sys

from PIL import Image

SCREEN_W, SCREEN_H = 320, 480

# ===================== 网格几何（页面坐标，y=0 是屏幕顶） =====================
# 4 列 x 2 行 = 8 格，用 7 格（2026-12-14 加入「识物」）。
# 4 列放不下 96 宽（4*96=384 > 320），图标缩到 72：
#   4*72 = 288，左右各留 8，三处间距 (320-288-16)/3 取 5/5/6。
ICON_SIZE = 72
HOME_COLS = 4
COL_X = (8, 85, 162, 239)
ROW_Y = (158, 262)            # 2 行图标顶边
LABEL_GAP = 4                 # 图标底边到名称顶边的间距

# 图标文件 → 格子序号（row-major 0..5）
ICONS = (
    ("ic_solve.png", 0),      # 拍题导学
    ("ic_voice.png", 1),      # 语音提问
    ("ic_cards.png", 2),      # 学科卡片
    ("ic_books.png", 3),      # 电子书架
    ("ic_pomodoro.png", 4),   # 专注番茄
    ("ic_identify.png", 5),   # 识物
    ("ic_settings.png", 6),   # 系统设置
)

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))   # firmware/
# 源图目录：命令行第一个参数优先，否则用固件目录同级的 ui/。
UI_DIR = (sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("-")
          else os.path.join(os.path.dirname(ROOT), "ui"))


def pack_native(r, g, b):
    """按 LVGL lv_color16_t (LV_COLOR_16_SWAP=1) 的位布局打包 16 位色。"""
    green_h = (g >> 5) & 0x7
    red = (r >> 3) & 0x1F
    blue = (b >> 3) & 0x1F
    green_l = (g >> 2) & 0x7
    return green_h | (red << 3) | (blue << 8) | (green_l << 13)


def to_rgb565(im):
    """Image -> list[int]，逐像素按 LVGL 原生布局打包。"""
    im = im.convert("RGB")
    out = []
    px = im.load()
    for y in range(im.height):
        for x in range(im.width):
            r, g, b = px[x, y]
            out.append(pack_native(r, g, b))
    return out


def write_array(path, name, values, comment):
    with open(path, "w", encoding="utf-8") as f:
        f.write("/* %s\n" % comment)
        f.write(" * 由 tools/gen_home_assets.py 自动生成, **不要手改**。\n")
        f.write(" */\n")
        f.write("#include <stdint.h>\n\n")
        f.write("const uint16_t %s[%d] = {\n" % (name, len(values)))
        for i in range(0, len(values), 12):
            row = values[i:i + 12]
            f.write("    " + ", ".join("0x%04X" % v for v in row))
            f.write(",\n" if i + 12 < len(values) else "\n")
        f.write("};\n")


def gen_unibg():
    src = os.path.join(UI_DIR, "unibg.png")
    im = Image.open(src).convert("RGBA")
    if im.size != (SCREEN_W, SCREEN_H):
        im = im.resize((SCREEN_W, SCREEN_H), Image.LANCZOS)
    bg = Image.new("RGBA", im.size, (255, 255, 255, 255))
    bg.alpha_composite(im)
    values = to_rgb565(bg)

    c_path = os.path.join(ROOT, "src", "ui", "unibg.c")
    h_path = os.path.join(ROOT, "include", "ui_unibg.h")
    write_array(c_path, "ui_unibg", values,
                "ui_unibg —— 通用背景图 (320x480 RGB565, LVGL 原生 16 位色内存布局)")
    with open(h_path, "w", encoding="utf-8") as f:
        f.write("""/*
 * ui_unibg.h —— 通用背景图（全 App 共用一份）
 *
 * 由 tools/gen_home_assets.py 从 abbot/ui/unibg.png 生成 (src/ui/unibg.c)。
 *
 * 数组是 RGB565、LVGL 原生 16 位色内存布局 —— 与 src/ui/wifi_bg.c 同一约定，
 * 可直接作为 lv_img_dsc_t (LV_IMG_CF_TRUE_COLOR) 的数据源。
 * 前提: lv_conf.h 里 LV_IMG_CACHE_DEF_SIZE 必须是 0（图缓存会把这 300KB
 * 搬进 LVGL 堆，而 LV_MEM_SIZE 只有 48KB）。
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UI_UNIBG_WIDTH %d
#define UI_UNIBG_HEIGHT %d
#define UI_UNIBG_PIXELS (UI_UNIBG_WIDTH * UI_UNIBG_HEIGHT)

extern const uint16_t ui_unibg[UI_UNIBG_PIXELS];

#ifdef __cplusplus
}
#endif
""" % (SCREEN_W, SCREEN_H))
    print("unibg.c      %d px (%d bytes)" % (len(values), len(values) * 2))


def gen_icons():
    unibg = Image.open(os.path.join(UI_DIR, "unibg.png")).convert("RGBA")
    if unibg.size != (SCREEN_W, SCREEN_H):
        unibg = unibg.resize((SCREEN_W, SCREEN_H), Image.LANCZOS)

    arrays = []
    for fname, idx in ICONS:
        icon = Image.open(os.path.join(UI_DIR, "icons", fname)).convert("RGBA")
        if icon.size != (ICON_SIZE, ICON_SIZE):
            icon = icon.resize((ICON_SIZE, ICON_SIZE), Image.LANCZOS)
        col = idx % HOME_COLS
        row = idx // HOME_COLS
        x0 = COL_X[col]
        y0 = ROW_Y[row]
        # 底图 = 壁纸对应区域；图标按 alpha 合成上去
        base = unibg.crop((x0, y0, x0 + ICON_SIZE, y0 + ICON_SIZE)).convert("RGBA")
        base.alpha_composite(icon)
        arrays.append((idx, fname, to_rgb565(base)))

    arrays.sort(key=lambda t: t[0])
    c_path = os.path.join(ROOT, "src", "ui", "home_icons.c")
    h_path = os.path.join(ROOT, "include", "ui_home_icons.h")

    with open(c_path, "w", encoding="utf-8") as f:
        f.write("/* 首页 %d 个功能图标 (%dx%d RGB565)\n" % (len(ICONS), ICON_SIZE, ICON_SIZE))
        f.write(" *\n")
        f.write(" * 由 tools/gen_home_assets.py 自动生成, **不要手改**。\n")
        f.write(" *\n")
        f.write(" * 每张图标已在**构建期**按 alpha 合成到背景图上它实际所在的区域\n")
        f.write(" * (LV_COLOR_DEPTH=16 下没有可靠的逐像素 alpha 真彩解码路径),\n")
        f.write(" * 所以运行时是普通不透明 RGB565 图, 与 src/ui/wifi_bg.c 同一机制。\n")
        f.write(" */\n")
        f.write("#include \"ui_home_icons.h\"\n\n")
        for idx, fname, values in arrays:
            f.write("/* #%d %s */\n" % (idx, fname))
            f.write("const uint16_t ui_home_icon_%d[UI_HOME_ICON_PIXELS] = {\n" % idx)
            for i in range(0, len(values), 12):
                rowv = values[i:i + 12]
                f.write("    " + ", ".join("0x%04X" % v for v in rowv))
                f.write(",\n" if i + 12 < len(values) else "\n")
            f.write("};\n\n")

    hdr = []
    a = hdr.append
    a("/*")
    a(" * ui_home_icons.h —— 首页 %d 个功能图标" % len(ICONS))
    a(" *")
    a(" * 由 tools/gen_home_assets.py 自动生成 —— 不要手改。")
    a(" * 改网格位置要改 tools/gen_home_assets.py 里的 COL_X / ROW_Y 后重跑脚本。")
    a(" *")
    a(" * 图标数组是 RGB565、LVGL 原生 16 位色内存布局（与 wifi_bg.c 同一约定），")
    a(" * 可直接作为 lv_img_dsc_t (LV_IMG_CF_TRUE_COLOR) 的数据源。")
    a(" * 每张图标已在构建期合成到背景图上对应的区域，故为不透明图。")
    a(" */")
    a("#pragma once")
    a("")
    a("#include <stdint.h>")
    a("")
    a("#ifdef __cplusplus")
    a("extern " + chr(34) + "C" + chr(34) + " {")
    a("#endif")
    a("")
    a("#define UI_HOME_ICON_W %d" % ICON_SIZE)
    a("#define UI_HOME_ICON_H %d" % ICON_SIZE)
    a("#define UI_HOME_ICON_PIXELS (UI_HOME_ICON_W * UI_HOME_ICON_H)")
    a("#define UI_HOME_ICON_COUNT %d" % len(ICONS))
    a("")
    a("/* 网格几何（页面坐标，y=0 是屏幕顶） */")
    for _i, _x in enumerate(COL_X):
        a("#define UI_HOME_COL_X%d %d" % (_i, _x))
    for _i, _y in enumerate(ROW_Y):
        a("#define UI_HOME_ROW_Y%d %d" % (_i, _y))
    a("#define UI_HOME_GRID_COLS %d" % HOME_COLS)
    a("#define UI_HOME_GRID_ROWS %d" % len(ROW_Y))
    a("/* 图标底边到名称顶边的间距 */")
    a("#define UI_HOME_LABEL_GAP %d" % LABEL_GAP)
    a("")
    for _i in range(len(ICONS)):
        a("extern const uint16_t ui_home_icon_%d[UI_HOME_ICON_PIXELS];" % _i)
    a("")
    a("#ifdef __cplusplus")
    a("}")
    a("#endif")
    with open(h_path, "w", encoding="utf-8") as f:
        f.write(chr(10).join(hdr) + chr(10))
    print("home_icons.c %d 张 x %d px" % (len(arrays), ICON_SIZE * ICON_SIZE))


def main():
    args = sys.argv[1:]
    only_icons = "--icons" in args
    if not only_icons:
        gen_unibg()
    gen_icons()
    return 0


if __name__ == "__main__":
    sys.exit(main())
