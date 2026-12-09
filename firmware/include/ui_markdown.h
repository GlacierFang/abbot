/**
 * ui_markdown.h —— Markdown **子集**解析器（纯 C，不依赖 Arduino.h / LVGL）
 *
 * 契约来源: docs/abbot-硬件接线补齐-模块拆分.md §三 L-1（公共基础能力）、
 *           同文档 §二 F4-3（AI 解析结果按 Markdown 渲染）的支持范围。
 *
 * 为什么单独抽出来：
 *   - Markdown 渲染是 F4-3 的前置（L-1 先落地，F4-3 再消费）；
 *   - 它是**纯文本处理**，不碰屏幕、不碰网络、不碰 TF 卡，
 *     因此可以在主机侧用 gcc 直接编译并跑单测（见 test/test_ui_markdown.c）；
 *   - 本模块**只出「行 + 样式」**，不出字号、不出缩进、不出颜色 ——
 *     那些是 UI 层的决定（见 F4-3 约束：字号只用现有 12/16/20 三套）。
 *
 * 支持范围（**就这么少**，其余一律当正文处理）：
 *   - 标题：`#` ~ `######`（1~2 级映射到 H1/H2，3 级及以上映射到 H3）
 *   - 无序列表：`- ` / `* ` / `+ `
 *   - 有序列表：`1. `（数字 + 点 + 空格）
 *   - 加粗：**整行** `**文字**`（不做行内片段，行内混排不支持）
 *   - 空行：作为段间距保留
 * 不做：行内混排、代码块、表格、链接、引用。
 *
 * 输出布局（调用方给的 out 缓冲，**每行文本各自 NUL 结尾**）：
 *   [行0文本]\0[行1文本]\0[行2文本]\0...
 * 每行只记「样式 + 文本起点 + 长度」，因此 UI 层可以直接
 * `lv_label_set_text(out + line.text_off)` 取到该行的 C 字符串。
 *
 * 铁律:
 *   1. 输出总长**永不超过**调用方给的 out_cap（截断时按 UTF-8 字符边界切，
 *      绝不切出半个汉字）；
 *   2. 行数永不超过 MD_MAX_LINES；
 *   3. 不崩、不越界：空输入 / 超长输入 / 畸形 Markdown（`###` 后无内容、
 *      `**` 不配对）都必须正常返回。
 */
#ifndef ABBOT_UI_MARKDOWN_H
#define ABBOT_UI_MARKDOWN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 一次解析最多产出的行数。超出部分直接丢弃（不报错）。 */
#define MD_MAX_LINES 64

/* ===================== 行样式 ===================== */
typedef enum {
    MD_STYLE_TEXT = 0, /* 正文 */
    MD_STYLE_H1,       /* 标题 1 */
    MD_STYLE_H2,       /* 标题 2 */
    MD_STYLE_H3,       /* 标题 3（### 及更深一律归这一档） */
    MD_STYLE_UL,       /* 无序列表项 */
    MD_STYLE_OL,       /* 有序列表项 */
    MD_STYLE_BLANK,    /* 空行（段间距） */
} md_style_t;

/* ===================== 一行 ===================== */
typedef struct {
    md_style_t style;  /* 行样式 */
    uint16_t text_off; /* 文本在 out 缓冲中的字节起点 */
    uint16_t text_len; /* 文本字节长度（不含结尾的 NUL） */
    uint16_t ordinal;  /* 有序列表的序号（1 起）；其余样式为 0 */
    bool bold;         /* 整行加粗（**文字**） */
} md_line_t;

/* ===================== 解析结果 ===================== */
typedef struct {
    md_line_t lines[MD_MAX_LINES];
    uint16_t count; /* 实际产出的行数 */
} md_doc_t;

/* 返回码：解析成功返回产出的行数（>=0）；参数非法返回 MD_ERR_INVALID。 */
#define MD_ERR_INVALID (-1)

/**
 * 解析一段 Markdown 文本。
 *
 * @param src      源文本（**不必** NUL 结尾）
 * @param src_len  源长度（字节）
 * @param out      调用方提供的输出缓冲（各行文本依次存放，每行 NUL 结尾）
 * @param out_cap  out 的容量（字节）
 * @param doc      解析结果（行样式 + 文本起点/长度）
 * @return 产出的行数；参数非法返回 MD_ERR_INVALID
 *
 * 截断行为（不报错，静默截断）：
 *   - out 装不下 → 停止解析，已写出的部分保持完整（UTF-8 边界）
 *   - 行数超过 MD_MAX_LINES → 停止解析
 */
int md_parse(const char *src, size_t src_len,
             char *out, size_t out_cap,
             md_doc_t *doc);

/** 同 md_parse，但源以 NUL 结尾（按 strlen 取长度）。 */
int md_parse_str(const char *src,
                 char *out, size_t out_cap,
                 md_doc_t *doc);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_UI_MARKDOWN_H */
