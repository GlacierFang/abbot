/**
 * hal_display_lggfx.cpp —— ST7796S 竖屏驱动（LovyanGFX 后端）
 *
 * 与 hal_display.cpp（自写 SPI 后端）提供同一组 hal_display_* 符号，
 * 由 platformio.ini 的 build_src_filter 二选一编译。
 *
 * 为什么切到这个后端：
 *   自写驱动两次栽在自己写的细节上 ——
 *     1) spi_device_polling_transmit 的返回值被丢掉，超长传输静默失败；
 *     2) lcd_cmd() 只把 DC 拉低、不拉回高，0x2C 之后的整块像素被面板
 *        当命令执行，画面全花。
 *   这两类正是成熟库内部已经处理好的事，不该由本项目维护。
 *
 * 保留自写实现的部分（都有真机依据）：
 *   - 初始化序列：沿用屏厂 STM32 例程的寄存器值，在 LGFX init 之后再回放一遍；
 *   - 背光：纯 GPIO 直驱（LEDC 在本板曾出现配置成功但屏幕不亮）。
 *
 * 像素字节契约（与自写后端一致，来自真机验证）：
 *   调用方给的像素在内存里已经是"高字节在前"，这里 writePixels(..., false)
 *   原样发出，不做交换。
 */
#include "hal_interfaces.h"

#include <Arduino.h>

#include "board_config.h"
#include "hal_shared.h"

#include <LovyanGFX.hpp>

/* 5 档亮度表（doc/02 §3.1）—— 当前 GPIO 直驱，只区分亮/灭，
 * 档位值保留给将来接回 PWM。 */
static const uint8_t kBacklightLevels[6] = {0, 50, 110, 180, 255, 255};

static uint8_t s_backlight_level = 0;
static uint8_t s_backlight_value = 0;

class AbbotDisplay : public lgfx::v1::LGFX_Device {
    lgfx::v1::Bus_SPI bus_;
    lgfx::v1::Panel_ST7796 panel_;

public:
    AbbotDisplay(void)
    {
        {
            auto cfg = bus_.config();
            cfg.spi_host = SPI2_HOST;
            cfg.spi_mode = 0;
            cfg.freq_write = LCD_SPI_FREQ_HZ;
            cfg.freq_read = 16000000;
            cfg.spi_3wire = false;
            cfg.use_lock = true;
            cfg.pin_sclk = LCD_PIN_SCLK;
            cfg.pin_mosi = LCD_PIN_MOSI;
            cfg.pin_miso = -1;
            cfg.pin_dc = LCD_PIN_DC;
            bus_.config(cfg);
            panel_.setBus(&bus_);
        }
        {
            auto cfg = panel_.config();
            cfg.pin_cs = LCD_USE_HARDWARE_CS ? LCD_PIN_CS : -1;
            cfg.pin_rst = LCD_PIN_RST;
            cfg.pin_busy = -1;
            cfg.panel_width = LCD_WIDTH;
            cfg.panel_height = LCD_HEIGHT;
            cfg.memory_width = LCD_WIDTH;
            cfg.memory_height = LCD_HEIGHT;
            cfg.offset_x = 0;
            cfg.offset_y = 0;
            cfg.offset_rotation = 0;
            cfg.dummy_read_pixel = 8;
            cfg.dummy_read_bits = 1;
            cfg.readable = false;
            cfg.dlen_16bit = false;
            cfg.bus_shared = false;
            panel_.config(cfg);
        }
        setPanel(&panel_);
    }
};

static AbbotDisplay s_display;

/* 屏厂 STM32 例程的初始化序列（lcd_init.c），逐字节回放。 */
static void vendor_st7796s_init(AbbotDisplay &disp)
{
    static const uint8_t kDoca[8] = {0x40, 0x82, 0x07, 0x18, 0x27, 0x0A, 0xB6, 0x33};
    static const uint8_t kGammaP[14] = {0xF0, 0x01, 0x06, 0x0F, 0x12, 0x1D, 0x36, 0x54,
                                        0x44, 0x0C, 0x18, 0x16, 0x13, 0x15};
    static const uint8_t kGammaN[14] = {0xF0, 0x01, 0x05, 0x0A, 0x0B, 0x07, 0x32, 0x44,
                                        0x44, 0x0C, 0x18, 0x17, 0x13, 0x16};

    pinMode(LCD_PIN_RST, OUTPUT);
    digitalWrite(LCD_PIN_RST, LOW);
    delay(100);
    digitalWrite(LCD_PIN_RST, HIGH);
    delay(200);

    disp.writeCommand(0x11);
    delay(120);
    disp.writeCommand(0xF0); disp.writeData(0xC3);
    disp.writeCommand(0xF0); disp.writeData(0x96);
    disp.writeCommand(0x36); disp.writeData(LCD_MADCTL);
    disp.writeCommand(0x3A); disp.writeData(0x05);
    disp.writeCommand(0xE8);
    for (int i = 0; i < 8; i++) {
        disp.writeData(kDoca[i]);
    }
    disp.writeCommand(0xC5); disp.writeData(0x27);
    disp.writeCommand(0xC2); disp.writeData(0xA7);
    disp.writeCommand(0xE0);
    for (int i = 0; i < 14; i++) {
        disp.writeData(kGammaP[i]);
    }
    disp.writeCommand(0xE1);
    for (int i = 0; i < 14; i++) {
        disp.writeData(kGammaN[i]);
    }
    disp.writeCommand(0xF0); disp.writeData(0x3C);
    disp.writeCommand(0xF0); disp.writeData(0x69);
    disp.writeCommand(0x29);
}

