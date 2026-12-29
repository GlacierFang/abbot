"""
05 §2.2 `app/book_cleaner.py`：**零 AI 调用**的纯本地电子书清洗。

`.epub` / `.pdf` / `.docx` / `.txt` → 标准 UTF-8 `.txt` + `.toc`。

铁律（05 §4.4 精神 + 07 契约）：
* **不调用任何 AI / 大模型** —— 清洗是纯本地确定性处理；
* 输出必须 **UTF-8**（设备端固件不做 GBK 转码、不做重型解析）；
* `.toc` 与 `.txt` 的字节偏移必须严格对齐（设备端按偏移定位章节）。

设备端最终只做「流式分页 + 边界对齐」，因此本模块的职责是把书洗成
「纯文本 + 章节偏移表」这一种形态。
"""

import io
import json
import re
import zipfile
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

SUPPORTED_SUFFIXES = (".epub", ".pdf", ".docx", ".txt", ".md")

# 单本 PDF 的页数上限 —— 超过就是"一本书",不是"一份资料"。
#
# 为什么要卡：pypdf 逐页 extract_text() 是纯 CPU 密集操作，
# 一本 800 页的书能把一台小机器的 CPU 占满好几分钟。
# 以前没有这道闸，超长 PDF 会把整个面板拖死（事件循环被同步解析堵住）。
MAX_PDF_PAGES = 600

# EPUB 解压总量上限（防 zip bomb / 异常包）
MAX_EPUB_UNCOMPRESSED = 200 * 1024 * 1024

# 常见中文章节标题：第一章 / 第1节 / 一、 / 1.1 / Chapter N
_CHAPTER_PATTERNS = (
    # 「第 N 章」允许 **N 前后有空格** —— PDF 提取出来常是「第 11 章」
    # （描边字折叠后空格留下），不允许空格就一个章节都识别不出来。
    re.compile(r"^第\s*[0-9一二三四五六七八九十百]+\s*[章讲]\s*[^\n]{0,60}$"),
    re.compile(r"^第\s*[0-9一二三四五六七八九十百]+\s*[节课]\s*[^\n]{0,60}$"),
    re.compile(r"^[一二三四五六七八九十百]+[、.．]\s*[^\n]{0,60}$"),
    # 编号式章节：「1.1 标题」「1、标题」「1 标题」
    #   必须带**分隔符**（点/顿号/空格）—— 否则纯数字行（页码残留、
    #   正文里的「326」）会被 \d+ 回溯匹配成章节标题。
    re.compile(r"^\d+(\.\d+)*[、.．]\s*\S[^\n]{0,60}$"),
    re.compile(r"^\d+\s+\D[^\n]{0,60}$"),
    re.compile(r"^(Chapter|CHAPTER)\s+[0-9IVXLC]+[^\n]{0,60}$"),
    # 「【卷一】　闺房记乐」「【五】　中山记历」这类中式分卷排版 —— 括号里带标题，
    # 实测《浮生六记》整本都是这种写法，旧规则一条都认不出来（整本退化成一个正文）。
    re.compile(r"^【[^】]{1,8}】\s*\S{1,20}$"),
    # 「闺房记乐白话版」这类原文/译文分界行。
    re.compile(r"^.{2,14}(?:白话版|译文|原文|今译)$"),
    # 单行成篇的卷首词。
    re.compile(r"^(?:序|自序|前言|后记|跋|附录|楔子|引子|尾声)$"),
)


class BookCleanError(RuntimeError):
    """清洗失败。`reason` 用于给用户看的温和提示。"""


def _is_chapter_title(line: str) -> bool:
    line = line.strip()
    if not line or len(line) > 64:
        return False
    return any(p.match(line) for p in _CHAPTER_PATTERNS)


