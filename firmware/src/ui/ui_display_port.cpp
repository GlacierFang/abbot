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

/*
 * 首帧整屏刷新用的全屏缓冲。
 *
 * LVGL 8.3 的 lv_disp_drv_register() 里有硬条件：
 *   if(driver->full_refresh && draw_buf->size < hor_res * ver_res)
 *       driver->full_refresh = 0;      // 直接被你降级！
 * 所以 40 行缓冲下 full_refresh=1 根本不会生效（已看 lv_hal_disp.c:203 确认）。
 *
 * 真机探针也验证了这一点：
 *   [ui-flush] #1 total_bbox=(0,0)-(319,39)   ← 永远只刷顶部 40 行
 *
 * 所以改用一块整屏缓冲（320*480*2 = 300KB，PSRAM 8MB 放得下），
 * 首帧用 full_refresh=1 强制画完整屏，之后切回 40 行局部刷新。
 */
#define UI_FULL_BUF_PX ((size_t)LCD_WIDTH * (size_t)LCD_HEIGHT)

/* 诊断计数：黑屏排查用。flush 一次都没被调用 = LVGL 没在刷；
 * 调用了但面板不亮 = hal_display 侧问题。 */
static uint32_t s_flush_count = 0;
static int32_t s_flush_min_x = 0, s_flush_min_y = 0;
static int32_t s_flush_max_x = 0, s_flush_max_y = 0;

/* 首帧强制整屏刷新还在进行中（注册时 full_refresh=1）。
 * 整屏扫完一遍后设为 false，并把驱动切回局部刷新。 */
static bool s_first_full_refresh_pending = false;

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

    /*
     * 首帧整屏刷完成 —— 切回局部刷新。
     *
     * full_refresh=1 时 LVGL 会竖向分块把整屏逐块刷出来，
     * 最后一块的 area->y2 就是屏幕底部（ver_res-1 = 479）。
     * 看到它就把 full_refresh 关掉，以后只刷脏区，不浪费 SPI 带宽。
     */
    if (s_first_full_refresh_pending && area->y2 >= (s_disp_drv.ver_res - 1)) {
        s_first_full_refresh_pending = false;
        /* 注意：lv_disp_drv_register() 会拷贝驱动结构，
         * 所以必须改 LVGL 实际使用的 driver，而不是局部 s_disp_drv。 */
        lv_disp_t *d = lv_disp_get_default();
        if (d != NULL && d->driver != NULL) {
            d->driver->full_refresh = 0;
        }
        s_disp_drv.full_refresh = 0;
        Serial.printf("[ui-flush] first full refresh done (#%u), switch to partial\n",
                      (unsigned)s_flush_count);
    }
}

void ui_display_port_init(void)
{
    lv_init();

    size_t px = (size_t)LCD_WIDTH * UI_DRAW_BUF_LINES;
    /* 首帧整屏刷新必须要一块整屏缓冲（见 UI_FULL_BUF_PX 注释）：
     * 只给一块（buf_b = NULL），full_refresh 单缓冲模式。
     * 用完首帧后这块缓冲仍然可用作普通渲染缓冲，不浪费。 */
    size_t full_px = UI_FULL_BUF_PX;
    if (psramFound()) {
        s_buf_a = (lv_color_t *)heap_caps_malloc(full_px * sizeof(lv_color_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (s_buf_a == NULL) {
        /* 没有 PSRAM 就别想整屏刷了 —— 退回 40 行局部刷新，
         * 至少能开机，黑屏问题留给下一阶段。 */
        full_px = px;
        s_buf_a = (lv_color_t *)malloc(px * sizeof(lv_color_t));
        s_buf_b = (lv_color_t *)malloc(px * sizeof(lv_color_t));
    }
    if (s_buf_a == NULL) {
        Serial.printf("[ui] FATAL: draw buffer alloc failed\n");
        return;
    }

    lv_disp_draw_buf_init(&s_draw_buf, s_buf_a, s_buf_b, full_px);

    /*
     * 黑屏修法（真机日志定案）：
     *
     * 探针数据说明一切：
     *   [ui-flush] #1 area=(0,0)-(319,39) total_bbox=(0,0)-(319,39)
     *   flush 一直在涨，但累计重绘区域永远只有顶部 40 行（= draw buffer 高）。
     *   480 行的屏，剩下 440 行从来没被写过 —— 所以黑屏。
     *
     * 原因：main.cpp 的红/绿/蓝自检和开机图都是
     * ui_boot_screen_show() 直接写面板的，绕过 LVGL；
     * 而 full_refresh = 0 时 LVGL 只刷「对象报上来且与实际有差异」的脏区，
     * 它以为屏幂内容还是自己的默认背景，大片区域永远不算脏。
     * lv_obj_invalidate(lv_scr_act()) 也救不了 —— 那也只是标脏，
     * 脏区合并后仍然受 inv_buf 与分块刷新限制（已看 lv_refr.c:235 确认）。
     *
     * 唯一无条件整屏刷新的分支是 lv_refr.c:636 的
     *   if(driver->full_refresh || driver->direct_mode)
     * 所以：注册时先置 full_refresh = 1，让首帧强制整屏刷一次；
     * 首帧完成后在 flush 回调里自己切回 0，以后照旧局部刷新（不牺牲性能）。
     */
    s_first_full_refresh_pending = true;

    lv_disp_drv_init(&s_disp_drv);
    s_disp_drv.hor_res = LCD_WIDTH;
    s_disp_drv.ver_res = LCD_HEIGHT;
    s_disp_drv.flush_cb = ui_flush_cb;
    s_disp_drv.draw_buf = &s_draw_buf;
    s_disp_drv.full_refresh = 1;
    s_disp_drv.direct_mode = 0;
    lv_disp_drv_register(&s_disp_drv);

    Serial.printf("[ui] display port ready %dx%d buf=%d lines\n",
                  LCD_WIDTH, LCD_HEIGHT, UI_DRAW_BUF_LINES);
    /* 关键诊断：LVGL 缓冲的字节序到底是高字节先行还是低字节先行。
     * 搬运层已经统一做了一次交换；如果这里显示 LVGL 自己已经交换过，
     * 那就成了二次交换，颜色会再次反过来。 */
    Serial.printf("[ui] depth=%d swap=%d\n",
                  (int)LV_COLOR_DEPTH, (int)LV_COLOR_16_SWAP);
    {
        lv_color_t probe = lv_color_make(0xEF, 0x7D, 0x00);
        const uint8_t *b = (const uint8_t *)&probe;
        Serial.printf("[ui] probe bytes=%02X %02X\n",
                      (unsigned)b[0], (unsigned)b[1]);
    }
}

void ui_display_port_tick(uint32_t elapsed_ms)
{
    lv_tick_inc(elapsed_ms);
}

uint32_t ui_display_port_flush_count(void)
{
    return s_flush_count;
}
