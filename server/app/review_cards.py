# -*- coding: utf-8 -*-
"""
app/review_cards.py —— 学科卡「复习模式」的纯逻辑层。

设计（docs/abbot-学科卡复习模式设计-2026-12-28.md）：
  * 输入：老师发的 PDF/图片（先提取成文字）或手工粘贴的文字
  * 产出：知识点/方法/易错点卡（question=正面回忆线索，answer=背面精炼解释）
  * 只提取、不发挥：卡片必须能由原文支撑（生成后由模型再质检一轮）
  * 固件不动 → 严格守住现有字段上限（question 383B / answer 511B / chapter 31B）
  * 周包自动下发；综合包按「科目 + 时间范围」手动合并（>128 张按章节拆包）

本模块不依赖 FastAPI / main.py，方便单测。
"""

from __future__ import annotations

import hashlib
import json
import re
from typing import Any, Dict, List, Sequence, Tuple

from app.pack_builder import CARD_LIMITS, CARDS_MAX_COUNT, trim_with_mark

# ================================================================ 常量

#: 单次送给模型的原文上限（与 main.AI_INPUT_MAX_CHARS 同量级；超了分块）。
CHUNK_CHARS = 30000

#: 一次上传所有文件提取出的总文字上限。
MAX_SOURCE_CHARS = 90000

#: 质检时原文最多带这么多字（太长会浪费 token；按块生成时本来就带对应块）。
VERIFY_SOURCE_CHARS = 16000

#: 上传资料允许的后缀。
REVIEW_PDF_SUFFIXES = (".pdf",)
REVIEW_IMAGE_SUFFIXES = (".png", ".jpg", ".jpeg", ".webp")
REVIEW_TEXT_SUFFIXES = (".txt", ".md")
#: Word 文档（老师发的学案/讲义常见格式）。
#: 文本走 book_cleaner 的 docx 解析（纯标准库），内嵌大图另走「看图出卡」。
REVIEW_DOC_SUFFIXES = (".docx",)

#: 从文件名/正文里识别科目的关键词（顺序有意义：长的先匹配）。
SUBJECT_KEYWORDS = (
    "道德与法治",
    "思想政治",
    "语文",
    "数学",
    "英语",
    "物理",
    "化学",
    "生物",
    "历史",
    "地理",
    "政治",
    "科学",
)

#: 默认科目（实在看不出时）。
DEFAULT_SUBJECT = "综合"

#: 答案泄漏的特征（卡片里不该出现「选B」这种作业答案）。命中就丢掉这张卡。
ANSWER_LEAK_PATTERNS = (
    re.compile(r"第\s*\d+\s*题[^。；;]{0,6}(答案|选)"),
    re.compile(r"(正确答案|标准答案|答案|故选|应选)\s*[:：是为]?\s*[ABCD]"),
    re.compile(r"选\s*[ABCD](?![ABCDa-z一-鿿])"),
)

# ================================================================ 提示词

#: 复习卡生成提示词（学科无关；只提取、不发挥、不出作业答案）。
REVIEW_CARDS_PROMPT = (
    "你是复习卡整理助手。把用户提供的学习资料（作业卷、讲义、笔记或章节内容）"
    "整理成便于离线抽认的复习卡片。\n"
    "只输出 JSON 数组，不要任何解释文字。每个元素：\n"
    '{"id":"c001","question":"正面回忆线索","answer":"背面精炼解释","chapter":"单元或章节名，看不出来就空字符串"}\n'
    "硬性要求：\n"
    "1. 只提取资料中实际出现的知识点、方法、易错点，不得编造，不得补充资料以外的内容。\n"
    "2. 正面（question）是能唤起回忆的提问或知识点标题，不照抄整道题；"
    "背面（answer）是准确精炼的解释或要点。\n"
    "3. 离开图片/统计图/示意图就理解不了的题目不要做卡；"
    "可以只提炼其中能脱离原图独立成立的通用方法。\n"
    "4. 只写知识点和方法，不要输出作业答案（例如「第3题选B」这类不要）。\n"
    "5. 一张卡只讲一个点，不要重复。\n"
    "5b. 如果资料里出现**一整组同类条目**（例如连续十几个单词填空、短语翻译、"
    "同一类题型的空），不要逐条出卡 —— 逐条搬运等于把原题抄一遍，复习时没有价值。"
    "改为按类别归纳成 1~3 张组卡：讲清这一组的共同规律/用法，配 2~3 个代表例词。\n"
    "6. 长度控制：question 不超过 60 个汉字，answer 不超过 120 个汉字（超了会被截断）。\n"
    "7. 数量按资料信息量来：一般 15~40 张，最多 60 张；内容少就少做。\n"
    "只输出 JSON 数组。"
)