def _split_sections(text: str) -> List[Tuple[str, int]]:
    """
    把正文切成 `(标题, 该标题所在字符偏移)` 序列。

    偏移是**字符偏移**，落盘时统一转成字节偏移（UTF-8 中文 3 字节）。
    """
    sections: List[Tuple[str, int]] = []
    pos = 0
    for line in text.splitlines(keepends=True):
        stripped = line.strip()
        if _is_chapter_title(stripped):
            sections.append((stripped, pos))
        pos += len(line)
    if not sections:
        sections.append(("正文", 0))
        return sections

    # 过滤两类「假章节」——实测《浮生六记》整本的目录页会被当成 6 个章节：
    #   1. 目录行本身：一行里塞了两个标题（「【卷一】　闺房记乐 闺房记乐白话版」）
    #   2. 密集连续：真章节之间隔着几万字，目录行彼此只差几十字节
    kept = []
    last_off = None
    for title, off in sections:
        # ① 目录行：同一行里既有【卷X】又有「白话版/译文」标记。
        #    实测《浮生六记》的目录页写成「【卷一】　闺房记乐 闺房记乐白话版」，
        #    真实章节标题不会有这种「两个标题挤一行」的形态。
        if "【" in title and re.search(r"(白话版|译文|原文|今译)", title):
            continue
        # ② 同时命中两种标题形态，同样判为目录行
        if sum(1 for p in _CHAPTER_PATTERNS if p.match(title)) >= 2:
            continue
        kept.append((title, off))
        last_off = off
    if not kept:
        kept.append(("正文", 0))
    return kept


def _build_toc(text: str) -> List[Dict[str, Any]]:
    """章节表：每项含标题与**字节偏移**（设备端按字节偏移定位）。

    偏移按**增量**累加，不是每章都重新编码一遍前缀：
    旧写法 `len(text[:offset].encode())` 是 O(章节数 × 全书长度)，
    一本 2MB / 2000 章的书要白搬 2GB 内存，上传时明显卡顿。
    章节天然有序，扫一遍就够（O(n)）。
    """
    toc: List[Dict[str, Any]] = []
    char_cursor = 0      # 已经换算过的字符位置
    byte_cursor = 0      # 对应的字节偏移
    for title, char_offset in _split_sections(text):
        if char_offset > char_cursor:
            byte_cursor += len(text[char_cursor:char_offset].encode("utf-8"))
            char_cursor = char_offset
        toc.append({"title": title, "offset": byte_cursor})
    return toc


def _toc_to_bytes(toc: List[Dict[str, Any]]) -> bytes:
    """章节表落盘格式：**一行一条** `标题|字节偏移`。

    为什么不用 JSON：固件端解析 `.toc` 用的是**逐行**格式
    （`ui_data_parse_toc()`：找行内最后一个 `|`，后面必须是十进制偏移）。
    服务端之前写的是 JSON —— 固件一行都认不出来，于是：
      - 目录页永远是「这本书没有章节」；
      - 章节跳转从来没有生效过。
    固件侧没有 JSON 解析器（数据层是纯 C），所以**格式以固件为准**。

    标题里可以带 `|`（固件取**最后一个** `|` 当分隔符）。
    """
    out = []
    for item in toc:
        title = str(item.get("title", "")).replace("\r", " ").replace("\n", " ").strip()
        out.append(f"{title}|{int(item.get('offset', 0))}")
    return ("\n".join(out) + "\n").encode("utf-8")


def _decode_text(data: bytes) -> str:
    """按 UTF-8 → GB18030 → UTF-16 顺序尝试解码（GB18030 是 GBK 超集）。"""
    for enc in ("utf-8", "gb18030", "utf-16"):
        try:
            return data.decode(enc)
        except UnicodeDecodeError:
            continue
    # 兜底：忽略无法解码的字节，绝不让整本书失败
    return data.decode("utf-8", errors="ignore")


def _clean_txt(data: bytes) -> str:
    text = _decode_text(data)
    # 统一换行，去掉行尾空白与连续空行（设备端分页更稳）
    text = text.replace("\r\n", "\n").replace("\r", "\n")
    text = "\n".join(line.rstrip() for line in text.split("\n"))
    text = re.sub(r"\n{3,}", "\n\n", text)
    return text.strip()


