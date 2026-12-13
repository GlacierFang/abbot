/*
 * ui_boot_screen.c —— 开机画面
 *
 * 契约: abbot/doc/02 §3.1（ST7796S 竖屏 320×480, SPI 40MHz）
 *
 * 做法:
 *   - 图是编译进固件的 RGB565 静态数组 (src/ui/boot_image.c, 由
 *     tools/gen_boot_image.py 从 abbot/ui/poweron.png 生成), 不依赖 TF 卡与网络。
 *   - 数组内存字节序为大端 (MSB 先行), 与 ST7796S 的 16bit 收包顺序一致,
 *     也与 lv_conf.h 的 LV_COLOR_16_SWAP=1 下 LVGL color_t 的内存布局一致,
 *     所以图和 UI 走同一条 hal_display_blit_rgb565 通道, 颜色不会偏。
 *   - SPI 的 DMA 不能直接读 flash, 必须先把图搬进内部 SRAM 再逐块刷,
 *     所以按 20 行一块 memcpy + blit。
 *
 * 时机: main.cpp 在 hal_display_init() 之后、逐档点亮背光之前调用本函数。
 * 背光此时还是 0, 逐档点亮的过程正好把开机图"显影"出来; 之后 UI 首帧盖住它。
 */
#include "ui_boot_screen.h"

#include <Arduino.h>
#include <string.h>

#include "hal_shared.h"
#include "ui_boot_image.h"

/* 一次搬进 SRAM 的行数: 320 * 20 * 2 = 12800 字节, 内部 SRAM 放得下 */
#define UI_BOOT_BLOCK_LINES 20

/* 内部 SRAM 常驻块缓冲 (bss, 不占 flash) */
static uint16_t s_block[UI_BOOT_IMAGE_WIDTH * UI_BOOT_BLOCK_LINES];

void ui_boot_screen_show(void)
{
    /* ui_boot_image[] 里的值在生成时已经做过字节交换（例：真值 0xEF7D
     * 存成 0x7DEF），而 hal_display 的搬运层会对"逻辑值"再做一次交换。
     * 两边约定不一致，直接 memcpy 就会多交换一次、颜色全错。
     * 所以拷进 s_block 时先换回来，让下游只看到逻辑 RGB565 值。
     * （2026-12-14 真机：红绿蓝正常但开机图偏色，就是这条引起的。） */
    const size_t n = (size_t)UI_BOOT_IMAGE_WIDTH * UI_BOOT_BLOCK_LINES;
    for (int y = 0; y < UI_BOOT_IMAGE_HEIGHT; y += UI_BOOT_BLOCK_LINES) {
        const uint16_t *src = &ui_boot_image[(size_t)y * UI_BOOT_IMAGE_WIDTH];
        for (size_t i = 0; i < n; i++) {
            s_block[i] = (uint16_t)((src[i] >> 8) | (src[i] << 8));
        }
        hal_display_blit_rgb565(0, y, UI_BOOT_IMAGE_WIDTH, UI_BOOT_BLOCK_LINES, s_block);
    }
}

/* 面板通路自检 —— 见 ui_boot_screen.h 的说明。
 * 整屏填单一颜色分块刷出：红 0xF800 / 绿 0x07E0 / 蓝 0x001F。 */
void ui_display_selftest_colors(void)
{
    static const uint16_t kColors[3] = {0xF800, 0x07E0, 0x001F};
    for (int c = 0; c < 3; c++) {
        /* 字节交换统一由 hal_display 的搬运层完成（见 lcd_write_pixels），
         * 这里给标准 RGB565 值即可，不要再自己交换一次。 */
        const uint16_t color = kColors[c];
        for (int y = 0; y < UI_BOOT_IMAGE_HEIGHT; y += UI_BOOT_BLOCK_LINES) {
            int rows = UI_BOOT_IMAGE_HEIGHT - y;
            if (rows > UI_BOOT_BLOCK_LINES) {
                rows = UI_BOOT_BLOCK_LINES;
            }
            for (int r = 0; r < rows; r++) {
                for (int x = 0; x < UI_BOOT_IMAGE_WIDTH; x++) {
                    s_block[(size_t)r * UI_BOOT_IMAGE_WIDTH + x] = color;
                }
            }
            hal_display_blit_rgb565(0, y, UI_BOOT_IMAGE_WIDTH, rows, &s_block[0]);
        }
        delay(1500);   /* 加长：纯色自检是判断颜色对/几何错的肉眼依据 */
    }
}
