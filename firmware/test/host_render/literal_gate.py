#!/usr/bin/env python3
"""真机专用源文件的行级字面量关卡。

背景：host 构建不编译 src/hal/*.cpp 等真机文件（它们依赖 Arduino / ESP-IDF 头），
这类文件里的语法错误只有 CI 的 PlatformIO 构建能发现。
其中一个具体、常见的事故是：字符串里的转义被写坏，反斜杠丢失，
于是字符串被换行劈成两半——编译器报 "missing terminating \" character"。
2026-12-13 就这样让 CI 红了一次，而本地两条门禁全绿。

本脚本只做一件很窄的事：逐行扫描，判断该行结束时是否仍停在字符串字面量里。
它维护跨行的块注释状态，正确识别字符字面量与注释里的引号，不误报。
不依赖任何头文件，几毫秒跑完。
"""
import sys
from pathlib import Path

ROOTS = ["src", "include"]
EXTS = ("*.c", "*.cpp", "*.h", "*.hpp")

BACKSLASH = chr(92)
DQ = chr(34)
SQ = chr(39)


def scan_line(line, in_block):
    """返回 (是否在字符串中途结束, 行尾是否处于块注释中)。"""
    i = 0
    n = len(line)
    in_str = False
    in_chr = False
    while i < n:
        ch = line[i]
        nxt = line[i + 1] if i + 1 < n else ""
        if in_block:
            if ch == "*" and nxt == "/":
                in_block = False
                i += 2
                continue
            i += 1
            continue
        if in_str:
            if ch == BACKSLASH:
                i += 2
                continue
            if ch == DQ:
                in_str = False
            i += 1
            continue
        if in_chr:
            if ch == BACKSLASH:
                i += 2
                continue
            if ch == SQ:
                in_chr = False
            i += 1
            continue
        if ch == "/" and nxt == "/":
            break
        if ch == "/" and nxt == "*":
            in_block = True
            i += 2
            continue
        if ch == DQ:
            in_str = True
            i += 1
            continue
        if ch == SQ:
            in_chr = True
            i += 1
            continue
        i += 1
    return in_str, in_block


def main():
    failures = []
    for root in ROOTS:
        base = Path(root)
        if not base.exists():
            continue
        for ext in EXTS:
            for path in sorted(base.rglob(ext)):
                try:
                    text = path.read_text(encoding="utf-8")
                except UnicodeDecodeError:
                    continue
                in_block = False
                for lineno, line in enumerate(text.splitlines(), 1):
                    in_str, in_block = scan_line(line, in_block)
                    if in_str:
                        failures.append((path, lineno, line.strip()[:120]))
    if failures:
        for path, lineno, line in failures:
            print(f"{path}:{lineno}: 字符串未在这一行内闭合: {line}", file=sys.stderr)
        print(f"字面量关卡失败：{len(failures)} 处", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
