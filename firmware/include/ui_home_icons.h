/*
 * ui_home_icons.h —— 首页 7 个功能图标
 *
 * 由 tools/gen_home_assets.py 自动生成 —— 不要手改。
 * 改网格位置要改 tools/gen_home_assets.py 里的 COL_X / ROW_Y 后重跑脚本。
 *
 * 图标数组是 RGB565、LVGL 原生 16 位色内存布局（与 wifi_bg.c 同一约定），
 * 可直接作为 lv_img_dsc_t (LV_IMG_CF_TRUE_COLOR) 的数据源。
 * 每张图标已在构建期合成到背景图上对应的区域，故为不透明图。
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UI_HOME_ICON_W 72
#define UI_HOME_ICON_H 72
#define UI_HOME_ICON_PIXELS (UI_HOME_ICON_W * UI_HOME_ICON_H)
#define UI_HOME_ICON_COUNT 7

/* 网格几何（页面坐标，y=0 是屏幕顶） */
#define UI_HOME_COL_X0 8
#define UI_HOME_COL_X1 85
#define UI_HOME_COL_X2 162
#define UI_HOME_COL_X3 239
#define UI_HOME_ROW_Y0 158
#define UI_HOME_ROW_Y1 262
#define UI_HOME_GRID_COLS 4
#define UI_HOME_GRID_ROWS 2
/* 图标底边到名称顶边的间距 */
#define UI_HOME_LABEL_GAP 4

extern const uint16_t ui_home_icon_0[UI_HOME_ICON_PIXELS];
extern const uint16_t ui_home_icon_1[UI_HOME_ICON_PIXELS];
extern const uint16_t ui_home_icon_2[UI_HOME_ICON_PIXELS];
extern const uint16_t ui_home_icon_3[UI_HOME_ICON_PIXELS];
extern const uint16_t ui_home_icon_4[UI_HOME_ICON_PIXELS];
extern const uint16_t ui_home_icon_5[UI_HOME_ICON_PIXELS];
extern const uint16_t ui_home_icon_6[UI_HOME_ICON_PIXELS];

#ifdef __cplusplus
}
#endif
