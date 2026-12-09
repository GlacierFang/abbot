/**
 * ui_markdown.c —— Markdown 子集解析器（纯 C，主机侧可单测）
 *
 * 契约来源: docs/abbot-硬件接线补齐-模块拆分.md §三 L-1、§二 F4-3。
 *
 * 这个模块只做一件事：**把一段 Markdown 文本切成「行 + 样式」**。
 * 它不碰 LVGL、不碰网络、不碰 TF 卡、不决定字号与颜色 ——
 * 那些是 UI 层（F4-3）的决定。
 *
 * 为什么要「纯 C 且不依赖 Arduino.h」：
 *   AI 返回的 Markdown 形态不可控（模型爱怎么写就怎么写），
 *   而这一层要在**没有真机**的情况下被证明是对的 ——
 *   所以它必须是能拿 gcc 直接编、直接跑断言的那种纯逻辑。
 *
 * 三条不变量（单测里逐条断言）：
 *   1. 输出总长 ≤ out_cap —— 绝不越界写；
 *   2. 截断只发生在 UTF-8 **字符边界** —— 绝不切出半个汉字；
 *   3. 任何输入（含空、超长、畸形）都不崩、行数不超过 MD_MAX_LINES。
 */

#include "ui_markdown.h"

#include <string.h>

/* ============================================================
 * 小工具
 * ============================================================ */

/**
 * 取一个 UTF-8 字符的字节长度。
 * 非法首字节按 1 字节处理（逐字节兜底，绝不越界）。
 */
static size_t md_utf8_len(unsigned char c)
{
    if (c < 0x80) {
        return 1;
    }
    if ((c & 0xE0) == 0xC0) {
        return 2;
    }
    if ((c & 0xF0) == 0xE0) {
        return 3;
    }
    if ((c & 0xF8) == 0xF0) {
        return 4;
    }
    return 1; /* 0x80~0xBF 或 0xF8+ —— 非法首字节 */
}

/** 跳过行首的空格与制表符，返回新的起点。 */
static const char *md_skip_blank(const char *p, const char *end)
{
    while (p < end && (*p == ' ' || *p == '\t')) {
        p++;
    }
    return p;
}

/** 回退掉行尾的空格与制表符，返回新的终点。 */
static const char *md_rtrim(const char *start, const char *end)
{
    while (end > start && (end[-1] == ' ' || end[-1] == '\t')) {
        end--;
    }
    return end;
}

/* ============================================================
 * 行内容抽取
 * ============================================================ */

/**
 * 剥掉整行的 ** 包裹。
 * 命中时返回 true，并把内容区间收窄到 ** 内部（去掉标记本身）。
 *
 * 只认「**整行**」这一种形态 —— 行内混排（前缀**重点**后缀）不支持，
 * 那种情况原样返回 false，交给调用方按普通正文处理。
 */
static bool md_take_bold_wrap(const char **pp, const char **ep)
{
    const char *p = *pp;
    const char *end = *ep;

    if ((size_t)(end - p) < 4) {
        return false;
    }
    if (p[0] != '*' || p[1] != '*') {
        return false;
    }
    if (end[-1] != '*' || end[-2] != '*') {
        return false;
    }
    *pp = p + 2;
    *ep = end - 2;
    return true;
}

/**
 * 统计「剥掉 ** 标记之后」的内容长度。
 * 与实际拷贝用同一套走位规则，所以长度估计与写入结果必然一致。
 */
static size_t md_clean_len(const char *src, size_t len)
{
    size_t n = 0;
    size_t i = 0;

    while (i < len) {
        if (i + 1 < len && src[i] == '*' && src[i + 1] == '*') {
            i += 2; /* 丢弃一对 ** */
            continue;
        }
        size_t clen = md_utf8_len((unsigned char)src[i]);
        if (i + clen > len) {
            clen = 1; /* 源本身被截断的半个字符：按单字节兜底 */
        }
        i += clen;
        n += clen;
    }
    return n;
}

/* ============================================================
 * 主解析
 * ============================================================ */

/**
 * 把一行（已 trim 过）归类并抽出内容。
 *
 * @param line         行首
 * @param line_end     行尾（不含）
 * @param out_style    输出的行样式
 * @param out_ordinal  输出的有序列表序号（其余为 0）
 * @param out_bold     输出：整行是否加粗
 * @param out_start    输出：内容起点
 * @param out_end      输出：内容终点
 */
