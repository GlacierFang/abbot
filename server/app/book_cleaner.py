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

# 常见中文章节标题：第一章 / 第1节 / 一、 / 1.1 / Chapter N
_CHAPTER_PATTERNS = (
    re.compile(r"^第[0-9一二三四五六七八九十百]+[章讲]\s*[^\n]{0,60}$"),
    re.compile(r"^第[0-9一二三四五六七八九十百]+[节课]\s*[^\n]{0,60}$"),
    re.compile(r"^[一二三四五六七八九十百]+[、.．]\s*[^\n]{0,60}$"),
    re.compile(r"^\d+(\.\d+)*[、.．]?\s*\S[^\n]{0,60}$"),
    re.compile(r"^(Chapter|CHAPTER)\s+[0-9IVXLC]+[^\n]{0,60}$"),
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


def _build_toc(text: str) -> List[Dict[str, Any]]:
    """章节表：每项含标题与**字节偏移**（设备端按字节偏移定位）。"""
    toc: List[Dict[str, Any]] = []
    for title, char_offset in _split_sections(text):
        byte_offset = len(text[:char_offset].encode("utf-8"))
        toc.append({"title": title, "offset": byte_offset})
    return toc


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
    manifest = dict(
        re.findall(r"<item\b[^>]*\bid=[\"']([^\"']+)[\"'][^>]*\bhref=[\"']([^\"']+)[\"']", opf)
    )
    order = re.findall(r"<itemref\b[^>]*\bidref=[\"']([^\"']+)[\"']", opf)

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
    """PDF 清洗（`pypdf`）。零 AI 调用；无文字层的扫描件会得到空文本。"""
    import io

    try:
        from pypdf import PdfReader
    except ImportError:
        raise BookCleanError("缺少 pypdf 依赖，无法处理 PDF") from None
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


import io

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


def clean_content(data: bytes, suffix: str) -> str:
    """按扩展名清洗，返回 UTF-8 纯文本（已归一化换行）。"""
    suffix = suffix.lower()
    if suffix == ".epub":
        return _clean_epub(data)
    if suffix == ".pdf":
        return _clean_pdf(data)
    if suffix == ".docx":
        return _clean_docx(data)
    if suffix in (".txt", ".md"):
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
    toc_bytes = (
        json.dumps(
            {"schema_version": 1, "book_id": book_id, "title": title, "sections": toc},
            ensure_ascii=False,
            indent=2,
        ).encode("utf-8")
        + b"\n"
    )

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
