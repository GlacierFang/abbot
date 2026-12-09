#!/usr/bin/env bash
# 重新生成 LVGL 中文裁剪字库（多档）。
#
#   tools/gen_font.sh                # 生成全部档位
#   SIZES="16" tools/gen_font.sh     # 只生成某一档
#
# 依赖: fonttools (pip) + node 的 lv_font_conv (npm) + 系统里的 Noto Sans CJK。
# 生成物: src/ui/fonts/ui_font_cn_<size>.c  (提交进仓, CI 只编译不生成)
#
# 字符集: tools/font_charset.txt —— 界面用到的全部中文 + ASCII。
#         改了界面文案就要把新字加进这个文件, 否则屏幕上显示成空白。
#
# 为什么分档: 一档 16px 撑不起层级 —— 标题、正文、状态行、提示全是同一个字号，
# 屏幕上只能靠位置和留白硬凑。分档后标题能更大、正文能收窄，信号格和 SSID
# 才不会在真机上挤成一团（模拟屏正文 11.5~12px，固件原 16px）。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

SRC_TTF="${SRC_TTF:-/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc}"
SIZES="${SIZES:-12 16 20}"
BPP="${BPP:-4}"

echo "[gen_font] source: $SRC_TTF  sizes=$SIZES bpp=$BPP"

# 字体子集与字号无关 —— 切一次给所有档位复用。
python3 "$ROOT/tools/subset_font.py" "$SRC_TTF" "$TMP/subset.ttf" "$ROOT/tools/font_charset.txt"

if [ -n "${LV_FONT_CONV:-}" ] && [ -x "${LV_FONT_CONV}" ]; then
    # 已经装好了就不必再走 npm（本机 npm 直连才能成，装一次就够）
    CONV="${LV_FONT_CONV}"
elif [ -x /tmp/lvtest/node_modules/.bin/lv_font_conv ]; then
    CONV=/tmp/lvtest/node_modules/.bin/lv_font_conv
else
    # npm 走直连: 本机出口代理会把 registry 挡成 403
    (cd "$TMP" && env -u http_proxy -u https_proxy -u HTTP_PROXY -u HTTPS_PROXY \
        -u all_proxy -u ALL_PROXY npm install --silent lv_font_conv@1.5.3)
    CONV="$TMP/node_modules/.bin/lv_font_conv"
fi

echo "[gen_font] lv_font_conv: $CONV"

# --symbols 需要的是**字符本身**, 不是码位。
# 注意: 不能用 `fold -w1` 拆字符 —— 它按**字节**切, 会把 UTF-8 中文切碎,
# lv_font_conv 收到乱码后会把中文全部丢掉 (实测: 只剩 95 个 ASCII 字形)。
SYMBOLS=$(python3 - "$ROOT/tools/font_charset.txt" <<'PY'
import sys
chars = set()
for line in open(sys.argv[1], encoding="utf-8"):
    line = line.strip()
    if not line or line.startswith("#"):
        continue
    chars.update(line)
chars.update(chr(c) for c in range(0x20, 0x7F))
sys.stdout.write("".join(sorted(chars)))
PY
)

for SIZE in $SIZES; do
    OUT="$ROOT/src/ui/fonts/ui_font_cn_${SIZE}.c"
    (cd "$TMP" && "$CONV" \
        --font "$TMP/subset.ttf" \
        --size "$SIZE" --bpp "$BPP" --format lvgl --lv-include lvgl.h \
        --no-compress --no-kerning --lv-font-name "ui_font_cn_${SIZE}" \
        --symbols "$SYMBOLS" \
        -o "$OUT")
    echo "[gen_font] wrote $OUT ($(wc -c < "$OUT") bytes)"
done

# ---------------------------------------------------------------------------
# 城市名**补充字库**（F9-3）
#
# 为什么单独切一个字库，而不是把 264 个城市字加进主字库:
#   往主字库加字会连带把**已有字形的抗锯齿位图重算**
#   (实测 12/16/20 三档各有 235/232/240 个旧字形位图变了)
#   → 所有用中文的页面像素全变 → 基准帧长期被打翻。
#   补充字库挂在 LVGL 的 font fallback 链上: 主字库一个字节不动,
#   已有文字渲染逐像素不变, 只有缺的那个字才走补充字库。
#
# 两个坑（都实测过）:
#   1. lv_font_conv 的 --font **必须给含全部字符的字体文件**:
#      拿只含 264 字的子集当 --font, 它会因为「字体里没有这些字」直接报错。
#      正确做法: --font 给「主字库 + 城市字」的合并子集,
#      --symbols 只传那 264 个城市字。
#   2. 因为 --symbols 少了, 生成出来的 line_height / base_line 会偏小
#      (12px 档是 13/2, 主库是 14/3; 16px 档是 ?/?, 主库是 20/5)
#      → 基线错位。**生成后必须把这两个值改成与主库一致**, 否则行与行对不齐。

