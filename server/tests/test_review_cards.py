#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""复习卡纯逻辑测试（不调 AI、不需要网关）。"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from app import review_cards as rc  # noqa: E402
from app import main as main_mod  # noqa: E402
from app.pack_builder import CARD_LIMITS, build_pack  # noqa: E402

FAILS = []


def ck(name, ok, detail=""):
    print(("  PASS  " if ok else "  FAIL  ") + name + (("   " + detail) if not ok else ""))
    if not ok:
        FAILS.append(name)


def main() -> int:
    print("=== 1) 卡片归一 / 截断 ===")
    cards = rc.normalize_cards([
        {"q": "统计图怎么选", "ans": "看数据类型：类别比较用条形图，占比用扇形图，趋势用折线图", "chapter": "数据"},
        {"question": "", "answer": "没有正面"},
        {"question": "短", "answer": "a" * 2000, "hint": "忽略", "chapter": "c" * 100},
        "bad",
    ])
    # 空题干但背面有字的卡 → 用背面首行当正面（与 pack_builder 一致），只有非对象/全空才丢
    ck("坏卡被丢掉、空题有兜底", len(cards) == 3, str(len(cards)))
    ck("q/ans 别名归一", cards[0]["question"] == "统计图怎么选" and cards[0]["answer"].startswith("看数据"))
    ck("hint 一律清空", cards[0]["hint"] == "")
    long_card = [c for c in cards if len(c["answer"]) > 100][0]
    ck("answer 不超固件上限", len(long_card["answer"].encode("utf-8")) <= CARD_LIMITS["answer"])
    ck("chapter 不超固件上限", len(long_card["chapter"].encode("utf-8")) <= CARD_LIMITS["chapter"])
    ck("超长留省略号", long_card["answer"].endswith("…"))

    print("=== 2) 去重 / 质检过滤 ===")
    merged = rc.dedupe_cards([
        {"question": "圆心角 怎么算", "answer": "360×占比"},
        {"question": "圆心角怎么算", "answer": "360°乘以该部分所占百分比"},
        {"question": "   ", "answer": "空正面"},
        {"question": "样本估计", "answer": "用样本比例估计总体", "chapter": "抽样"},
    ])
    ck("按正面去重（忽略空白）", len(merged) == 2, str(len(merged)))
    ck("重复时保留更详尽的答案", merged[0]["answer"].startswith("360°"))
    kept = rc.filter_by_indices([{"question": "a"}, {"question": "b"}, {"question": "c"}], [0, 2, 5, "x"])
    ck("序号过滤（越界忽略）", [c["question"] for c in kept] == ["a", "c"])
    ck("非列表返回空", rc.filter_by_indices([{"question": "a"}], {"keep": 0}) == [])

    print("=== 3) 科目 / 标题 / 分块 ===")
    ck("从文件名识别历史", rc.infer_subject("三国两晋南北朝", ["初一历史第17周周末作业.pdf"]) == "历史")
    ck("从正文识别数学", rc.infer_subject("数学 统计图的选择 课时分层作业", ["a.pdf"]) == "数学")
    ck("手填优先", rc.infer_subject("数学", ["历史.pdf"], "物理") == "物理")
    ck("都认不出→综合", rc.infer_subject("一些内容", ["a.pdf"]) == "综合")
    ck("标题取文件名", rc.infer_title(["第17周 周末作业.pdf"]) == "第17周 周末作业")
    ck("手填标题优先", rc.infer_title(["a.pdf"], "单元检测") == "单元检测")
    chunks = rc.split_chunks("行一\n" * 1000, limit=100)
    ck("分块不丢字且不超限", "".join(chunks).count("行一") == 1000 and all(len(c) <= 100 for c in chunks))

    print("=== 4) 综合合并 / 拆包 ===")
    weeks = [[{"question": "知识点A", "answer": "答A", "chapter": "第一单元"},
              {"question": "知识点B", "answer": "答B", "chapter": "第一单元"}],
             [{"question": "知识点A", "answer": "答A更详细说明", "chapter": "第一单元"},
              {"question": "知识点C", "answer": "答C", "chapter": "第二单元"}]]
    merged2 = rc.merge_week_cards(weeks)
    ck("跨周合并去重", len(merged2) == 3, str(len(merged2)))
    ck("合并保留更详尽的答案", merged2[0]["answer"] == "答A更详细说明")
    one = rc.split_packs(merged2[:5])
    ck("≤128 张不拆包", len(one) == 1 and len(one[0]["cards"]) == 3)

    big = []
    for i in range(150):
        big.append({"question": "一-%03d" % i, "answer": "x", "chapter": "第一单元"})
    for i in range(100):
        big.append({"question": "二-%03d" % i, "answer": "x", "chapter": "第二单元"})
    for i in range(20):
        big.append({"question": "无-%03d" % i, "answer": "x", "chapter": ""})
    parts = rc.split_packs(big, max_count=128)
    # 第一单元 150 张 → 2 包（128+22）；第二单元 100 张 → 1 包；空章节 20 张 → 综合 1 包
    ck("超 128 张按章节拆包", len(parts) == 4, str(len(parts)))
    ck("拆包不丢卡", sum(len(p["cards"]) for p in parts) == len(big))
    ck("每包不超上限", all(len(p["cards"]) <= 128 for p in parts))
    labels = [p["chapter"] for p in parts]
    ck("章节归组正确", labels == ["第一单元", "第一单元", "第二单元", "综合"], str(labels))
    ck("章节内再拆带份数", parts[0]["parts"] == 2 and parts[1]["part"] == 2)
    big_titles = [c["question"] for p in parts for c in p["cards"]]
    ck("顺序保持", big_titles[:3] == ["一-000", "一-001", "一-002"])
    nm = rc.pack_display_name("历史", "第二单元", 1, 2, kind="composite")
    ck("拆包名字带份数", nm == "历史·第二单元 (1/2)", nm)
    ck("周包名字", rc.pack_display_name("数学", "", 1, 1, kind="week", title="第17周") == "数学·第17周")

    print("=== 5) 模型 JSON 解析 ===")
    ck("代码围栏", rc.extract_json("```json\n[1,2]\n```") == [1, 2])
    ck("前后废话", rc.extract_json("好的：[{\"a\":1}] 完成") == [{"a": 1}])

    print("=== 6) 与固件契约对齐（真实打包） ===")
    built = build_pack(
        pack_id="wk-test-1",
        name="历史·第17周",
        cards=merged2,
        key_type="demo",
        device_secret_hex=None,
    )
    import json as _json
    meta = _json.loads(built["meta.json"].decode("utf-8"))
    ck("meta ≤ 511 字节", len(built["meta.json"]) <= 511)
    ck("卡片数正确", meta.get("card_count") == 3)
    src = _json.loads(built["source.json"].decode("utf-8"))
    ck("source.json 保留卡片", len(src) == 3)

    print("=== 7) 作业答案过滤 / 看图出卡解析 / 文件哈希 ===")
    kept, dropped = rc.filter_answer_leaks([
        {"question": "三国政权分别由谁建立", "answer": "曹丕、刘备、孙权"},
        {"question": "第3题选什么", "answer": "第3题选B"},
        {"question": "某知识点", "answer": "故选C"},
    ])
    ck("带答案的卡被丢", len(kept) == 1 and dropped == 2, f"{len(kept)}/{dropped}")
    ck("正常卡不受影响", kept and kept[0]["question"] == "三国政权分别由谁建立")
    cards_parsed, subj = rc.parse_scan_page_result(
        {"subject": "历史", "cards": [{"question": "q", "answer": "a"}]}
    )
    ck("看图出卡对象形状", len(cards_parsed) == 1 and subj == "历史")
    cards_plain, subj2 = rc.parse_scan_page_result([{"question": "q2", "answer": "a2"}])
    ck("兼容纯数组形状", len(cards_plain) == 1 and subj2 == "")
    ck("文件哈希稳定", rc.file_digest(b"abc") == rc.file_digest(b"abc"))
    ck("不同文件哈希不同", rc.file_digest(b"abc") != rc.file_digest(b"abd"))

    print("=== 7) Word 文档兼容（2026-12-29）===")
    ck("docx 在允许的后缀里", ".docx" in rc.REVIEW_DOC_SUFFIXES, str(rc.REVIEW_DOC_SUFFIXES))
    # 造一个最小 docx：一个段落 + 一张小图（图标，应被跳过）+ 一张大图（应被挑出）
    import io
    import zipfile
    import struct
    import zlib as _zlib

    def _png(w, h, noisy=False):
        def chunk(t, d):
            c = t + d
            return struct.pack(">I", len(d)) + c + struct.pack(">I", _zlib.crc32(c) & 0xFFFFFFFF)
        ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
        if noisy:
            # 噪声图：压缩后仍然够大（>8KB），才过得了「够大才值得丢视觉」这道闸
            import random
            rnd = random.Random(7)
            rows = []
            for _ in range(h):
                rows.append(b"\x00" + bytes(rnd.randrange(256) for _ in range(w * 3)))
            raw = b"".join(rows)
        else:
            raw = b"".join(b"\x00" + b"\xff\x00\x00" * w for _ in range(h))
        return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr)
                + chunk(b"IDAT", _zlib.compress(raw)) + chunk(b"IEND", b""))

    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as zf:
        zf.writestr("word/document.xml",
                   "<?xml version='1.0' encoding='UTF-8'?>"
                   "<w:document xmlns:w='http://schemas.openxmlformats.org/wordprocessingml/2006/main'>"
                   "<w:body><w:p><w:r><w:t>Unit5 Fun Clubs Revision</w:t></w:r></w:p></w:body></w:document>")
        zf.writestr("word/media/small.png", _png(32, 32))
        zf.writestr("word/media/big.png", _png(400, 300, noisy=True))
    docx_bytes = buf.getvalue()
    imgs = main_mod._review_docx_images(docx_bytes)
    ck("小图标被跳过、大图被挑出", len(imgs) == 1 and len(imgs[0][0]) > 8000, str([len(d) for d, _ in imgs]))
    txt = main_mod.clean_content(docx_bytes, ".docx")
    ck("docx 文本能抽出来", "Unit5" in txt, txt[:60])

    print()
    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("ALL PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