#: 质检提示词：只保留原文能支撑的卡，输出通过的序号数组。
VERIFY_CARDS_PROMPT = (
    "你是复习卡质检员。下面给你一份资料原文和一组候选复习卡片（JSON）。\n"
    "逐张检查：这张卡的知识点是否能在原文中找到直接依据；是否有原文没有的信息（编造/超纲）；"
    "是否依赖原文里不存在的图或数据。\n"
    "只输出通过检查的卡片序号（从 0 开始）组成的 JSON 数组，例如 [0,2,3]；"
    "一张都不通过就输出 []。不要输出解释，不要改写卡片。"
)

#: 图片 OCR 提示词（作业/讲义/试卷转文字）。
OCR_IMAGE_PROMPT = (
    "请逐字转写这张图片（作业、讲义或试卷）里的全部文字。要求：\n"
    "1. 按原顺序输出，保留题号、选项（A/B/C/D）、标题、分值等。\n"
    "2. 表格用文字行表达；统计图、示意图等无法转写的内容用【图】标注，不要猜测图里的数据。\n"
    "3. 不要解题，不要输出答案，不要加任何说明或总结。\n"
    "4. 如果图片里没有任何文字，只输出「【无文字】」。"
)

#: 扫描版 PDF 的「看图直接出卡」提示词。
#: 为什么不用「先 OCR 转文字再出卡」：整页作业转写几千字，模型要吐很久，
#: 常常慢到超时；而我们要的本来就不是逐字稿，是这一页的知识点 ——
#: 直接看图出卡更快、也更准（卡片天生就以这一页为依据，不存在编造空间）。
SCAN_PAGE_CARDS_PROMPT = (
    "你是复习卡整理助手。用户给你的是学生作业/试卷的其中一页图片。\n"
    "请读懂这一页，抽出这一页涉及的知识点，做成写完作业后用来复习的卡片。\n"
    "只输出一个 JSON 对象，不要任何解释文字：\n"
    '{"subject":"这一页所属的科目（从内容判断，看不出来就空字符串）",'
    '"cards":[{"question":"正面回忆线索","answer":"背面精炼解释",'
    '"chapter":"单元或章节名，看不出来就空字符串"}]}\n'
    "硬性要求：\n"
    "1. 只写这一页真正出现的内容，不要凭教材补充页面上没有的东西。\n"
    "2. 正面（question）是一句能自问自答的提问或知识点标题，不照抄整道题的题干。\n"
    "3. 背面（answer）是准确精炼的解释或要点，必要时点出易错提醒。\n"
    "4. 依赖图片才能看懂的题（看图填空、看图选择、读材料答题）不要单独出卡；"
    "可以提炼其中用文字就能说清的知识点或方法。\n"
    "5. 不要输出作业答案（例如「第3题选B」这类不要）。\n"
    "6. 一张卡只讲一个点，不要重复。\n"
    "7. 长度控制：question 不超过 40 个汉字，answer 不超过 120 个汉字（超了会被截断）。\n"
    "8. 数量按这一页的信息量来：一般 4~12 张；这一页没多少知识点就少做。\n"
    "只输出 JSON 对象。"
)

