/*
 * test_ui_markdown.c —— Markdown 子集解析器的主机侧单元测试（纯 C）
 *
 * 编译（在 firmware/ 目录下）：
 *   gcc -std=c11 -Wall -Wextra -Werror -I include \
 *       test/test_ui_markdown.c src/ui/ui_markdown.c -o /tmp/test_ui_markdown
 * 运行：/tmp/test_ui_markdown   （全部通过时打印 ALL PASS）
 *
 * 这个测试要证明的是 **L-1 的验收条款**（docs/abbot-硬件接线补齐-模块拆分.md §三）：
 *   ① 喂典型 AI 输出，逐行断言样式与文本；
 *   ② 空输入 / 超长 / 畸形输入（### 后无内容、** 不配对）不崩不越界；
 *   ③ 输出总长不超过调用方给的 buffer。
 *
 * 外加两条 F4-3 的验收条款（屏上不能出现 Markdown 标记）：
 *   ④ 输出里不得残留 '#' / '*' 标记；
 *   ⑤ 截断必须落在 UTF-8 字符边界（不能切出半个汉字）。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui_markdown.h"

static int g_fail = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);             \
            g_fail++;                                                          \
        }                                                                      \
    } while (0)

#define CHECK_STR(actual, expect)                                              \
    do {                                                                       \
        const char *a_ = (actual);                                             \
        const char *e_ = (expect);                                             \
        if (a_ == NULL || strcmp(a_, e_) != 0) {                               \
            printf("FAIL %s:%d  got \"%s\" want \"%s\"\n", __FILE__, __LINE__, \
                   a_ ? a_ : "(null)", e_);                                    \
            g_fail++;                                                          \
        }                                                                      \
    } while (0)

/* 取第 i 行的文本（out 缓冲里每行各自 NUL 结尾）。 */
static const char *line_text(const char *out, const md_doc_t *doc, unsigned i)
{
    if (i >= doc->count) {
        return "";
    }
    return out + doc->lines[i].text_off;
}

/* ============================================================
 * ① 典型 AI 输出：逐行断言样式与文本
 * ============================================================ */
static void test_typical_ai_output(void)
{
    static const char *src =
        "### 解题思路\n"
        "\n"
        "这道题用**面积法**求解。\n"
        "\n"
        "- 先求底边长\n"
        "- 再求高\n"
        "\n"
        "1. 连接对角线\n"
        "2. 计算三角形面积\n"
        "\n"
        "**结论：答案是 12。**";

    char out[512];
    md_doc_t doc;
    int n = md_parse_str(src, out, sizeof(out), &doc);

    CHECK(n == 11);
    CHECK(doc.count == 11);

    /* 0: ### 标题 */
    CHECK(doc.lines[0].style == MD_STYLE_H3);
    CHECK_STR(line_text(out, &doc, 0), "解题思路");
    CHECK(doc.lines[0].bold == false);

    /* 1: 空行（段间距） */
    CHECK(doc.lines[1].style == MD_STYLE_BLANK);
    CHECK(doc.lines[1].text_len == 0);

    /* 2: 正文里带 ** —— 我们不做行内混排，但**也不能把 ** 露到屏上** */
    CHECK(doc.lines[2].style == MD_STYLE_TEXT);
    CHECK_STR(line_text(out, &doc, 2), "这道题用面积法求解。");
    CHECK(doc.lines[2].bold == false);

    /* 3: 空行 */
    CHECK(doc.lines[3].style == MD_STYLE_BLANK);

    /* 4-5: 无序列表 */
    CHECK(doc.lines[4].style == MD_STYLE_UL);
    CHECK_STR(line_text(out, &doc, 4), "先求底边长");
    CHECK(doc.lines[5].style == MD_STYLE_UL);
    CHECK_STR(line_text(out, &doc, 5), "再求高");

    /* 6: 空行 */
    CHECK(doc.lines[6].style == MD_STYLE_BLANK);

    /* 7-8: 有序列表 + 序号 */
    CHECK(doc.lines[7].style == MD_STYLE_OL);
    CHECK(doc.lines[7].ordinal == 1);
    CHECK_STR(line_text(out, &doc, 7), "连接对角线");
    CHECK(doc.lines[8].style == MD_STYLE_OL);
    CHECK(doc.lines[8].ordinal == 2);
    CHECK_STR(line_text(out, &doc, 8), "计算三角形面积");

    /* 9: 空行 */
    CHECK(doc.lines[9].style == MD_STYLE_BLANK);

    /* 10: 整行加粗 */
    CHECK(doc.lines[10].style == MD_STYLE_TEXT);
    CHECK(doc.lines[10].bold == true);
    CHECK_STR(line_text(out, &doc, 10), "结论：答案是 12。");
}

/* ============================================================
 * 标题分级：1→H1，2→H2，3 级及以上→H3
 * ============================================================ */
