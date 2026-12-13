/*
 * ui_display_port.cpp —— LVGL 与 ST7796S 屏幕的显示端口
 *
 * 契约: abbot/doc/03 §二（320x480 竖屏三区）、doc/02 §3.1（LovyanGFX, SPI 40MHz）
 *
 * 分工:
 *   - 屏幕的 SPI/DMA 全部由 hal_display 持有, UI 层**不碰 SPI**。
 *   - 本文件只做 LVGL 侧的缓冲与 flush 回调, 像素搬运交给 hal_display 的内部桥。
 *   - 缓冲区放 PSRAM（8MB OPI PSRAM）, 单块 320x40 像素 = 25.6KB。
 */
#include "ui_display_port.h"

#include <Arduino.h>
#include <esp_heap_caps.h>

#include "board_config.h"
#include "hal_shared.h"
#include "lvgl.h"

static lv_disp_draw_buf_t s_draw_buf;
static lv_disp_drv_t s_disp_drv;
static lv_color_t *s_buf_a = NULL;
static lv_color_t *s_buf_b = NULL;

#define UI_DRAW_BUF_LINES 40

/* 绘制缓冲：两块 40 行（各 25.6KB）。
 * 历史上为了首帧强制整屏刷新曾用过一块 300KB 整屏缓冲；
 * 现在整屏刷新由 ui_router_init() 里的 lv_obj_invalidate 触发，
 * 不再需要那块大缓冲，已撤掉以节省 PSRAM。 */

/* 诊断计数：黑屏排查用。flush 一次都没被调用 = LVGL 没在刷；
 * 调用了但面板不亮 = hal_display 侧问题。 */
static uint32_t s_flush_count = 0;
static int32_t s_flush_min_x = 0, s_flush_min_y = 0;
static int32_t s_flush_max_x = 0, s_flush_max_y = 0;

static void ui_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_p)
{
    int32_t w = area->x2 - area->x1 + 1;
    int32_t h = area->y2 - area->y1 + 1;
    if (w <= 0 || h <= 0) {
        lv_disp_flush_ready(drv);
        return;
    }

    if (s_flush_count == 0) {
        s_flush_min_x = area->x1;
        s_flush_min_y = area->y1;
        s_flush_max_x = area->x2;
        s_flush_max_y = area->y2;
    } else {
        if (area->x1 < s_flush_min_x) s_flush_min_x = area->x1;
        if (area->y1 < s_flush_min_y) s_flush_min_y = area->y1;
        if (area->x2 > s_flush_max_x) s_flush_max_x = area->x2;
        if (area->y2 > s_flush_max_y) s_flush_max_y = area->y2;
    }
    s_flush_count++;

    /*
     * 内容探针（关键）：selftest 红/绿/蓝和开机图都能正常显示，
     * 说明 hal_display_blit_rgb565() 通路是通的。
     * 那黑屏就只剩一种可能：LVGL 交给我们的像素本身就是黑的。
     * 这里数一下前 64 个像素里有几个非零，以及第一个非零值。
     * 全零 = LVGL 画出来就是黑；有非零 = 通路/字节序/窗口问题。
     */
    if (s_flush_count <= 3) {
        const uint16_t *px16 = (const uint16_t *)color_p;
        uint32_t nz = 0;
        uint16_t first_nz = 0;
        int32_t total = w * h;
        int32_t limit = (total < 64) ? total : 64;
        for (int32_t i = 0; i < limit; i++) {
            if (px16[i] != 0) {
                if (nz == 0) {
                    first_nz = px16[i];
                }
                nz++;
            }
        }
        Serial.printf("[ui-px] #%u %dx%d nz=%u/%d first=0x%04X\n",
                      (unsigned)s_flush_count, (int)w, (int)h,
                      (unsigned)nz, (int)limit, (unsigned)first_nz);
    }

    /* 像素搬运交给屏幕 HAL, UI 层不碰 SPI */
    hal_display_blit_rgb565(area->x1, area->y1, w, h, (const uint16_t *)color_p);

    lv_disp_flush_ready(drv);

    /* 第 1 次和第 50 次 flush 各打一行，足够判断有没有真的在刷 */
    if (s_flush_count == 1 || s_flush_count == 50) {
        Serial.printf("[ui-flush] #%u area=(%d,%d)-(%d,%d) total_bbox=(%d,%d)-(%d,%d)\n",
                      (unsigned)s_flush_count,
                      (int)area->x1, (int)area->y1, (int)area->x2, (int)area->y2,
                      (int)s_flush_min_x, (int)s_flush_min_y,
                      (int)s_flush_max_x, (int)s_flush_max_y);
    }

}

void ui_display_port_init(void)
{
    lv_init();

    /* 两块 40 行缓冲（各 320*40*2 = 25.6KB），交替使用。
     * 之前为了首帧整屏刷新，用了一块 300KB 的整屏缓冲，
     * 现在整屏刷新由 ui_router_init() 的 lv_obj_invalidate 触发，
     * 不再需要那块大缓冲 —— 省下 250KB PSRAM。
     *
     * 缓冲放 PSRAM：LVGL 只做 CPU 读写，真正喂 DMA 的是搬运层里
     * 的中转缓冲（内部 RAM），所以 PSRAM 不影响传输。 */
    const size_t px = (size_t)LCD_WIDTH * UI_DRAW_BUF_LINES;
    const size_t bytes = px * sizeof(lv_color_t);
    s_buf_a = (lv_color_t *)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_buf_b = (lv_color_t *)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_buf_a == NULL || s_buf_b == NULL) {
        if (s_buf_a != NULL) { free(s_buf_a); s_buf_a = NULL; }
        if (s_buf_b != NULL) { free(s_buf_b); s_buf_b = NULL; }
        s_buf_a = (lv_color_t *)malloc(bytes);
        s_buf_b = (lv_color_t *)malloc(bytes);
    }
    if (s_buf_a == NULL || s_buf_b == NULL) {
        Serial.printf("[ui] FATAL: draw buffer alloc failed\n");
        return;
    }

    lv_disp_draw_buf_init(&s_draw_buf, s_buf_a, s_buf_b, px);

    lv_disp_drv_init(&s_disp_drv);
    s_disp_drv.hor_res = LCD_WIDTH;
    s_disp_drv.ver_res = LCD_HEIGHT;
    s_disp_drv.flush_cb = ui_flush_cb;
    s_disp_drv.draw_buf = &s_draw_buf;
    s_disp_drv.full_refresh = 0;   /* 整屏刷新由 lv_obj_invalidate 触发，不靠驱动标志 */
    s_disp_drv.direct_mode = 0;
    lv_disp_drv_register(&s_disp_drv);

    Serial.printf("[ui] display port ready %dx%d buf=%d lines x2\n",
                  LCD_WIDTH, LCD_HEIGHT, UI_DRAW_BUF_LINES);
    Serial.printf("[ui] depth=%d swap=%d\n",
                  (int)LV_COLOR_DEPTH, (int)LV_COLOR_16_SWAP);
}

void ui_display_port_tick(uint32_t elapsed_ms)
{
    lv_tick_inc(elapsed_ms);
}

uint32_t ui_display_port_flush_count(void)
{
    return s_flush_count;
}