def _clean_epub(data: bytes) -> str:
    """
    EPUB 清洗：读取 `container.xml` 定位 OPF，取 spine 顺序的 XHTML 文档，
    去掉标签与脚本样式，保留段落换行。**不解压炸弹** —— 限制单文件大小。
    """
    import io

    try:
        zf = zipfile.ZipFile(io.BytesIO(data))
    except zipfile.BadZipFile as exc:
        raise BookCleanError(f"文件不是有效的 EPUB：{exc}") from exc

    names = set(zf.namelist())
    # 解压总量闸：单个条目已经卡了 8MB，但 EPUB 里可以塞**上万个**条目。
    # 声明大小（file_size）先算一遍，超了直接拒，不等到解压时把内存吃满。
    try:
        declared = sum(int(i.file_size) for i in zf.infolist())
    except (ValueError, OSError):
        declared = 0
    if declared > MAX_EPUB_UNCOMPRESSED:
        raise BookCleanError(
            f"这本 EPUB 解压后约 {declared // (1024 * 1024)}MB，超过上限 "
            f"{MAX_EPUB_UNCOMPRESSED // (1024 * 1024)}MB —— 可能损坏或异常"
        )
    opf_path = ""
    if "META-INF/container.xml" in names:
        try:
            container = zf.read("META-INF/container.xml").decode("utf-8", "ignore")
            m = re.search(r"full-path\s*=\s*[\"']([^\"']+)[\"']", container)
            if m:
                opf_path = m.group(1)
        except (KeyError, OSError):
            opf_path = ""
    if not opf_path:
        candidates = [n for n in names if n.endswith(".opf")]
        if not candidates:
            raise BookCleanError("EPUB 缺少 OPF 目录文件")
        opf_path = candidates[0]

    try:
        opf = zf.read(opf_path).decode("utf-8", "ignore")
    except KeyError as exc:
        raise BookCleanError(f"EPUB 缺少 OPF：{opf_path}") from exc

    base = opf_path.rsplit("/", 1)[0] if "/" in opf_path else ""
    # manifest 解析**不能假设属性顺序**：
    # 旧正则要求 `id` 出现在 `href` 之前，而 EPUB 规范并不要求顺序 ——
    # 有的生成器写 `<item href="x.xhtml" id="c1"/>`，旧写法整本 manifest 全丢，
    # 正文于是退化成「按文件名排序拼一遍」，spine 顺序（也就是真正的章节顺序）没了。
    # 这里逐标签取属性，与顺序无关。
    manifest: Dict[str, str] = {}
    for m in re.finditer(r"<item\b([^>]*)>", opf):
        attrs = m.group(1)
        id_m = re.search(r"(?<![-\w])id\s*=\s*[\"']([^\"']+)[\"']", attrs)
        href_m = re.search(r"(?<![-\w])href\s*=\s*[\"']([^\"']+)[\"']", attrs)
        if id_m and href_m:
            manifest[id_m.group(1)] = href_m.group(1)
    order = re.findall(r"<itemref\b[^>]*\bidref\s*=\s*[\"']([^\"']+)[\"']", opf)

    chapters: List[str] = []
    for item_id in order:
        href = manifest.get(item_id)
        if not href:
            continue
        path = f"{base}/{href}" if base else href
        if path not in names:
            continue
        try:
            raw = zf.read(path)
        except (KeyError, OSError):
            continue
        if len(raw) > 8 * 1024 * 1024:
            continue
        chapters.append(_html_to_text(raw.decode("utf-8", "ignore")))

    if not chapters:
        # 兜底：把所有 xhtml/html 都取一遍
        for name in sorted(names):
            if name.endswith((".xhtml", ".html", ".htm")):
                try:
                    chapters.append(_html_to_text(zf.read(name).decode("utf-8", "ignore")))
                except (KeyError, OSError):
                    continue
    return "\n\n".join(c for c in chapters if c.strip())


def _html_to_text(html: str) -> str:
    """极简 HTML → 纯文本（去脚本样式、块级标签转换行、实体解码）。"""
    import html as html_mod

    html = re.sub(r"(?is)<(script|style)[^>]*>.*?</\1>", "", html)
    html = re.sub(r"(?is)<br\s*/?>", "\n", html)
    html = re.sub(r"(?is)</(p|div|h[1-6]|li|tr|section)>", "\n", html)
    html = re.sub(r"(?s)<[^>]+>", "", html)
    text = html_mod.unescape(html)
    text = "\n".join(line.rstrip() for line in text.split("\n"))
    return re.sub(r"\n{3,}", "\n\n", text).strip()