static void md_classify_line(const char *line, const char *line_end,
                              md_style_t *out_style, uint16_t *out_ordinal,
                              bool *out_bold,
                              const char **out_start, const char **out_end)
{
    const char *p = line;
    const char *end = line_end;

    md_style_t style = MD_STYLE_TEXT;
    uint16_t ordinal = 0;
    bool bold = false;

    /* 整行 **...**：优先判 —— 它和列表标记有歧义（**x** vs * x） */
    const char *bs = p;
    const char *be = end;
    if (md_take_bold_wrap(&bs, &be)) {
        bold = true;
        p = bs;
        end = be;
    } else {
        /* 无序列表：- / * / + 加空格 */
        if ((size_t)(end - p) >= 2 &&
            (p[0] == '-' || p[0] == '*' || p[0] == '+') && p[1] == ' ') {
            style = MD_STYLE_UL;
            p += 2;
        } else if ((size_t)(end - p) >= 3 && p[0] >= '0' && p[0] <= '9') {
            /* 有序列表：数字 + 点 + 空格 */
            size_t d = 0;
            while (d < (size_t)(end - p) && p[d] >= '0' && p[d] <= '9') {
                d++;
            }
            if (d + 1 < (size_t)(end - p) && p[d] == '.' && p[d + 1] == ' ') {
                unsigned long v = 0;
                for (size_t i = 0; i < d && i < 4; i++) {
                    v = v * 10 + (unsigned long)(p[i] - '0');
                }
                style = MD_STYLE_OL;
                ordinal = (uint16_t)(v == 0 ? 1 : v);
                p += d + 2;
            }
        }

        /* 列表项的内容可能整行加粗：- **重点** */
        if (style == MD_STYLE_UL || style == MD_STYLE_OL) {
            const char *bs2 = p;
            const char *be2 = end;
            if (md_take_bold_wrap(&bs2, &be2)) {
                bold = true;
                p = bs2;
                end = be2;
            }
        }
    }

    /*
     * 标题：# ~ ######（1→H1，2→H2，3 级及以上→H3）
     *
     * 两条宽松约定，都是为了「屏上不出现 Markdown 标记」：
     *   - '#' 后面的空格可有可无（模型常写成 "#标题"）；
     *   - '#' 多于 6 个也照样当标题（否则 "#######" 会露到屏上），
     *     只是归到 H3 档。
     * 至于 "###" 后无内容 —— 产出一个空的 H3 行，不崩、不露标记。
     */
    if (style == MD_STYLE_TEXT && !bold && p < end && p[0] == '#') {
        size_t h = 0;
        while (h < (size_t)(end - p) && p[h] == '#') {
            h++;
        }
        if (h >= 1) {
            style = (h == 1) ? MD_STYLE_H1 : (h == 2) ? MD_STYLE_H2 : MD_STYLE_H3;
            p += h;
            /* 跳过标题标记后的空格 */
            while (p < end && (*p == ' ' || *p == '\t')) {
                p++;
            }
        }
    }

    *out_style = style;
    *out_ordinal = ordinal;
    *out_bold = bold;
    *out_start = p;
    *out_end = end;
}

int md_parse(const char *src, size_t src_len,
             char *out, size_t out_cap,
             md_doc_t *doc)
{
    if (src == NULL || out == NULL || doc == NULL) {
        return MD_ERR_INVALID;
    }

    doc->count = 0;
    if (src_len == 0 || out_cap == 0) {
        return 0;
    }

    size_t used = 0; /* out 已用字节数 */
    size_t pos = 0;

    while (pos <= src_len) {
        /* 源以换行结束时不再多产出一行空行 */
        if (pos == src_len && src_len > 0 && src[src_len - 1] == '\n') {
            break;
        }

        const char *nl = (const char *)memchr(src + pos, '\n', src_len - pos);
        const char *line_end = (nl != NULL) ? nl : (src + src_len);

        /* Windows 换行：去掉行尾的 \r */
        if (line_end > src + pos && line_end[-1] == '\r') {
            line_end--;
        }

        const char *line = md_skip_blank(src + pos, line_end);
        line_end = md_rtrim(line, line_end);

        /* 行数上限：到顶就停 */
        if (doc->count >= MD_MAX_LINES) {
            break;
        }

        if (line >= line_end) {
            /* 空行 —— 保留为段间距 */
            if (used + 1 > out_cap) {
                break;
            }
            md_line_t *blank = &doc->lines[doc->count];
            blank->style = MD_STYLE_BLANK;
            blank->text_off = (uint16_t)used;
            blank->text_len = 0;
            blank->ordinal = 0;
            blank->bold = false;
            out[used++] = '\0';
            doc->count++;
        } else {
            md_style_t style;
            uint16_t ordinal;
            bool bold;
            const char *cs;
            const char *ce;
            md_classify_line(line, line_end, &style, &ordinal, &bold, &cs, &ce);

            /* 剩余容量：正文 + 结尾 NUL */
            size_t avail = out_cap - used;
            if (avail == 0) {
                break;
            }

            size_t raw_len = (size_t)(ce - cs);
            size_t clean_len = md_clean_len(cs, raw_len);
            size_t can = (clean_len < avail - 1) ? clean_len : (avail - 1);

            /* 拷贝：跳过 ** 标记，且只在 UTF-8 字符边界处停 */
            size_t w = 0;
            size_t i = 0;
            while (i < raw_len && w < can) {
                if (i + 1 < raw_len && cs[i] == '*' && cs[i + 1] == '*') {
                    i += 2;
                    continue;
                }
                size_t clen = md_utf8_len((unsigned char)cs[i]);
                if (i + clen > raw_len) {
                    clen = 1; /* 源本身被截断的半个字符：按单字节兜底 */
                }
                if (w + clen > can) {
                    break; /* 放不下整个字符 —— 停，绝不切半个汉字 */
                }
                memcpy(out + used + w, cs + i, clen);
                w += clen;
                i += clen;
            }

            md_line_t *ln = &doc->lines[doc->count];
            ln->style = style;
            ln->text_off = (uint16_t)used;
            ln->text_len = (uint16_t)w;
            ln->ordinal = ordinal;
            ln->bold = bold;
            out[used + w] = '\0';
            used += w + 1;
            doc->count++;
        }

        if (nl == NULL) {
            break;
        }
        pos = (size_t)(nl - src) + 1;
    }

    return (int)doc->count;
}

int md_parse_str(const char *src,
                 char *out, size_t out_cap,
                 md_doc_t *doc)
{
    if (src == NULL) {
        if (doc != NULL) {
            doc->count = 0;
        }
        return MD_ERR_INVALID;
    }
    return md_parse(src, strlen(src), out, out_cap, doc);
}
