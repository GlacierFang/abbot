#!/usr/bin/env python3
"""检查固件源码里**上屏文案**用到的中文字符是否都在**字库**里。

只看字符串字面量里的字符 —— 注释里的汉字不会显示到屏幕上，不需要进字库。

查两件事（都缺就报）：
  1. 字在 tools/font_charset.txt 里吗？—— 没在，说明该加进裁剪清单。
  2. 字在**已生成的字库 .c 文件**里吗？—— 没在，说明加了清单但**忘了重新生成字库**，
     真机上那个字会显示成空白方框（编译期完全查不出来）。

第 2 条是血泪教训：字库是手工维护 + 手工生成的，
「改了 charset 但没跑 gen_font.sh」这一步没有任何门禁能拦住。

用法：python3 tools/check_charset.py
缺字会逐个列出来（带出处文件:行）。
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CHARSET = os.path.join(ROOT, "tools", "font_charset.txt")

# 只需要扫 UI 层与提示文案（其它目录是协议/文档，不上屏）
SCAN_DIRS = [os.path.join(ROOT, "src", "ui")]

CJK = re.compile(r"[　-〿㐀-䶿一-鿿＀-￯]")

have = set()
for line in open(CHARSET, encoding="utf-8"):
    line = line.rstrip("\n")
    if not line or line.startswith("#"):
        continue
    have.update(line)


def load_font_symbols():
    """从**已生成的字库 .c 文件**里读出实际存在的字符。

    为什么不直接信 charset.txt：charset 是**清单**，字库 .c 是**产物**。
    两者可能不同步（改了清单忘了生成）—— 那正是真机白屏方框的来源。
    """
    syms = set()
    fonts_dir = os.path.join(ROOT, "src", "ui", "fonts")
    for name in sorted(os.listdir(fonts_dir)):
        if not name.startswith("ui_font_") or not name.endswith(".c"):
            continue
        if "read_12" in name:
            continue  # 阅读字库是独立字集，不参与界面文案检查
        with open(os.path.join(fonts_dir, name), encoding="utf-8") as fp:
            m = re.search(r"--symbols (.*?) -o", fp.read(), re.S)
        if m:
            syms.update(m.group(1))
    return syms


font_syms = load_font_symbols()


def strip_comments(text):
    """去掉 // 与 /* */ 注释，保留字符串字面量内容。"""
    out = []
    i = 0
    n = len(text)
    in_str = False
    while i < n:
        c = text[i]
        if in_str:
            if c == "\\":
                out.append(text[i:i + 2])
                i += 2
                continue
            if c == '"':
                in_str = False
            out.append(c)
            i += 1
            continue
        if c == '"':
            in_str = True
            out.append(c)
            i += 1
            continue
        if c == "'":
            # 字符字面量：里面可能有 '"'，必须整段跳过
            out.append(c)
            i += 1
            while i < n:
                if text[i] == "\\":
                    out.append(text[i:i + 2])
                    i += 2
                    continue
                out.append(text[i])
                if text[i] == "'":
                    i += 1
                    break
                i += 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            while i < n and text[i] != "\n":
                i += 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            i += 2
            while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                i += 1
            i += 2
            continue
        out.append(c)
        i += 1
    return "".join(out)


missing = {}   # 字体里也没有 —— 真缺字，必须加
list_gap = {}  # 字体里有、清单里没有 —— 只是清单没同步
used = {}  # 全部用到的字（用于查「字库没同步」）
scanned = 0
for d in SCAN_DIRS:
    for dirpath, _dirs, files in os.walk(d):
        if os.path.basename(dirpath) == "fonts":
            continue
        for f in files:
            if not f.endswith((".c", ".cpp", ".h")):
                continue
            path = os.path.join(dirpath, f)
            scanned += 1
            raw = open(path, encoding="utf-8").read()
            text = strip_comments(raw)
            # 只看字符串字面量
            for lit in re.findall(r'"((?:[^"\\]|\\.)*)"', text):
                for ch in CJK.findall(lit):
                    used.setdefault(ch, []).append(os.path.relpath(path, ROOT))
                    # **以字体产物为准**：清单只是提醒，真正的判据是
                    # 「已生成的 .c 里有没有这个字形」。
                    # 清单和产物不同步时（历史上出现过：字库扩到
                    # GB2312 一级，清单没跟着扩），按清单判会误报缺字，
                    # 而屏上其实画得出来。
                    if ch not in have and ch not in font_syms:
                        missing.setdefault(ch, []).append(
                            os.path.relpath(path, ROOT))
                    elif ch not in have:
                        list_gap.setdefault(ch, []).append(
                            os.path.relpath(path, ROOT))

# 再查一次：字在清单里、但**不在已生成的字库 .c 里** ——
# 说明改了 charset 却忘了跑 tools/gen_font.sh。
#
# ⚠️ 这里要从**全部用到的字**里筛，不是从 missing 里筛：
#    missing 是「不在 charset 里」的那批，「在 charset 但字库没生成」
#    的字压根不在 missing 里 —— 从 missing 筛永远筛不到。
not_in_font = {}
for ch, locs in used.items():
    if ch in have and ch not in font_syms:
        not_in_font[ch] = locs

if list_gap:
    print("提示：%d 个字在字库里但不在清单里（不影响上屏，建议跑一次同步）" % len(list_gap))

if not missing and not not_in_font:
    print("charset OK: %d 个文件, 上屏文案无缺字（字库已同步）" % scanned)
    sys.exit(0)

rc = 0
if missing:
    print("charset 缺字 %d 个（要加进 tools/font_charset.txt）:" % len(missing))
    for ch in sorted(missing):
        print("  %r  %s" % (ch, ", ".join(sorted(set(missing[ch]))[:3])))
    rc = 1
if not_in_font:
    print("\n字库未同步 %d 个（字符已在 charset.txt，但字库 .c 里没有 —— "
          "忘了跑 tools/gen_font.sh？真机上会显示空白方框）:" % len(not_in_font))
    for ch in sorted(not_in_font):
        print("  %r  %s" % (ch, ", ".join(sorted(set(not_in_font[ch]))[:3])))
    rc = 1
sys.exit(rc)