def _clean_pdf(data: bytes) -> str:
    """PDF 清洗。零 AI 调用；无文字层的扫描件会得到空文本。

    提取器优先级：**pdfminer.six** → pypdf（回退）。

    为什么换：pypdf 会把 PDF 里表示「句界」的**空格变成换行** ——
    同一段文字，pypdf 出来是「一行一句」，排版碎成渣；
    pdfminer 保留空格，行长中位从 6 字回到 13 字，段落边界也从 56 处回到 995 处。

    失败时回退 pypdf（依赖缺失或解析异常都不该让整本书失败）。
    """
    text = _extract_pdf_pdfminer(data)
    if text is None:
        text = _extract_pdf_pypdf(data)
    if not text.strip():
        raise BookCleanError("这份 PDF 没有可提取的文字（可能是扫描图片版）")
    # PDF 专用抢救（见 _fix_pdf_text）—— **只对 PDF 做**：
    # 用户自己转好的 txt/epub/docx 要原样保留，别动他的空格与缩进。
    return _fix_pdf_text(text)


def _extract_pdf_pdfminer(data: bytes):
    """用 pdfminer.six 提取 —— 保留句界空格（返回 None 表示不可用/失败）。"""
    try:
        from pdfminer.converter import TextConverter
        from pdfminer.layout import LAParams
        from pdfminer.pdfinterp import PDFPageInterpreter, PDFResourceManager
        from pdfminer.pdfpage import PDFPage
        from pdfminer.pdfparser import PDFParser
        from pdfminer.pdfdocument import PDFDocument
    except ImportError:
        return None
    try:
        rsrcmgr = PDFResourceManager()
        out = io.StringIO()
        # 输出流用**位置参数** —— pdfminer.six 不同版本的参数名不一样
        # （老版 outfp / 新版 out），位置参数两边都认。
        device = TextConverter(rsrcmgr, out, laparams=LAParams())
        interpreter = PDFPageInterpreter(rsrcmgr, device)
        doc = PDFDocument(PDFParser(io.BytesIO(data)))
        pages = list(PDFPage.create_pages(doc))
        if len(pages) > MAX_PDF_PAGES:
            raise BookCleanError(
                f"这份 PDF 有 {len(pages)} 页，超过单本上限 {MAX_PDF_PAGES} 页 —— "
                "请拆成几本再传（设备端一次只装一本）"
            )
        for page in pages:
            interpreter.process_page(page)
        return out.getvalue()
    except BookCleanError:
        raise
    except Exception:
        return None


def _extract_pdf_pypdf(data: bytes) -> str:
    """pypdf 提取（回退路径）。它会把句界空格变成换行 —— 排版较差但至少能读。"""
    try:
        from pypdf import PdfReader
    except ImportError:
        raise BookCleanError("缺少 PDF 解析依赖（pdfminer.six / pypdf），无法处理 PDF") from None
    try:
        reader = PdfReader(io.BytesIO(data))
    except Exception as exc:
        raise BookCleanError(f"PDF 解析失败：{exc}") from exc
    try:
        total_pages = len(reader.pages)
    except Exception as exc:
        raise BookCleanError(f"PDF 读取失败：{exc}") from exc
    if total_pages > MAX_PDF_PAGES:
        raise BookCleanError(
            f"这份 PDF 有 {total_pages} 页，超过单本上限 {MAX_PDF_PAGES} 页 —— "
            "请拆成几本再传（设备端一次只装一本）"
        )
    pages: List[str] = []
    for page in reader.pages:
        try:
            pages.append(page.extract_text() or "")
        except Exception:
            pages.append("")
    return "\n\n".join(p.strip() for p in pages if p.strip())

