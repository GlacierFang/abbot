#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""扫描版 PDF 渲染 —— 把 PDF 每页渲染成 JPEG 字节。

背景（2026-12-28）：老师发的作业 PDF 常常是图片/扫描版，没有文字层，
clean_content 取不到字。只能把每页渲染成图，再交给视觉模型识别。

用 vendor 里的 pypdfium2（pdfium）；缺依赖时抛 BookCleanError。
单独成模块是为了不把 fastapi 拖进单元测试。
"""

from typing import List

from app.book_cleaner import BookCleanError

PDF_MAX_PAGES = 30


def render_pdf_pages(raw: bytes, max_side: int = 1600, max_pages: int = PDF_MAX_PAGES) -> List[bytes]:
    """PDF 字节 → 每页一张 JPEG（列表）。

    - max_side：渲染后的最长边像素（默认 1600，手机拍的大图缩到这个尺寸
      视觉模型不会超时）
    - max_pages：最多渲染多少页（防止几十页的 PDF 把机器跑满）
    """
    try:
        import pypdfium2 as pdfium
    except Exception as exc:  # noqa: BLE001
        raise BookCleanError("缺少 PDF 渲染依赖 pypdfium2，无法识别扫描版 PDF") from exc

    try:
        doc = pdfium.PdfDocument(raw)
    except Exception as exc:  # noqa: BLE001
        raise BookCleanError(f"PDF 打不开：{exc}") from exc

    pages: List[bytes] = []
    try:
        total = len(doc)
        for index in range(min(total, max_pages)):
            page = doc[index]
            width, height = page.get_size()
            longest = max(float(width), float(height)) or 1.0
            scale = max(0.6, min(max_side / longest, 4.0))
            image = page.render(scale=scale).to_pil().convert("RGB")
            import io

            buf = io.BytesIO()
            image.save(buf, format="JPEG", quality=85, optimize=True)
            pages.append(buf.getvalue())
    finally:
        try:
            doc.close()
        except Exception:  # noqa: BLE001
            pass

    if not pages:
        raise BookCleanError("PDF 里没有可渲染的页面")
    return pages
