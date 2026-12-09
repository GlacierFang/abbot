/*
 * ui_font.h —— 界面用字库
 *
 * LVGL 内置的 Montserrat 没有汉字, 中文界面必须自带字库。
 * 这些字库是**裁剪版**: 只含界面实际用到的字符 (中文 + ASCII),
 * 由 Noto Sans CJK SC 裁剪生成, 4bpp。
 *
 * 分档 (2026-11-27): 原来只有 16px 一档, 标题/正文/状态行/提示全是同一个字号,
 * 层级只能靠位置和留白硬凑。分档后 (实际接线见 src/ui/ui_pages.cpp 的 ui_styles_init):
 *   - ui_font_cn_16  页面标题
 *   - ui_font_cn_12  正文 / 列表行 / 状态行 / 底部提示 / 行尾元信息（与模拟屏 11~12px 同口径）
 *   - ui_font_cn_20  大数字强调（番茄钟倒计时）
 *
 * 重新裁剪: firmware/tools/gen_font.sh (一次产出全部档位)
 */
#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 裁剪字库 (src/ui/fonts/ui_font_cn_<size>.c 由 tools/gen_font.sh 生成) */
extern const lv_font_t ui_font_cn_20;
extern const lv_font_t ui_font_cn_16;
extern const lv_font_t ui_font_cn_12;

/* 城市名**补充字库**（F9-3，tools/gen_font.sh 生成）——
 * 只含 264 个城市字，主字库里没有的那些。
 * 通过 LVGL 的 font fallback 链挂在主字库后面:
 * 主字库一个字节不动，已有文字渲染逐像素不变，只有缺的那个字走补充字库。 */
extern const lv_font_t ui_font_city_16;
extern const lv_font_t ui_font_city_12;

/* 阅读字库（F7-3）：12px / 4bpp / **GB2312 全集 6878 字**（6763 汉字 + ASCII + 界面符号）。
 * 源文件：src/ui/fonts/ui_font_read_12.c（Noto Sans CJK，SIL OFL 1.1；
 *   授权见同目录 LICENSE-SourceHanSans-OFL.txt）。
 *
 * **只给书里的文字用**（正文 / 章节名 / 书名）；界面自己的文案仍走界面字库
 * （界面字库只有 979 字，但界面文案就那么些，够用）。
 *
 * 为什么正文要单独一份：F7-2 走查实测「真书正文大面积渲染成方块」——
 * 界面字库只有 979 字，书里的生僻字它根本没有。
 *
 * 重新生成: tools/gen_font.sh（READ=1 SIZES=12），字符集见
 * tools/font_charset_reading.txt。字形齐全由 test/test_read_font_glyphs.c 把关。 */
extern const lv_font_t ui_font_read_12;

#ifdef __cplusplus
}
#endif