def _clean_docx(data: bytes) -> str:
    """DOCX 清洗 —— **纯标准库**（zipfile + xml.etree），零外部依赖。

    为什么不用 python-docx：它依赖 lxml（C 扩展）+ 系统 libxslt，
    装起来要赌网络 —— pypi 在本机时通时断，wheel 下载会被中途截断，
    装进去还是坏的。DOCX 本身就是 zip + XML，标准库完全够用：
    段落（w:p）与表格（w:tbl）都能按文档顺序取到。
    """
    import io
    import xml.etree.ElementTree as ET
    import zipfile

    W = "{http://schemas.openxmlformats.org/wordprocessingml/2006/main}"

    try:
        with zipfile.ZipFile(io.BytesIO(data)) as zf:
            if "word/document.xml" not in zf.namelist():
                raise BookCleanError("这不是一个 Word 文档（里面没有 word/document.xml）")
            xml = zf.read("word/document.xml")
    except BookCleanError:
        raise
    except zipfile.BadZipFile:
        raise BookCleanError("文件损坏：不是有效的 DOCX（zip 读不开）") from None
    except Exception as exc:
        raise BookCleanError(f"DOCX 解析失败：{exc}") from exc

    try:
        root = ET.fromstring(xml)
    except ET.ParseError as exc:
        raise BookCleanError(f"DOCX 正文解析失败：{exc}") from exc

    def para_text(p) -> str:
        """一个段落里的文字：w:t 拼接，w:tab -> 制表，w:br/w:cr -> 换行。"""
        out: List[str] = []
        for node in p.iter():
            tag = node.tag
            if tag == W + "t":
                out.append(node.text or "")
            elif tag == W + "tab":
                out.append("\t")
            elif tag in (W + "br", W + "cr"):
                out.append("\n")
        return "".join(out).strip()

    def table_text(tbl) -> List[str]:
        """表格 -> 每行一行，单元格用 | 分隔。"""
        rows: List[str] = []
        for tr in tbl.findall(W + "tr"):
            cells: List[str] = []
            for tc in tr.findall(W + "tc"):
                parts = [para_text(p) for p in tc.findall(W + "p")]
                cells.append(" ".join(x for x in parts if x).strip())
            if any(cells):
                rows.append(" | ".join(cells))
        return rows

    blocks: List[str] = []

    def walk(node) -> None:
        """按文档顺序走一遍正文：段落与表格各归其位。"""
        for child in node:
            tag = child.tag
            if tag == W + "p":
                t = para_text(child)
                if t:
                    blocks.append(t)
            elif tag == W + "tbl":
                rows = table_text(child)
                if rows:
                    blocks.append("\n".join(rows))
            elif tag in (W + "sdt", W + "sdtContent", W + "body"):
                walk(child)

    body = root.find(W + "body")
    walk(body if body is not None else root)
    return "\n".join(blocks)


# ---------- 描边字修复（PDF 标题党） ------------------------------
#
# 很多书 PDF 的**标题用描边字**画：一个字形被叠着画了两三遍，
# 文本提取出来就是「小小小小小 王王王王王 子子子子子」。
# 章节标题更是重灾区（「第第第第第第 11 章章章章章章」）。
#
# 判据（保守）：**整行**的非空白字符里，八成以上落在「长度≥2 的重复组」
# 里，才认定它是描边字并折叠。实测一本 3441 行的书只命中 30 行，
# 全是标题，正文零误伤 —— 正常句子不会整行都成对重复。
_OUTLINE_DUP_RATIO = 0.8


def _collapse_runs(text: str) -> str:
    """把连续重复的同字符折叠成一个。

    **数字不折叠** —— 「11」是两个字符，不是描边重绘。
    折了会把「第 11 章」变成「第 1 章」（章节号全错）。
    """
    out = []
    i = 0
    n = len(text)
    while i < n:
        j = i + 1
        while j < n and text[j] == text[i]:
            j += 1
        ch = text[i]
        if ch.isdigit():
            out.append(text[i:j])     # 数字原样保留
        else:
            out.append(ch)
        i = j
    return "".join(out)


def _is_outlined_line(line: str) -> bool:
    chars = [c for c in line if not c.isspace()]
    if len(chars) < 4:
        return False
    i = 0
    dup = 0
    total = 0
    while i < len(chars):
        j = i + 1
        while j < len(chars) and chars[j] == chars[i]:
            j += 1
        run = j - i
        total += run
        # 数字的「重复」不算描边重绘（「11」是编号，不是叠画）
        if run >= 2 and not chars[i].isdigit():
            dup += run
        i = j
    return total > 0 and (dup / total) >= _OUTLINE_DUP_RATIO


# PDF 里常有一行「页眉标记」：形如 /G01/G02/G03 ——
# 多半是书签/字体标记被文本提取器当成了文字（每页都来一行）。
# 整行只有这种标记时直接删掉 —— 正文里不会有这种行。
_PAGE_MARK_LINE = re.compile(r"^[\s]*(/G[0-9A-Fa-f]+)+[\s]*$")