static void test_heading_levels(void)
{
    char out[256];
    md_doc_t doc;

    md_parse_str("# 一级\n## 二级\n### 三级\n#### 四级\n###### 六级", out, sizeof(out), &doc);
    CHECK(doc.count == 5);
    CHECK(doc.lines[0].style == MD_STYLE_H1);
    CHECK_STR(line_text(out, &doc, 0), "一级");
    CHECK(doc.lines[1].style == MD_STYLE_H2);
    CHECK_STR(line_text(out, &doc, 1), "二级");
    CHECK(doc.lines[2].style == MD_STYLE_H3);
    CHECK_STR(line_text(out, &doc, 2), "三级");
    CHECK(doc.lines[3].style == MD_STYLE_H3);
    CHECK_STR(line_text(out, &doc, 3), "四级");
    CHECK(doc.lines[4].style == MD_STYLE_H3);
    CHECK_STR(line_text(out, &doc, 4), "六级");

    /* 七级及以上也归 H3 档 —— 宁可降级，也不能把 "#######" 露到屏上 */
    md_parse_str("####### 七级", out, sizeof(out), &doc);
    CHECK(doc.count == 1);
    CHECK(doc.lines[0].style == MD_STYLE_H3);
    CHECK_STR(line_text(out, &doc, 0), "七级");
}

/* ============================================================
 * 列表标记的三种写法
 * ============================================================ */
static void test_list_markers(void)
{
    char out[256];
    md_doc_t doc;

    md_parse_str("- 短横线\n* 星号\n+ 加号", out, sizeof(out), &doc);
    CHECK(doc.count == 3);
    CHECK(doc.lines[0].style == MD_STYLE_UL);
    CHECK_STR(line_text(out, &doc, 0), "短横线");
    CHECK(doc.lines[1].style == MD_STYLE_UL);
    CHECK_STR(line_text(out, &doc, 1), "星号");
    CHECK(doc.lines[2].style == MD_STYLE_UL);
    CHECK_STR(line_text(out, &doc, 2), "加号");

    /* 列表项内容整行加粗 */
    md_parse_str("- **重点项**", out, sizeof(out), &doc);
    CHECK(doc.count == 1);
    CHECK(doc.lines[0].style == MD_STYLE_UL);
    CHECK(doc.lines[0].bold == true);
    CHECK_STR(line_text(out, &doc, 0), "重点项");

    /* "1." 后面没有空格 —— 不是列表项 */
    md_parse_str("1.没有空格", out, sizeof(out), &doc);
    CHECK(doc.count == 1);
    CHECK(doc.lines[0].style == MD_STYLE_TEXT);
}

/* ============================================================
 * ② 畸形输入：不崩、不越界
 * ============================================================ */
static void test_malformed(void)
{
    char out[256];
    md_doc_t doc;

    /* 空输入 */
    CHECK(md_parse_str("", out, sizeof(out), &doc) == 0);
    CHECK(doc.count == 0);

    /* 空串 + 零容量 */
    CHECK(md_parse("", 0, out, 0, &doc) == 0);
    CHECK(doc.count == 0);

    /* NULL 参数 → MD_ERR_INVALID，不崩 */
    CHECK(md_parse_str(NULL, out, sizeof(out), &doc) == MD_ERR_INVALID);
    CHECK(md_parse(NULL, 10, out, sizeof(out), &doc) == MD_ERR_INVALID);
    CHECK(md_parse("x", 1, NULL, sizeof(out), &doc) == MD_ERR_INVALID);
    CHECK(md_parse("x", 1, out, sizeof(out), NULL) == MD_ERR_INVALID);

    /* "###" 后无内容 —— 不崩，且不能把 ### 露到屏上 */
    md_parse_str("###", out, sizeof(out), &doc);
    CHECK(doc.count == 1);
    CHECK(doc.lines[0].style == MD_STYLE_H3);
    CHECK(doc.lines[0].text_len == 0);

    /* "**" 不配对 —— 不崩，且不能把 ** 露到屏上 */
    md_parse_str("**没配对", out, sizeof(out), &doc);
    CHECK(doc.count == 1);
    CHECK(doc.lines[0].bold == false);
    CHECK_STR(line_text(out, &doc, 0), "没配对");

    md_parse_str("结尾没配对**", out, sizeof(out), &doc);
    CHECK(doc.count == 1);
    CHECK_STR(line_text(out, &doc, 0), "结尾没配对");

    /* 只有一行 "**" */
    md_parse_str("**", out, sizeof(out), &doc);
    CHECK(doc.count == 1);
    CHECK(doc.lines[0].text_len == 0);

    /* 空的加粗包裹 "****" */
    md_parse_str("****", out, sizeof(out), &doc);
    CHECK(doc.count == 1);
    CHECK(doc.lines[0].bold == true);
    CHECK(doc.lines[0].text_len == 0);

    /* 单个 * 不是加粗 */
    md_parse_str("*", out, sizeof(out), &doc);
    CHECK(doc.count == 1);
    CHECK(doc.lines[0].bold == false);

    /* CRLF 换行 */
    md_parse_str("第一行\r\n第二行\r\n", out, sizeof(out), &doc);
    CHECK(doc.count == 2);
    CHECK_STR(line_text(out, &doc, 0), "第一行");
    CHECK_STR(line_text(out, &doc, 1), "第二行");

    /* 只有换行符 */
    md_parse_str("\n\n\n", out, sizeof(out), &doc);
    CHECK(doc.count == 3);
    CHECK(doc.lines[0].style == MD_STYLE_BLANK);
    CHECK(doc.lines[2].style == MD_STYLE_BLANK);
}

