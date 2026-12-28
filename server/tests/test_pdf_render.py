#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""扫描版 PDF 渲染测试（不调 AI）。

场景：老师发的作业 PDF 是图片版，没有文字层 —— 必须能逐页渲染成图再识别。
"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from app.pdf_render import render_pdf_pages  # noqa: E402

FAILS = []


def ck(name, ok, detail=""):
    print(("  PASS  " if ok else "  FAIL  ") + name + (("   " + detail) if not ok else ""))
    if not ok:
        FAILS.append(name)


def main() -> int:
    try:
        import pypdfium2 as pdfium
    except Exception as exc:  # noqa: BLE001
        print(f"  SKIP  pypdfium2 没装：{exc}")
        return 0

    print("=== 1) 空白 PDF 能逐页渲染 ===")
    doc = pdfium.PdfDocument.new()
    for _ in range(3):
        doc.new_page(595, 842)
    import io

    buf = io.BytesIO()
    doc.save(buf)
    raw = buf.getvalue()
    pages = render_pdf_pages(raw)
    ck("页数对得上", len(pages) == 3, str(len(pages)))
    ck("每页都是 JPEG 字节", all(p[:2] == b"\xff\xd8" for p in pages))
    ck("每页非空", all(len(p) > 500 for p in pages))

    print("=== 2) 页数上限 ===")
    doc2 = pdfium.PdfDocument.new()
    for _ in range(5):
        doc2.new_page(595, 842)
    buf2 = io.BytesIO()
    doc2.save(buf2)
    capped = render_pdf_pages(buf2.getvalue(), max_pages=2)
    ck("超过上限被截断", len(capped) == 2, str(len(capped)))

    print("=== 3) 坏文件给出可读报错 ===")
    try:
        render_pdf_pages(b"not a pdf at all")
        ck("坏 PDF 应报错", False)
    except Exception as exc:  # noqa: BLE001
        ck("坏 PDF 应报错", True, str(exc))

    if FAILS:
        print(f"\n失败 {len(FAILS)} 项")
        return 1
    print("\n全部通过")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