def _fix_outlined_text(text: str) -> str:
    """折叠描边字标题；顺带去掉**汉字之间**的伪空格。

    伪空格：PDF 里中文字与字之间常带空格（「小 王 子」），
    那是字距不是词间空格 —— 汉字两侧的空格删掉，
    英文单词间的空格（「LE PETIT PRINCE」）保留。

    **只给 PDF 用**（见 _fix_pdf_text）：
    用户自己转好的 txt/epub/docx 里，空格是他自己的排版，不能动。
    """
    out_lines = []
    for line in text.split("\n"):
        if _is_outlined_line(line):
            line = _collapse_runs(line)
        out_lines.append(line)
    text = "\n".join(out_lines)

    # 汉字之间的伪空格（英文与数字两侧的空格不动）
    def _cjk(ch: str) -> bool:
        return "\u4e00" <= ch <= "\u9fff"

    cleaned = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        if ch == " " and 0 < i < n - 1 and _cjk(text[i - 1]) and _cjk(text[i + 1]):
            i += 1
            continue
        cleaned.append(ch)
        i += 1
    return "".join(cleaned)


def _fix_pdf_text(text: str) -> str:
    """PDF 提取结果的**专用抢救**（其它格式不经过这里）。

    做四件事：

    1. 去掉 `(cid:N)` 噪声 —— PDF 的图像/字体标记被提取器当成了文字
       （本书 876 处）；
    2. 去掉 `\x0c` 换页符；
    3. 折叠描边字标题（数字不折叠，「第 11 章」要保住）；
    4. 去掉页眉标记行（形如 /G01/G02）与行首缩进空格（PDF 排版产物）。

    **保留句界空格**：这本 PDF 用空格代替标点，空格就是句界，删了句子就粘成一块。
    """
    text = re.sub(r"\(cid:\d+\)", "", text)
    text = text.replace("\x0c", "\n")

    out_lines = []
    for line in text.split("\n"):
        if _is_outlined_line(line):
            line = _collapse_runs(line)
        # 行尾的空格是**句界**（这本 PDF 用空格代替标点），合并段落时要用 ——
        # strip() 会把它吃掉，所以先记下来。
        ended_with_space = line.endswith(" ") or line.endswith("\t")
        line = line.strip()
        if line and _PAGE_MARK_LINE.match(line):
            continue      # 页眉标记行，丢
        out_lines.append((line, ended_with_space))
    # 把 PDF 的排版硬换行还原成段落（见 _merge_pdf_paragraphs）
    return "\n".join(_merge_pdf_paragraphs(out_lines))

# 句末标点：行尾是这些字符 -> 该行是**一句的结尾**，后面另起一段。
# PDF 提取常用空格代替标点（见 _fix_pdf_text 的说明），空格另外单独处理。
_SENTENCE_END = "。！？!?…；;：:，,、．.」』）】》”’"


def _is_cjk(ch):
    return "一" <= ch <= "鿿"