#: 综合复习包用的「归并」提示词：把多周的卡合并成一份更精炼的卡组。
CONSOLIDATE_CARDS_PROMPT = (
    "你是复习卡编辑。下面是同一科目的多张复习卡（来自若干周作业）。\n"
    "请合并整理成一份更精炼、更好复习的卡组。只输出 JSON 数组，不要解释文字。\n"
    '每个元素：{"question":"正面回忆线索","answer":"背面精炼解释","chapter":"单元或章节名"}\n'
    "要求：\n"
    "1. 讲同一个知识点的卡合并成一张，保留最准确、最完整的解释。\n"
    "2. 删掉重复的、过于浅的、只抄了题干的卡。\n"
    "3. 不要新增这些卡里没有的信息（不要补充教材内容）。\n"
    "4. 正面是一句能自问自答的线索，背面是精炼解释；正面 ≤40 字，背面 ≤120 字。\n"
    "5. 数量控制在 15~80 张；内容少就少做。\n"
    "只输出 JSON 数组。"
)


# ================================================================ JSON 解析

def extract_json(raw: str) -> Any:
    """从模型返回里抠出 JSON（容忍代码围栏、前后废话、数组/对象两种形态）。"""
    text = str(raw or "").strip()
    try:
        return json.loads(text)
    except json.JSONDecodeError:
        pass
    fenced = re.sub(r"^```[a-zA-Z]*\s*", "", text)
    fenced = re.sub(r"```\s*$", "", fenced).strip()
    try:
        return json.loads(fenced)
    except json.JSONDecodeError:
        pass
    for opener, closer in ((chr(91), chr(93)), (chr(123), chr(125))):
        i, j = fenced.find(opener), fenced.rfind(closer)
        if i >= 0 and j > i:
            try:
                return json.loads(fenced[i : j + 1])
            except json.JSONDecodeError:
                continue
    raise ValueError("模型返回的不是 JSON")


# ================================================================ 卡片归一 / 去重

def _first_str(raw: Dict[str, Any], *keys: str) -> str:
    for key in keys:
        value = raw.get(key)
        if value not in (None, ""):
            return str(value).strip()
    return ""


def normalize_card(raw: Any, index: int) -> Dict[str, str]:
    """归一成固件认识的五字段（并守住字段字节上限）。

    与 pack_builder._normalize_card 口径一致，但允许缺省章节/忽略 hint。
    """
    if not isinstance(raw, dict):
        raise ValueError("卡片不是对象")
    question = _first_str(raw, "question", "q", "front", "标题")
    answer = _first_str(raw, "answer", "ans", "back", "解释")
    chapter = _first_str(raw, "chapter", "unit", "章节", "单元")
    if not question and answer:
        question = answer.splitlines()[0].strip()
    if not question:
        raise ValueError("卡片缺少 question")
    card = {
        "id": _first_str(raw, "id") or "c%03d" % (index + 1),
        "question": trim_with_mark(question, CARD_LIMITS["question"]),
        "answer": trim_with_mark(answer, CARD_LIMITS["answer"]),
        "hint": "",
        "chapter": trim_with_mark(chapter, CARD_LIMITS["chapter"]),
    }
    return card


def normalize_cards(raw_list: Any) -> List[Dict[str, str]]:
    """把模型返回的卡片数组归一；坏卡/空卡直接丢掉。"""
    if not isinstance(raw_list, list):
        return []
    out: List[Dict[str, str]] = []
    for raw in raw_list:
        try:
            out.append(normalize_card(raw, len(out)))
        except ValueError:
            continue
    return out


_DUP_SPACE = re.compile(r"\s+")


def _dup_key(question: str) -> str:
    return _DUP_SPACE.sub("", str(question or "")).lower()