/* ============================================================
 * ③ 输出总长不超过 buffer（且不越界写）
 * ============================================================ */
static void test_no_overflow(void)
{
    /* 缓冲区后面放哨兵：越界写会立刻被发现 */
    static const size_t CAP = 64;
    unsigned char buf[CAP + 16];
    md_doc_t doc;

    memset(buf, 0xAA, sizeof(buf));

    static const char *src =
        "### 这是一个非常长的标题用来把缓冲区撑爆掉确保不会越界写\n"
        "- 第一项也写得很长很长很长很长很长很长很长很长很长\n"
        "- 第二项\n";
    int n = md_parse_str(src, (char *)buf, CAP, &doc);
    CHECK(n >= 0);

    /* 哨兵未被碰 */
    for (size_t i = CAP; i < sizeof(buf); i++) {
        CHECK(buf[i] == 0xAA);
    }

    /* 每行文本都能安全地读出 C 字符串（不越界） */
    for (unsigned i = 0; i < doc.count; i++) {
        const char *t = (const char *)buf + doc.lines[i].text_off;
        size_t l = strlen(t);
        CHECK(l <= doc.lines[i].text_len);
        CHECK(doc.lines[i].text_off + doc.lines[i].text_len < CAP);
    }
}

/* ============================================================
 * ⑤ 截断落在 UTF-8 字符边界
 * ============================================================ */
static void test_utf8_boundary(void)
{
    /* 每个汉字 3 字节；把容量卡在 3 的倍数 + 1 上，验证不会切出半个字 */
    static const size_t CAP = 22;
    unsigned char buf[CAP + 16];
    md_doc_t doc;

    memset(buf, 0xAA, sizeof(buf));

    static const char *src = "一二三四五六七八九十十一十二";
    md_parse_str(src, (char *)buf, CAP, &doc);
    CHECK(doc.count == 1);

    /* 截出来的文本必须是**完整**的 UTF-8：逐字符走一遍，不能停在半个字符上 */
    const char *t = (const char *)buf;
    size_t len = strlen(t);
    CHECK(len > 0);
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)t[i];
        size_t need;
        if (c < 0x80) {
            need = 1;
        } else if ((c & 0xE0) == 0xC0) {
            need = 2;
        } else if ((c & 0xF0) == 0xE0) {
            need = 3;
        } else if ((c & 0xF8) == 0xF0) {
            need = 4;
        } else {
            need = 0; /* 非法首字节 */
        }
        CHECK(need > 0);
        if (need == 0) {
            break;
        }
        /* 这个字符的每一个续字节都必须在长度内 */
        CHECK(i + need <= len);
        for (size_t k = 1; k < need; k++) {
            CHECK(((unsigned char)t[i + k] & 0xC0) == 0x80);
        }
        i += need;
    }
    CHECK(i == len); /* 正好走到末尾 —— 没有半个字符悬着 */

    /* 哨兵未被碰 */
    for (size_t i = CAP; i < CAP + 16; i++) {
        CHECK(buf[i] == 0xAA);
    }
}

/* ============================================================
 * 行数上限
 * ============================================================ */
static void test_max_lines(void)
{
    char out[4096];
    md_doc_t doc;
    char src[4096];

    size_t n = 0;
    for (int i = 0; i < MD_MAX_LINES + 20; i++) {
        n += (size_t)snprintf(src + n, sizeof(src) - n, "第%d行\n", i);
    }

    int r = md_parse_str(src, out, sizeof(out), &doc);
    CHECK(r == MD_MAX_LINES);
    CHECK(doc.count == MD_MAX_LINES);
}

/* ============================================================
 * ④ 屏上不得残留 Markdown 标记
 * ============================================================ */
static void test_no_marker_leak(void)
{
    static const char *src =
        "### 标题\n"
        "**整行加粗**\n"
        "- 列表项 **内嵌加粗**\n"
        "1. 有序项\n"
        "正文里有 ** 没配对的标记\n"
        "行内混排 前缀**重点**后缀\n";

    char out[512];
    md_doc_t doc;
    md_parse_str(src, out, sizeof(out), &doc);

    for (unsigned i = 0; i < doc.count; i++) {
        const char *t = line_text(out, &doc, i);
        CHECK(strchr(t, '#') == NULL);
        CHECK(strchr(t, '*') == NULL);
    }
}

int main(void)
{
    test_typical_ai_output();
    test_heading_levels();
    test_list_markers();
    test_malformed();
    test_no_overflow();
    test_utf8_boundary();
    test_max_lines();
    test_no_marker_leak();

    if (g_fail == 0) {
        printf("ALL PASS\n");
        return 0;
    }
    printf("%d FAILED\n", g_fail);
    return 1;
}