static void bl_apply(uint8_t value)
{
    s_backlight_value = value;
    digitalWrite(LCD_PIN_BL, value > 0 ? HIGH : LOW);
}

hal_status_t hal_display_init(void)
{
    pinMode(LCD_PIN_BL, OUTPUT);
    digitalWrite(LCD_PIN_BL, LOW);
    s_backlight_level = 0;
    s_backlight_value = 0;

    bool ok = false;
    try {
        ok = s_display.init();
    } catch (...) {
        ok = false;
    }
    if (!ok) {
        Serial.println("[hal_display] LGFX init FAILED");
        return HAL_ERR_IO;
    }

    s_display.setRotation(0);
    s_display.setColorDepth(16);
    vendor_st7796s_init(s_display);

    Serial.print("[hal_display] LGFX up, hz=");
    Serial.print((unsigned)LCD_SPI_FREQ_HZ);
    Serial.print(" mosi=");
    Serial.print((int)LCD_PIN_MOSI);
    Serial.print(" sclk=");
    Serial.print((int)LCD_PIN_SCLK);
    Serial.print(" cs=");
    Serial.print((int)LCD_PIN_CS);
    Serial.print(" dc=");
    Serial.print((int)LCD_PIN_DC);
    Serial.print(" rst=");
    Serial.println((int)LCD_PIN_RST);
    return HAL_OK;
}

hal_status_t hal_display_flush(void)
{
    s_display.waitDisplay();
    return HAL_OK;
}

void hal_display_blit_rgb565(int x, int y, int w, int h, const uint16_t *pixels)
{
    if (pixels == NULL || w <= 0 || h <= 0) {
        return;
    }
    s_display.startWrite();
    s_display.setAddrWindow(x, y, w, h);
    /* 第三参是 swap（LGFXBase.hpp:335 writePixels(const void*, int32_t, bool swap)）。
     * false = 按内存原样送出，即高字节先行，与本项目数据源一致。 */
    s_display.writePixels((const uint8_t *)pixels,
                          (size_t)w * (size_t)h * sizeof(uint16_t), false);
    s_display.endWrite();
}

void hal_display_fill_rgb565(uint16_t color)
{
    static uint16_t s_line[LCD_WIDTH];
    const uint8_t hi = (uint8_t)(color >> 8);
    const uint8_t lo = (uint8_t)(color & 0xFF);
    uint8_t *p = (uint8_t *)s_line;
    for (int i = 0; i < LCD_WIDTH; i++) {
        p[i * 2]     = hi;
        p[i * 2 + 1] = lo;
    }
    s_display.startWrite();
    s_display.setAddrWindow(0, 0, LCD_WIDTH, LCD_HEIGHT);
    for (int y = 0; y < LCD_HEIGHT; y++) {
        s_display.writePixels((const uint8_t *)s_line, LCD_WIDTH * 2, false);
    }
    s_display.endWrite();
}

hal_status_t hal_display_set_backlight(uint8_t level)
{
    if (level > 5) {
        return HAL_ERR_INVALID;
    }
    s_backlight_level = level;
    bl_apply(kBacklightLevels[level]);
    return HAL_OK;
}

uint8_t hal_display_get_backlight(void)
{
    return s_backlight_level;
}

hal_status_t hal_display_fade_out_backlight(uint16_t steps)
{
    if (steps == 0) {
        steps = 1;
    }
    const uint8_t from = s_backlight_value;
    for (uint16_t i = 1; i <= steps; i++) {
        bl_apply((uint8_t)((uint32_t)from * (steps - i) / steps));
        delay(5);
    }
    bl_apply(0);
    s_backlight_level = 0;
    return HAL_OK;
}

hal_status_t hal_display_set_freq(uint32_t hz)
{
    Serial.print("[hal_display] set_freq ignored, fixed at ");
    Serial.println((unsigned)LCD_SPI_FREQ_HZ);
    (void)hz;
    return HAL_OK;
}

/* 诊断通路在 LGFX 后端下不提供，保留符号避免链接缺失 */
void hal_display_bitbang_begin(void) {}
void hal_display_bitbang_test(void) {}
void hal_display_bitbang_fill_rgb565(uint16_t color) { (void)color; }
void hal_display_bitbang_blit_rgb565(int x, int y, int w, int h, const uint16_t *pixels)
{
    (void)x; (void)y; (void)w; (void)h; (void)pixels;
}
bool hal_display_spi_probe(int host_id, uint16_t color, uint32_t hz, bool use_dma)
{
    (void)host_id; (void)color; (void)hz; (void)use_dma;
    return false;
}