def dedupe_cards(cards: Sequence[Dict[str, Any]]) -> List[Dict[str, Any]]:
    """按 question 去重（忽略空白/大小写）；重复时保留答案更详尽的那张。"""
    out: List[Dict[str, Any]] = []
    seen: Dict[str, int] = {}
    for card in cards:
        if not isinstance(card, dict):
            continue
        key = _dup_key(card.get("question", ""))
        if not key:
            continue
        if key in seen:
            idx = seen[key]
            old = out[idx]
            if len(str(card.get("answer", ""))) > len(str(old.get("answer", ""))):
                out[idx] = card
            elif not old.get("chapter") and card.get("chapter"):
                old["chapter"] = card["chapter"]
            continue
        seen[key] = len(out)
        out.append(card)
    return out


def filter_by_indices(cards: Sequence[Dict[str, Any]], raw_indices: Any) -> List[Dict[str, Any]]:
    """按质检返回的序号数组过滤卡片（越界/非整数一律忽略）。"""
    if not isinstance(raw_indices, list):
        return []
    keep = set()
    for item in raw_indices:
        try:
            idx = int(item)
        except (TypeError, ValueError):
            continue
        if 0 <= idx < len(cards):
            keep.add(idx)
    return [cards[i] for i in sorted(keep)]


def filter_answer_leaks(cards: Sequence[Dict[str, Any]]) -> Tuple[List[Dict[str, Any]], int]:
    """丢掉带作业答案的卡（「第3题选B」「故选B」这种）。返回 (保留的卡, 丢掉的张数)。"""
    kept: List[Dict[str, Any]] = []
    dropped = 0
    for card in cards:
        if not isinstance(card, dict):
            continue
        blob = card.get("question", "") + "\n" + card.get("answer", "")
        if any(pat.search(blob) for pat in ANSWER_LEAK_PATTERNS):
            dropped += 1
            continue
        kept.append(card)
    return kept, dropped


def file_digest(raw: bytes) -> str:
    """文件内容哈希 —— 用来判断「这份资料是不是已经传过」。"""
    return hashlib.sha256(raw).hexdigest()


def parse_scan_page_result(raw: Any) -> Tuple[List[Dict[str, Any]], str]:
    """看图出卡的返回：{"subject":..., "cards":[...]} → (卡, 猜的科目)。

    兼容两种形状：模型有时只回数组（没有 subject），那时科目留空。
    """
    subject = ""
    items: Any = raw
    if isinstance(raw, dict):
        subject = str(raw.get("subject") or "").strip()
        items = raw.get("cards")
    if not isinstance(items, list):
        items = []
    return normalize_cards(items), subject


# ================================================================ 科目 / 标题 / 分块

def infer_subject(text: str, filenames: Sequence[str], given: str = "") -> str:
    """科目：手填优先；否则从文件名、再正文里找关键词；都没有 → 综合。"""
    given = str(given or "").strip()
    if given:
        return given[:12]
    haystacks = [str(n) for n in (filenames or [])] + [str(text or "")[:400]]
    for hay in haystacks:
        for kw in SUBJECT_KEYWORDS:
            if kw in hay:
                return kw
    return DEFAULT_SUBJECT


_UPLOAD_STEM_NOISE = re.compile(r"[\s_\-（）()\[\]【】]+")


def infer_title(filenames: Sequence[str], given: str = "") -> str:
    """标题：手填优先；否则用第一个文件名（去扩展名）。"""
    given = str(given or "").strip()
    if given:
        return given[:24]
    for name in filenames or []:
        stem = re.sub(r"\.[A-Za-z0-9]{1,5}$", "", str(name or "").strip())
        stem = _UPLOAD_STEM_NOISE.sub(" ", stem).strip()
        if stem:
            return stem[:24]
    return ""


def split_chunks(text: str, limit: int = CHUNK_CHARS) -> List[str]:
    """把长文按行切成 ≤limit 的块（尽量不切在行中间）。"""
    text = str(text or "")
    if len(text) <= limit:
        return [text]
    chunks: List[str] = []
    current: List[str] = []
    size = 0
    for line in text.splitlines(keepends=True):
        if len(line) > limit:
            # 单行超长：硬切
            if current:
                chunks.append("".join(current))
                current, size = [], 0
            for i in range(0, len(line), limit):
                chunks.append(line[i : i + limit])
            continue
        if size + len(line) > limit and current:
            chunks.append("".join(current))
            current, size = [], 0
        current.append(line)
        size += len(line)
    if current:
        chunks.append("".join(current))
    return [c for c in chunks if c.strip()]