CITY_CHARSET="$ROOT/tools/font_city_charset.txt"
CITY_SIZES="${CITY_SIZES:-12 16}"

if [ -f "$CITY_CHARSET" ]; then
    # 合并字符集 = 主字库字符集 + 城市字字符集（给 --font 用的完整子集）
    python3 - "$ROOT/tools/font_charset.txt" "$CITY_CHARSET" "$TMP/charset_all.txt" <<'PY'
import sys
out = set()
for path in sys.argv[1:3]:
    for line in open(path, encoding="utf-8"):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        out.update(line)
out.update(chr(c) for c in range(0x20, 0x7F))
open(sys.argv[3], "w", encoding="utf-8").write("".join(sorted(out)))
PY
    python3 "$ROOT/tools/subset_font.py" "$SRC_TTF" "$TMP/subset_plus.ttf" "$TMP/charset_all.txt"

    # --symbols 只要城市字
    CITY_SYMBOLS=$(python3 - "$CITY_CHARSET" <<'PY'
import sys
chars = set()
for line in open(sys.argv[1], encoding="utf-8"):
    line = line.strip()
    if not line or line.startswith("#"):
        continue
    chars.update(line)
sys.stdout.write("".join(sorted(chars)))
PY
)

    for SIZE in $CITY_SIZES; do
        OUT="$ROOT/src/ui/fonts/ui_font_city_${SIZE}.c"
        (cd "$TMP" && "$CONV" \
            --font "$TMP/subset_plus.ttf" \
            --size "$SIZE" --bpp "$BPP" --format lvgl --lv-include lvgl.h \
            --no-compress --no-kerning --lv-font-name "ui_font_city_${SIZE}" \
            --symbols "$CITY_SYMBOLS" \
            -o "$OUT")
        # 把 line_height / base_line 改成与**主库同档**一致（基线必须对齐）
        python3 - "$OUT" "$ROOT/src/ui/fonts/ui_font_cn_${SIZE}.c" <<'PY'
import re
import sys

city_path, main_path = sys.argv[1], sys.argv[2]
main = open(main_path, encoding="utf-8").read()
lh = re.search(r"\.line_height\s*=\s*(\d+)", main)
bl = re.search(r"\.base_line\s*=\s*(\d+)", main)
if not lh or not bl:
    sys.exit("gen_city_font: 主字库里读不到 line_height/base_line")
want_lh, want_bl = lh.group(1), bl.group(1)
src = open(city_path, encoding="utf-8").read()
src = re.sub(r"(\.line_height\s*=\s*)\d+", r"\g<1>" + want_lh, src, count=1)
src = re.sub(r"(\.base_line\s*=\s*)\d+", r"\g<1>" + want_bl, src, count=1)
open(city_path, "w", encoding="utf-8").write(src)
print("gen_city_font: %s line_height=%s base_line=%s (对齐主库)"
      % (city_path.rsplit("/", 1)[-1], want_lh, want_bl))
PY
        echo "[gen_font] wrote $OUT ($(wc -c < "$OUT") bytes)"
    done
fi

# 生成物自检 —— 字符集里每个字都必须在字库里有字形。
# 少了就是屏上空白（而且 CI 只编译不生成，不会有人发现）。
python3 - "$ROOT/tools/font_charset.txt" "$ROOT/src/ui/fonts" <<'PY'
import glob
import os
import re
import sys

charset_path, fonts_dir = sys.argv[1], sys.argv[2]
chars = set()
for line in open(charset_path, encoding="utf-8"):
    line = line.strip()
    if not line or line.startswith("#"):
        continue
    chars.update(line)
chars.update(chr(c) for c in range(0x20, 0x7F))
want = {ord(c) for c in chars}

files = sorted(glob.glob(os.path.join(fonts_dir, "ui_font_cn_*.c")))
if not files:
    sys.exit("gen_font: 字体目录里没有生成的字库")
bad = False
for path in files:
    with open(path, encoding="utf-8") as fp:
        src = fp.read()
    have = {int(m, 16) for m in re.findall(r"U\+([0-9A-Fa-f]{4,6})", src)}
    missing = sorted(want - have)
    if missing:
        bad = True
        print("gen_font: %s 缺 %d 个字形: %s"
              % (os.path.basename(path), len(missing),
                 "".join(chr(c) for c in missing[:20])))
    else:
        print("gen_font: %s 字形齐全 (%d 字)" % (os.path.basename(path), len(have)))
