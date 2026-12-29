#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""两条拆解链路的核心逻辑测试（不需要网关、不调 AI）。

覆盖：
  * 电子书：txt(GBK) / epub(属性顺序反转) / docx / 章节表字节偏移
  * 学科卡：parse_source_text 各种讲义写法
  * AI 返回解析：代码围栏、前后废话、数组/对象
"""

import io
import sys
import time
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from app.book_cleaner import (  # noqa: E402
    _build_toc,
    _merge_pdf_paragraphs,
    _fix_pdf_text,
    _is_outlined_line,
    _toc_to_bytes,
    clean_content,
)
from app.pack_builder import parse_source_text  # noqa: E402

FAILS = []


def ck(name, ok, detail=""):
    print(("  PASS  " if ok else "  FAIL  ") + name + (("   " + detail) if not ok else ""))
    if not ok:
        FAILS.append(name)


def make_epub(href_first: bool) -> bytes:
    """造一个最小 EPUB；href_first=True 时让 href 出现在 id 之前。"""
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as zf:
        zf.writestr(
            "META-INF/container.xml",
            '<?xml version="1.0"?><container><rootfiles>'
            '<rootfile full-path="OEBPS/content.opf"/></rootfiles></container>',
        )
        if href_first:
            items = (
                '<item href="a.xhtml" id="c1" media-type="application/xhtml+xml"/>',
                '<item href="b.xhtml" id="c2" media-type="application/xhtml+xml"/>',
            )
        else:
            items = (
                '<item id="c1" href="a.xhtml" media-type="application/xhtml+xml"/>',
                '<item id="c2" href="b.xhtml" media-type="application/xhtml+xml"/>',
            )
        zf.writestr(
            "OEBPS/content.opf",
            '<?xml version="1.0"?><package><manifest>' + "".join(items) +
            '</manifest><spine><itemref idref="c1"/><itemref idref="c2"/></spine></package>',
        )
        zf.writestr("OEBPS/a.xhtml", "<html><body><h1>第一章 开始</h1><p>甲段落</p></body></html>")
        zf.writestr("OEBPS/b.xhtml", "<html><body><h1>第二章 继续</h1><p>乙段落</p></body></html>")
    return buf.getvalue()


def make_docx() -> bytes:
    W = "http://schemas.openxmlformats.org/wordprocessingml/2006/main"
    body = (
        f'<w:p><w:r><w:t>第一章 测试</w:t></w:r></w:p>',
        f'<w:p><w:r><w:t>正文一段</w:t></w:r></w:p>',
    )
    xml = f'<?xml version="1.0"?><w:document xmlns:w="{W}"><w:body>' + "".join(body) + '</w:body></w:document>'
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as zf:
        zf.writestr("word/document.xml", xml)
    return buf.getvalue()


def main() -> int:
    print("=== 1) txt（GBK 编码）===")
    txt = clean_content("第一章 开头\n正文内容\n第二章 后面\n更多正文".encode("gb18030"), ".txt")
    ck("GBK 能解码", "第一章 开头" in txt, txt[:40])
    ck("章节识别", len(_build_toc(txt)) == 2, str(_build_toc(txt)))

    print("=== 2) epub（id/href 顺序反转）===")
    epub = clean_content(make_epub(href_first=True), ".epub")
    ck("两章都读到", "第一章" in epub and "第二章" in epub, epub[:60])
    ck("spine 顺序正确", epub.index("第一章") < epub.index("第二章"), epub[:60])
    ck("段落保留", "甲段落" in epub and "乙段落" in epub, epub[:80])

    print("=== 3) epub（正常顺序，回归）===")
    epub2 = clean_content(make_epub(href_first=False), ".epub")
    ck("正常顺序照旧", "第一章" in epub2 and "第二章" in epub2)

    print("=== 4) docx ===")
    docx = clean_content(make_docx(), ".docx")
    ck("docx 正文", "正文一段" in docx, docx[:60])

    print("=== 5) 章节表字节偏移 ===")
    text = "第一章 甲\n正文\n第二章 乙\n结尾"
    toc = _build_toc(text)
    ck("章节数", len(toc) == 2, str(toc))
    ck("偏移为字节", toc[1]["offset"] == len(text[:text.index("第二章")].encode("utf-8")), str(toc))
    ck("偏移能定位", text.encode("utf-8")[toc[1]["offset"]:].decode("utf-8").startswith("第二章"), "")
    lines = _toc_to_bytes(toc).decode("utf-8").strip().split("\n")
    ck("toc 每行 标题|偏移", all("|" in ln for ln in lines) and len(lines) == 2, str(lines))

    print("=== 5b) 中式分卷标题（《浮生六记》实测）===")
    from app.book_cleaner import _is_chapter_title as _ich
    ck("【卷一】　闺房记乐", _ich("【卷一】　闺房记乐"), "")
    ck("【五】　中山记历", _ich("【五】　中山记历"), "")
    ck("白话版分界", _ich("闺房记乐白话版"), "")
    ck("单行序", _ich("序"), "")
    ck("目录页不是章节", not _ich("目录"), "")
    ck("【点批】不算章节", not _ich("【点批】"), "")
    toc2 = _build_toc("序" + chr(10) + "【卷一】　甲" + chr(10) + "正文" + chr(10) + "闺房记乐白话版" + chr(10) + "译文")
    ck("中式标题进 toc", len(toc2) == 3, str(toc2))
    ck("toc 里没有目录行噪音", all("白话版" not in t["title"] or "【" not in t["title"] for t in toc2), str(toc2))

    print("=== 6) 大书章节表性能（O(n) 回归）===")
    big = "\n".join(f"第{i}章 标题\n" + "正文" * 200 for i in range(1, 1201))
    t0 = time.time()
    big_toc = _build_toc(big)
    cost = time.time() - t0
    ck(f"1200 章耗时 < 1s（实测 {cost:.2f}s）", cost < 1.0, f"{cost:.2f}s")
    ck("大书偏移仍正确", big.encode("utf-8")[big_toc[5]["offset"]:].decode("utf-8").startswith("第6章"), "")

    print("=== 7) PDF 抢救函数 ===")
    outlined = "第第第第第第 11 章章章章章章"  # 真实描边字形态（6 遍重绘）
    ck("描边字判定", _is_outlined_line(outlined), outlined)
    fixed = _fix_pdf_text("小小小王王王子子子\nnormal line\n(cid:12)noise\n/G01/G02")
    ck("折叠描边", "小王" in fixed or "小王子" in fixed, fixed)
    ck("去掉 cid 噪声", "(cid:" not in fixed, fixed)
    ck("去掉页眉标记", "/G01" not in fixed, fixed)
    ck("普通行不动", "normal line" in fixed, fixed)

    print("=== 8) 讲义 → 卡片（标签形态）===")
    cards = parse_source_text(
        "问题: 鸡兔同笼怎么解？\n答案: 设未知数列方程\n提示: 先假设全是鸡\n\n问题: 勾股定理\n答案: a²+b²=c²"
    )
    ck("两张卡", len(cards) == 2, str(len(cards)))
    ck("题干正确", cards[0]["question"].startswith("鸡兔同笼"), str(cards[0]))
    ck("答案正确", "方程" in cards[0]["answer"], str(cards[0]))
    ck("提示正确", "假设全是鸡" in cards[0]["hint"], str(cards[0]))

    print("=== 9) 讲义 → 卡片（无标签兜底）===")
    cards2 = parse_source_text("什么是光合作用\n植物把光能转成化学能")
    ck("无标签也出卡", len(cards2) >= 1, str(len(cards2)))
    ck("首行当题干", "光合作用" in cards2[0]["question"], str(cards2[0]))

    print("=== 10) 空输入不崩 ===")
    ck("空文本 → 空列表", parse_source_text("") == [], "")
    ck("纯空白 → 空列表", parse_source_text("   \n\n  ") == [], "")

    print("=== 11) PDF 栏宽断行 → 段落合并（2026-12-28）===")
    # 复现真机症状：一句话跨两行，设备端再折一次 -> 孤字行 + 拦腰截断
    raw_pdf_lines = [
        "我请孩子们原谅我把这本书献给了一个大人 我有一个很重\n",
        "要的理由\n",
        "\n",
        "这个大人是我在世界上最好的朋友\n",
    ]
    merged = _merge_pdf_paragraphs([(l.strip(), l.endswith(" ")) for l in raw_pdf_lines])
    ck("跨行同段合并", any("很重要" in l and "要的理由" in l for l in merged), str(merged))
    ck("空行仍是段界", "" in merged, str(merged))
    ck("段末标点断开",
       _merge_pdf_paragraphs([("他说完了。", False), ("下一段", False)]) == ["他说完了。", "下一段"],
       str(_merge_pdf_paragraphs([("他说完了。", False), ("下一段", False)])))
    ck("标题独立成行",
       _merge_pdf_paragraphs([("第 11 章", False), ("正文开始", False)]) == ["第 11 章", "正文开始"],
       str(_merge_pdf_paragraphs([("第 11 章", False), ("正文开始", False)])))
    ck("中文之间不插空格",
       _merge_pdf_paragraphs([("他什么都能懂", False), ("甚至给孩子们", False)]) == ["他什么都能懂甚至给孩子们"],
       str(_merge_pdf_paragraphs([("他什么都能懂", False), ("甚至给孩子们", False)])))
    ck("英文之间要空格",
       _merge_pdf_paragraphs([("Antoine", False), ("Exupery", False)]) == ["Antoine Exupery"],
       str(_merge_pdf_paragraphs([("Antoine", False), ("Exupery", False)])))

    print()
    print("RESULT:", "ALL PASS" if not FAILS else ("FAILED: " + ", ".join(FAILS)))
    return 0 if not FAILS else 1


if __name__ == "__main__":
    sys.exit(main())