def _merge_pdf_paragraphs(lines):
    """
    把 PDF 的**排版硬换行**还原成段落。

    为什么必须做（2026-12-28）：
    PDF 按栏宽断行，一句话常常跨好几行；提取出来就是好几行。
    设备端阅读器再按固定宽度（33 半角单位）折一次，于是同一段被切成好几截，
    还会出现只剩一两个字的**孤字行**（真机截图里那个孤零零的“懂”），
    而且每一条被切断的源行都会被当成**新段落**加上首行缩进 —— 读起来像被拦腰砍断。

    合并规则（保守，宁可不合并也不错合并）：
    1. **空行 = 硬段落边界**，绝不跨空行合并（PDF 里空行是真段界，
       实测《小王子》提取结果 2624 行里有 994 个空行，正好对应它的段落数）；
    2. 下一行是章节标题 -> 断开（标题必须自己一行）；
    3. 当前缓冲区已经是标题 -> 断开（标题后面另起一段）；
    4. 本行末尾是句末标点 -> 句子结束，断开；
    5. 其余情况 -> 与下一行同段，合并（这才是要治的“栏宽断行”）。

    合并时怎么接：
    - 上一行原文以空格结尾 -> 那个空格是被 PDF 吃掉的句界，用空格接；
    - 否则（纯栏宽断行）中文之间**不加空格**（加了会在词中间插空格）；
      中英之间加空格（英文单词不能被粘在一起）。

    只对 PDF 生效（用户自己的 txt/epub/docx 换行是他的排版，不动）。
    """
    items = list(lines)
    n = len(items)
    out = []
    buf = ""
    tail_space = False

    def flush():
        nonlocal buf, tail_space
        if buf:
            out.append(buf)
        buf = ""
        tail_space = False

    i = 0
    while i < n:
        line, ended_with_space = items[i]
        if not line:
            # 空行 = 硬段落边界（PDF 里的空行是真段界，不跨它合并）
            flush()
            out.append("")
            i += 1
            continue
        if not buf:
            buf = line
            tail_space = ended_with_space
            i += 1
            continue
        # 下一个非空行是不是标题？（决定这条要不要断开）
        j = i
        nxt = ""
        while j < n:
            if items[j][0]:
                nxt = items[j][0]
                break
            j += 1
        if _is_chapter_title(nxt) or _is_chapter_title(buf) or (buf[-1] in _SENTENCE_END):
            flush()
            buf = line
            tail_space = ended_with_space
            i += 1
            continue
        # 同一段：接上
        if tail_space:
            buf = buf + " " + line
        elif buf and line and _is_cjk(buf[-1]) and _is_cjk(line[0]):
            buf = buf + line
        else:
            buf = buf + " " + line
        tail_space = ended_with_space
        i += 1
    flush()

    # 去掉连续空行
    cleaned = []
    for line in out:
        if not line and cleaned and not cleaned[-1]:
            continue
        cleaned.append(line)
    while cleaned and not cleaned[0]:
        cleaned.pop(0)
    while cleaned and not cleaned[-1]:
        cleaned.pop()
    return cleaned


def clean_content(data: bytes, suffix: str) -> str:
    """按扩展名清洗，返回 UTF-8 纯文本（已归一化换行）。"""
    suffix = suffix.lower()
    if suffix == ".epub":
        # EPUB 的段落是 <p> 边界，结构天然正确 —— 原样保留
        return _clean_epub(data)
    if suffix == ".pdf":
        # PDF 的排版信息全是噪声（视觉换行、空格代替标点、cid 标记），
        # 抢救性修复只在这一条路上做 —— 见 _clean_pdf / _fix_pdf_text
        return _clean_pdf(data)
    if suffix == ".docx":
        return _clean_docx(data)
    if suffix in (".txt", ".md"):
        # 用户自己转好的文本：他的换行与空格都是他的排版，原样保留
        return _clean_txt(data)
    raise BookCleanError(f"暂不支持的格式：{suffix}")


def clean_book(
    src_path: Path,
    out_dir: Path,
    book_id: Optional[str] = None,
    title: Optional[str] = None,
) -> Dict[str, Any]:
    """
    清洗一本书，落盘 `.txt` + `.toc` 到 `out_dir`。

    返回 `{"book_id", "title", "txt_bytes", "toc_bytes", "chars", "sections"}`。
    """
    src_path = Path(src_path)
    if not src_path.exists():
        raise BookCleanError(f"源文件不存在：{src_path}")
    suffix = src_path.suffix.lower()
    if suffix not in SUPPORTED_SUFFIXES:
        raise BookCleanError(f"暂不支持的格式：{suffix}")

    raw = src_path.read_bytes()
    text = clean_content(raw, suffix)
    if not text.strip():
        # 扫描版 PDF 无文字层 —— 零 AI 调用时无法还原，如实报出
        raise BookCleanError(
            "这份文件没有可提取的文字（可能是扫描图片版），需要另行识别后才能入库"
        )

    book_id = book_id or src_path.stem
    title = title or src_path.stem
    toc = _build_toc(text)

    txt_bytes = text.encode("utf-8")
    toc_bytes = _toc_to_bytes(toc)

    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / f"{book_id}.txt").write_bytes(txt_bytes)
    (out_dir / f"{book_id}.toc").write_bytes(toc_bytes)

    return {
        "book_id": book_id,
        "title": title,
        "txt_bytes": len(txt_bytes),
        "toc_bytes": len(toc_bytes),
        "chars": len(text),
        "sections": len(toc),
    }