def verify_user_text(source: str, cards: Sequence[Dict[str, Any]]) -> str:
    """给质检提示词拼用户消息：原文 + 候选卡（只带序号/正反面/章节）。"""
    payload = [
        {
            "i": idx,
            "question": str(c.get("question", "")),
            "answer": str(c.get("answer", "")),
            "chapter": str(c.get("chapter", "")),
        }
        for idx, c in enumerate(cards)
    ]
    return (
        "资料原文：\n"
        + str(source or "")[:VERIFY_SOURCE_CHARS]
        + "\n\n候选卡片：\n"
        + json.dumps(payload, ensure_ascii=False)
    )


# ================================================================ 综合合并 / 拆包

def merge_week_cards(card_lists: Sequence[Sequence[Dict[str, Any]]]) -> List[Dict[str, Any]]:
    """把多周卡片合并去重（保持首次出现顺序）。"""
    flat: List[Dict[str, Any]] = []
    for lst in card_lists:
        for card in lst or []:
            if isinstance(card, dict):
                flat.append(dict(card))
    return dedupe_cards(flat)


def split_packs(cards: Sequence[Dict[str, Any]], max_count: int = CARDS_MAX_COUNT) -> List[Dict[str, Any]]:
    """把卡片组织成若干个包（设备单包 ≤max_count 张）。

    返回 [{"chapter": 标签, "part": 第几部分, "parts": 总份数, "cards": [...]}]。

    规则：
      * 总数 ≤ max_count → 一个包，不拆（chapter 标签为空）。
      * 总数 > max_count → 先按 chapter 分组（空章节归到「综合」）；
        每个章节组若仍 > max_count，再按 max_count 切块。
      * 不丢卡、不压缩内容（信息优先于单包大小）。
    """
    cards = [c for c in (cards or []) if isinstance(c, dict)]
    if not cards:
        return []
    if len(cards) <= max_count:
        return [{"chapter": "", "part": 1, "parts": 1, "cards": list(cards)}]

    groups: List[Dict[str, Any]] = []
    index: Dict[str, int] = {}
    for card in cards:
        label = str(card.get("chapter") or "").strip() or "综合"
        if label not in index:
            index[label] = len(groups)
            groups.append({"chapter": label, "cards": []})
        groups[index[label]]["cards"].append(card)

    out: List[Dict[str, Any]] = []
    for group in groups:
        chunk_list = [
            group["cards"][i : i + max_count]
            for i in range(0, len(group["cards"]), max_count)
        ]
        total_parts = len(chunk_list)
        for part_idx, chunk in enumerate(chunk_list):
            out.append(
                {
                    "chapter": group["chapter"],
                    "part": part_idx + 1,
                    "parts": total_parts,
                    "cards": chunk,
                }
            )
    return out


def pack_display_name(
    subject: str,
    chapter: str,
    part: int,
    parts: int,
    kind: str = "week",
    title: str = "",
) -> str:
    """拼一个不超过设备 meta 展示限制的包名。"""
    subject = str(subject or DEFAULT_SUBJECT).strip()
    if kind == "composite":
        base = f"{subject}·{chapter}" if chapter and chapter != "综合" else f"{subject}·综合复习"
    else:
        base = f"{subject}·{title}" if title else f"{subject}·复习卡"
    if parts > 1:
        base += f" ({part}/{parts})"
    return base[:48]


def next_pack_id(prefix: str, stamp: str, suffix: str = "") -> str:
    """生成安全的 pack_id（纯 ASCII，≤64 字节）。"""
    pid = f"{prefix}-{stamp}"
    if suffix:
        pid += f"-{suffix}"
    return pid[:64]