if bad:
    sys.exit("gen_font: 字库缺字 —— 先把字加进 font_charset.txt 再重新生成")
PY

# ---------------------------------------------------------------------------
# 阅读字库（F7-3：正文字库，**内置固件**，12px）
#
# 为什么单独一份：界面字库是**界面文案子集**（979 字）—— 界面够用，
#   但**书正文远远不够**（F7-2 走查实测：真书正文大面积渲染成方块）。
#   阅读字库 = GB2312 全部汉字 6763 + ASCII + 界面符号。
#
# 代价（实测密度 36~40 字节/字，12px 4bpp）：
#   位图 ~250KB + 字形描述 ~95KB ≈ **0.35MB**（app 分区 4MB，装得下；OTA 双槽各一份）。
#
# 只做 12px（产品定 2026-12-08）：目录/标题继续用界面字库。
#
# 用法: READ=1 tools/gen_font.sh        # 连同阅读字库一起生成（默认不生成，慢）
#
# ⚠️ 生成后必须把 line_height / base_line 改成与主库一致（12px 主库是 14/3）——
#    不然正文与界面文字的行距对不齐（同城市字库那个坑）。
READ_CHARSET="$ROOT/tools/font_charset_reading.txt"
READ_SIZES="${READ_SIZES:-12}"

if [ "${READ:-0}" = "1" ] && [ -f "$READ_CHARSET" ]; then
    python3 "$ROOT/tools/subset_font.py" "$SRC_TTF" "$TMP/reading.ttf" "$READ_CHARSET"
    READ_SYMBOLS=$(python3 - "$READ_CHARSET" <<'PYSYM'
import sys
chars = set()
for line in open(sys.argv[1], encoding="utf-8"):
    line = line.strip()
    if not line or line.startswith("#"):
        continue
    chars.update(line)
chars.update(chr(c) for c in range(0x20, 0x7F))
sys.stdout.write("".join(sorted(chars)))
PYSYM
    )
    for SIZE in $READ_SIZES; do
        OUT="$ROOT/src/ui/fonts/ui_font_read_${SIZE}.c"
        (cd "$TMP" && "$CONV" \
            --font "$TMP/reading.ttf" \
            --size "$SIZE" --bpp "$BPP" --format lvgl --lv-include lvgl.h \
            --no-compress --no-kerning --lv-font-name "ui_font_read_${SIZE}" \
            --symbols "$READ_SYMBOLS" \
            -o "$OUT")
        # 把 line_height / base_line 改成与**主库同档**一致（同城市字库那个坑）：
        # 不对齐的话正文行距会偏，基准帧也会被带偏。
        python3 - "$OUT" "$ROOT/src/ui/fonts/ui_font_cn_${SIZE}.c" <<'PYREAD'
import re
import sys

read_path, main_path = sys.argv[1], sys.argv[2]
main = open(main_path, encoding="utf-8").read()
lh = re.search(r"\.line_height\s*=\s*(\d+)", main)
bl = re.search(r"\.base_line\s*=\s*(\d+)", main)
if not lh or not bl:
    sys.exit("gen_reading_font: 主字库里读不到 line_height/base_line")
want_lh, want_bl = lh.group(1), bl.group(1)
src = open(read_path, encoding="utf-8").read()
src = re.sub(r"(\.line_height\s*=\s*)\d+", r"\g<1>" + want_lh, src, count=1)
src = re.sub(r"(\.base_line\s*=\s*)\d+", r"\g<1>" + want_bl, src, count=1)
open(read_path, "w", encoding="utf-8").write(src)
print("gen_reading_font: %s line_height=%s base_line=%s (对齐主库)"
      % (read_path.rsplit("/", 1)[-1], want_lh, want_bl))
PYREAD
        # 头文件（**不**手工维护）：固件用 __has_include 判断这份字库在不在
        cat > "$ROOT/src/ui/fonts/ui_font_read_${SIZE}.h" <<EOFHDR
/* 自动生成（tools/gen_font.sh）—— 阅读字库的对外声明，**不要手改**。 */
#ifndef ABBOT_UI_FONT_READ_${SIZE}_H
#define ABBOT_UI_FONT_READ_${SIZE}_H
#include "lvgl.h"
extern const lv_font_t ui_font_read_${SIZE};
#endif
EOFHDR
        echo "[gen_font] wrote $OUT ($(wc -c < "$OUT") bytes)"
    done
else
    if [ "${READ:-0}" = "1" ]; then
        echo "[gen_font] 跳过阅读字库（缺 $READ_CHARSET）"
    fi
fi
