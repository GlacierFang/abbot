/*
 * ui_unibg.h —— 通用背景图（全 App 共用一份）
 *
 * 由 tools/gen_home_assets.py 从 abbot/ui/unibg.png 生成 (src/ui/unibg.c)。
 *
 * 数组是 RGB565、LVGL 原生 16 位色内存布局 —— 与 src/ui/wifi_bg.c 同一约定，
 * 可直接作为 lv_img_dsc_t (LV_IMG_CF_TRUE_COLOR) 的数据源。
 * 前提: lv_conf.h 里 LV_IMG_CACHE_DEF_SIZE 必须是 0（图缓存会把这 300KB
 * 搬进 LVGL 堆，而 LV_MEM_SIZE 只有 48KB）。
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UI_UNIBG_WIDTH 320
#define UI_UNIBG_HEIGHT 480
#define UI_UNIBG_PIXELS (UI_UNIBG_WIDTH * UI_UNIBG_HEIGHT)

extern const uint16_t ui_unibg[UI_UNIBG_PIXELS];

#ifdef __cplusplus
}
#endif
