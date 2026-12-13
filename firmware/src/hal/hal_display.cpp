/**
 * hal_display.c —— ST7796S 竖屏驱动与背光 PWM
 *
 * 对齐 abbot/doc/02 §3.1：
 *   - 引脚 MOSI=45 SCLK=46 CS=44 DC=47 RST=21 BLK=48；
 *   - 驱动用 LovyanGFX（DMA 刷新效率高于 TFT_eSPI），SPI 写时钟 40MHz；
 *   - 逻辑分辨率锁定竖屏 320x480（rotation = 0 或 2，以实测排针朝向为准）；
 *   - 背光 GPIO48 绑 LEDC PWM（5kHz, 8-bit），5 档 = 0/50/110/180/255，
 *     Light-Sleep 前平滑淡出到 0。
 *
 * HAL 层只返回 hal_status_t 语义码，**严禁在此拼装面向用户的中文文案**
 * （doc/02 §六 强制），错误一律由 UI 层经 ui_show_friendly_error(ErrorCode) 渲染。
 *
 * LovyanGFX 1.1.16 API 要点（已逐符号核对上游 1.1.16 tag 源码）：
 *   - 命名空间是 `lgfx::v1::`，不是 `lgfx::`；
 *   - 背光对象挂载用 `panel.setLight(&bl)`，**没有 `setBacklight()` 这个方法**；
 *   - 等 DMA 完成用 `waitDisplay()`，**没有 `wait()`**；
 *   - Bus_SPI config 字段：spi_host / dma_channel / freq_write / freq_read /
 *     spi_mode / spi_3wire / use_lock / pin_sclk / pin_mosi / pin_miso / pin_dc；
 *   - Light_PWM config 字段：pin_bl / invert / freq / pwm_channel；
 *   - Panel config 字段在 Panel_Device：pin_cs / pin_rst / pin_busy /
 *     memory_width / memory_height / panel_width / panel_height /
 *     offset_x / offset_y / offset_rotation / dummy_read_pixel /
 *     dummy_read_bits / readable / dlen_16bit / bus_shared。
 */

#include "hal_interfaces.h"

#include <Arduino.h>

#include "board_config.h"
/* hal_display_blit_rgb565 声明在 hal_shared.h 的 extern "C" 块里 ——
 * 必须包含它, 否则定义的符号是 C++ mangled 名, 链接时对不上。 */
#include "hal_shared.h"

#include <LovyanGFX.hpp>

/* ------------------------------------------------------------------ 背光 PWM */
#define BL_PWM_CHANNEL 0
#define BL_PWM_FREQ    5000   /* 5kHz */
#define BL_PWM_BITS    8      /* 8-bit 分辨率 */

/* 5 档亮度表（doc/02 §3.1 强制值） */
static const uint8_t kBacklightLevels[6] = {0, 50, 110, 180, 255, 255};

static uint8_t s_backlight_level = 0; /* 当前档位 0~5 */
static uint8_t s_backlight_value = 0; /* 当前 PWM 占空比 0~255 */

/* ------------------------------------------------------------------ LovyanGFX 配置 */
class AbbotDisplay : public lgfx::v1::LGFX_Device {
    lgfx::v1::Bus_SPI bus_;
    lgfx::v1::Light_PWM bl_;
    lgfx::v1::Panel_ST7796 panel_;

public:
    AbbotDisplay(void)
    {
        {
            auto cfg = bus_.config();
            cfg.spi_host = SPI2_HOST;         /* FSPI */
            cfg.spi_mode = 0;
            cfg.freq_write = LCD_SPI_FREQ_HZ; /* 40MHz */
            cfg.freq_read = 16000000;
            cfg.spi_3wire = false;
            cfg.use_lock = true;
            /* dma_channel 不能写 0 —— 上游语义是「0 = 关闭 DMA 走 SPI」，
             * 非 0 才是 SPI_DMA_CH_AUTO。留默认（LGFX_ESP32_SPI_DMA_CH）即自动分配。 */
            cfg.pin_sclk = LCD_PIN_SCLK;
            cfg.pin_mosi = LCD_PIN_MOSI;
            cfg.pin_miso = -1;
            cfg.pin_dc = LCD_PIN_DC;
            bus_.config(cfg);
            panel_.setBus(&bus_);
        }
        {
            auto cfg = bl_.config();
            cfg.pin_bl = LCD_PIN_BL;
            cfg.invert = false;
            cfg.freq = BL_PWM_FREQ;
            cfg.pwm_channel = BL_PWM_CHANNEL;
            bl_.config(cfg);
            panel_.setLight(&bl_);   /* 上游是 setLight, 没有 setBacklight */
        }
        {
            auto cfg = panel_.config();
            /* CS 接地方案: pin_cs=-1 = 硬件常选中（配合 board_config.h 的 LCD_USE_HARDWARE_CS） */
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
            /* 这块模组**没有 MISO**（pin_miso=-1），不可读 → 必须 false。 */
            cfg.readable = false;
            cfg.dlen_16bit = false;
            cfg.bus_shared = false;
            panel_.config(cfg);
        }
        setPanel(&panel_);
    }

    /* 背光淡出到 0（Light-Sleep 前调用），steps 为渐暗步数 */
    void fadeOutBacklight(uint16_t steps)
    {
        if (steps == 0) {
            steps = 1;
        }
        uint8_t from = s_backlight_value;
        for (uint16_t i = 1; i <= steps; i++) {
            uint16_t v = (uint16_t)((uint32_t)from * (steps - i) / steps);
            setBacklightDuty((uint8_t)v);
            delay(5);
        }
        setBacklightDuty(0);
    }

    void setBacklightDuty(uint8_t duty)
    {
        /* duty 是 uint8_t, 上限天然是 255 —— 不要再写 `duty > 255` 之类的检查,
         * 那会被 gcc 判成恒假 (-Werror=type-limits) 直接编译失败。 */
        s_backlight_value = duty;
        /* LGFX_Device::setBrightness(uint8_t) -> panel->setBrightness -> Light_PWM 写占空比 */
        setBrightness(duty);
    }

    /* 改 SPI 写时钟并重新初始化（频率阶梯自测用）。
     * 位翻转测试证明面板/接线/初始化序列都没问题，白屏只出在 SPI2 外设路径上，
     * 而位翻转只有 ~1MHz —— 所以最可能是时钟太高（10cm 杜邦线在 8MHz 下
     * 命令字节被 ringing 吃掉，面板停在 sleep-in → 纯白）。
     * 这里让固件自己扫一遍频率，屏上颜色直接告诉我们能跑多快。 */
    bool reconfigure(uint32_t freq_hz)
    {
        {
            auto cfg = bus_.config();
            cfg.freq_write = freq_hz;
            cfg.freq_read = (freq_hz > 16000000u) ? 16000000u : freq_hz;
            bus_.config(cfg);
        }
        if (!init()) {
            return false;
        }
        setRotation(0);
        setColorDepth(16);
        return true;
    }
};

static AbbotDisplay s_display;

/* ------------------------------------------------------------------ 接口实现 */
/* ------------------------------------------------------------------
 * 厂商实证初始化序列 —— 中景园 ZJY350S0800TG22 / ST7796S
 *
 * 依据：同款屏在 STM32F103 上的 lcd_init.c（该模组的实证可用序列）。
 * 与 LovyanGFX 通用 Panel_ST7796 序列的实质差异：
 *   · 复位时序：厂商 100ms 低 / 200ms 高；通用实现只有 10ms/10ms。
 *     复位没到位时，面板会把后面的命令当噪音 —— 背光亮但一个像素都不出。
 *   · 厂商不发 0xB6 / 0xB1；0xE8(DOCA) 与 0xC5(VMCTR) 取值也不同。
 *   · 厂商把 0x36(MADCTL) / 0x3A(COLMOD) 放在「点亮之前」发。
 * 所以在 LovyanGFX 把总线建好之后，照厂商序列完整重发一遍（它最后一条 0x29 点亮），
 * 厂商的 0x36/0x3A 会覆盖通用序列的取值。
 * ------------------------------------------------------------------ */
static void vendor_st7796s_init(AbbotDisplay &disp)
{
    static const uint8_t kDoca[8] = {0x40, 0x82, 0x07, 0x18, 0x27, 0x0A, 0xB6, 0x33};
    static const uint8_t kGammaP[14] = {0xF0, 0x01, 0x06, 0x0F, 0x12, 0x1D, 0x36, 0x54,
                                       0x44, 0x0C, 0x18, 0x16, 0x13, 0x15};
    static const uint8_t kGammaN[14] = {0xF0, 0x01, 0x05, 0x0A, 0x0B, 0x07, 0x32, 0x44,
                                       0x44, 0x0C, 0x18, 0x17, 0x13, 0x16};

    /* 1) 复位（厂商时序：低 100ms → 高 200ms） */
    pinMode(LCD_PIN_RST, OUTPUT);
    digitalWrite(LCD_PIN_RST, LOW);
    delay(100);
    digitalWrite(LCD_PIN_RST, HIGH);
    delay(200);

    /* 2) 初始化序列（命令用 writeCommand、参数用 writeData，逐字节与厂商一致） */
    disp.writeCommand(0x11); /* sleep out */
    delay(120);
    disp.writeCommand(0xF0); disp.writeData(0xC3);
    disp.writeCommand(0xF0); disp.writeData(0x96);
    disp.writeCommand(0x36); disp.writeData(LCD_MADCTL);
    disp.writeCommand(0x3A); disp.writeData(0x05); /* 16bit/pixel */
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
    disp.writeCommand(0x29); /* display on */
}

/* 改 SPI 写时钟并重新初始化（频率阶梯自测用） */
hal_status_t hal_display_set_freq(uint32_t hz)
{
    if (!s_display.reconfigure(hz)) {
        return HAL_ERR_IO;
    }
    vendor_st7796s_init(s_display);
    return HAL_OK;
}

/* ------------------------------------------------------------------
 * 位翻转（bit-bang）串行驱动 —— 照抄厂商 lcd_init.c 的传输方式。
 *
 * 为什么要有：面板一直白屏，固件侧（厂商初始化序列、字节序、CS/DC/RST 逻辑）都已对齐，
 * 剩下的变量只有「ESP32 的 SPI2 外设 + DMA + 引脚矩阵」这一层。位翻转能把它整层排除：
 *   能点亮 → 问题在 ESP32 的 SPI 配置
 *   仍白屏 → 问题在接线或面板本身
 * 细节与厂商一致：每字节 MSB 先发、SCLK 空闲低、上升沿采样、每字节前后拉低/释放 CS、
 * 命令 DC=0 / 数据 DC=1。
 * ------------------------------------------------------------------ */
static void bb_write_byte(uint8_t dat)
{
    digitalWrite(LCD_PIN_CS, LOW);
    for (int i = 0; i < 8; i++) {
        digitalWrite(LCD_PIN_SCLK, LOW);
        digitalWrite(LCD_PIN_MOSI, (dat & 0x80) ? HIGH : LOW);
        digitalWrite(LCD_PIN_SCLK, HIGH);
        dat = (uint8_t)(dat << 1);
    }
    digitalWrite(LCD_PIN_CS, HIGH);
}

static void bb_cmd(uint8_t c)
{
    digitalWrite(LCD_PIN_DC, LOW);
    bb_write_byte(c);
    digitalWrite(LCD_PIN_DC, HIGH);
}

static void bb_data8(uint8_t d)
{
    bb_write_byte(d);
}

static void bb_data16(uint16_t d)
{
    bb_write_byte((uint8_t)(d >> 8));
    bb_write_byte((uint8_t)d);
}

static void bb_addr_set(uint16_t x1, uint16_t y1, uint16_t x2, uint16_t y2)
{
    bb_cmd(0x2A); bb_data16(x1); bb_data16(x2);
    bb_cmd(0x2B); bb_data16(y1); bb_data16(y2);
    bb_cmd(0x2C);
}

/* 位翻转初始化（完全绕开 SPI 外设）：复位 + 厂商实测序列。
 * 用途：① 频率阶梯的对照组（先用已验证可用的通路点亮屏幕）
 *       ② LovyanGFX 路径不通时的兜底显示通路。 */
void hal_display_bitbang_begin(void)
{
    const uint8_t pins[6] = {LCD_PIN_CS, LCD_PIN_DC, LCD_PIN_RST,
                             LCD_PIN_SCLK, LCD_PIN_MOSI, LCD_PIN_BL};
    for (int i = 0; i < 6; i++) {
        pinMode(pins[i], OUTPUT);
    }
    digitalWrite(LCD_PIN_CS, HIGH);
    digitalWrite(LCD_PIN_DC, HIGH);
    digitalWrite(LCD_PIN_SCLK, LOW);
    digitalWrite(LCD_PIN_RST, LOW);
    delay(100);
    digitalWrite(LCD_PIN_RST, HIGH);
    delay(200);
    digitalWrite(LCD_PIN_BL, HIGH);
    delay(100);
    bb_cmd(0x11); delay(120);
    bb_cmd(0xF0); bb_data8(0xC3);
    bb_cmd(0xF0); bb_data8(0x96);
    bb_cmd(0x36); bb_data8(LCD_MADCTL);
    bb_cmd(0x3A); bb_data8(0x05);
    {
        static const uint8_t d[8] = {0x40, 0x82, 0x07, 0x18, 0x27, 0x0A, 0xB6, 0x33};
        bb_cmd(0xE8);
        for (int i = 0; i < 8; i++) { bb_data8(d[i]); }
    }
    bb_cmd(0xC5); bb_data8(0x27);
    bb_cmd(0xC2); bb_data8(0xA7);
    {
        static const uint8_t p[14] = {0xF0, 0x01, 0x06, 0x0F, 0x12, 0x1D, 0x36, 0x54,
                                      0x44, 0x0C, 0x18, 0x16, 0x13, 0x15};
        bb_cmd(0xE0);
        for (int i = 0; i < 14; i++) { bb_data8(p[i]); }
    }
    {
        static const uint8_t n[14] = {0xF0, 0x01, 0x05, 0x0A, 0x0B, 0x07, 0x32, 0x44,
                                      0x44, 0x0C, 0x18, 0x17, 0x13, 0x16};
        bb_cmd(0xE1);
        for (int i = 0; i < 14; i++) { bb_data8(n[i]); }
    }
    bb_cmd(0xF0); bb_data8(0x3C);
    bb_cmd(0xF0); bb_data8(0x69);
    bb_cmd(0x29);
}
void hal_display_bitbang_test(void)
{
    const uint8_t pins[6] = {LCD_PIN_CS, LCD_PIN_DC, LCD_PIN_RST,
                             LCD_PIN_SCLK, LCD_PIN_MOSI, LCD_PIN_BL};
    for (int i = 0; i < 6; i++) {
        pinMode(pins[i], OUTPUT);
    }
    digitalWrite(LCD_PIN_CS, HIGH);
    digitalWrite(LCD_PIN_DC, HIGH);
    digitalWrite(LCD_PIN_SCLK, LOW);
    /* 复位（厂商时序：低 100ms → 高 200ms） */
    digitalWrite(LCD_PIN_RST, LOW);
    delay(100);
    digitalWrite(LCD_PIN_RST, HIGH);
    delay(200);
    digitalWrite(LCD_PIN_BL, HIGH);  /* 厂商：先点亮背光 */
    delay(100);
    /* 厂商初始化序列 */
    bb_cmd(0x11); delay(120);
    bb_cmd(0xF0); bb_data8(0xC3);
    bb_cmd(0xF0); bb_data8(0x96);
    bb_cmd(0x36); bb_data8(LCD_MADCTL);
    bb_cmd(0x3A); bb_data8(0x05);
    {
        static const uint8_t d[8] = {0x40, 0x82, 0x07, 0x18, 0x27, 0x0A, 0xB6, 0x33};
        bb_cmd(0xE8);
        for (int i = 0; i < 8; i++) { bb_data8(d[i]); }
    }
    bb_cmd(0xC5); bb_data8(0x27);
    bb_cmd(0xC2); bb_data8(0xA7);
    {
        static const uint8_t p[14] = {0xF0, 0x01, 0x06, 0x0F, 0x12, 0x1D, 0x36, 0x54,
                                      0x44, 0x0C, 0x18, 0x16, 0x13, 0x15};
        bb_cmd(0xE0);
        for (int i = 0; i < 14; i++) { bb_data8(p[i]); }
    }
    {
        static const uint8_t n[14] = {0xF0, 0x01, 0x05, 0x0A, 0x0B, 0x07, 0x32, 0x44,
                                      0x44, 0x0C, 0x18, 0x17, 0x13, 0x16};
        bb_cmd(0xE1);
        for (int i = 0; i < 14; i++) { bb_data8(n[i]); }
    }
    bb_cmd(0xF0); bb_data8(0x3C);
    bb_cmd(0xF0); bb_data8(0x69);
    bb_cmd(0x29);  /* display on */
    Serial.println("[bitbang] init done");
    /* 三色整屏填充（位翻转，慢但排除了一切 SPI 外设因素） */
    static const uint16_t colors[3] = {0xF800, 0x07E0, 0x001F};
    for (int c = 0; c < 3; c++) {
        bb_addr_set(0, 0, LCD_WIDTH - 1, LCD_HEIGHT - 1);
        const uint32_t total = (uint32_t)LCD_WIDTH * LCD_HEIGHT;
        for (uint32_t i = 0; i < total; i++) {
            bb_data16(colors[c]);
        }
        Serial.printf("[bitbang] color %d done\n", c + 1);
        delay(1500);
    }
}
/* 位翻转画一块像素（MSB 先行，与厂商一致）—— 兜底显示通路用 */
static void bb_blit_rgb565(int x, int y, int w, int h, const uint16_t *pixels)
{
    if (pixels == NULL || w <= 0 || h <= 0) {
        return;
    }
    bb_addr_set((uint16_t)x, (uint16_t)y, (uint16_t)(x + w - 1), (uint16_t)(y + h - 1));
    for (int row = 0; row < h; row++) {
        for (int col = 0; col < w; col++) {
            bb_data16(pixels[(size_t)row * w + col]);
        }
    }
}

/* 位翻转整屏填色（诊断用） */
void hal_display_bitbang_fill_rgb565(uint16_t color)
{
    bb_addr_set(0, 0, LCD_WIDTH - 1, LCD_HEIGHT - 1);
    /* 整屏 = LCD_WIDTH*LCD_HEIGHT 个像素，一个都不能少（写少了屏上只会出一条彩带） */
    const uint32_t total = (uint32_t)LCD_WIDTH * (uint32_t)LCD_HEIGHT;
    for (uint32_t i = 0; i < total; i++) {
        bb_data16(color);
    }
}

/* 位翻转画一块像素（对外）：LovyanGFX 路径不通时的兜底显示通路 */
void hal_display_bitbang_blit_rgb565(int x, int y, int w, int h, const uint16_t *pixels)
{
    bb_blit_rgb565(x, y, w, h, pixels);
}
/* ------------------------------------------------------------------
 * SPI 外设直测（esp-idf spi_master，绕过 LovyanGFX）
 *
 * 事实基础：位翻转（纯 GPIO）能点亮整屏，而 LovyanGFX 哪怕 1MHz 也白屏。
 * 说明问题不在频率、不在信号质量、不在接线，而在「SPI 外设这一层」。
 * 这里直接调 esp-idf 的 spi_master：不开 DMA、轮询发送，把每个 esp_err_t 打出来。
 *   SPI2 出绿 → LovyanGFX 的封装/配置有坑，换驱动层即可
 *   SPI3 出蓝 → 这颗片子的 SPI2 在这组引脚上不可用，改用 SPI3
 *   都不出    → 这组引脚跑不了硬件 SPI
 * ------------------------------------------------------------------ */
#include <driver/spi_master.h>
#include <esp_err.h>

static spi_device_handle_t s_probe_dev = NULL;

static uint32_t s_probe_err = 0;   /* 事务失败计数，用来暴露 silent failure */
static uint32_t s_probe_bytes = 0; /* 成功发出的字节数 */
static int s_probe_host = -1;      /* 当前已初始化的 host，-1 = 无 */

static void probe_tx(const uint8_t *buf, size_t len)
{
    if (s_probe_dev == NULL || len == 0) {
        return;
    }
    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length = len * 8;
    t.tx_buffer = buf;
    esp_err_t e = spi_device_polling_transmit(s_probe_dev, &t);
    if (e != ESP_OK) {
        s_probe_err++;
    } else {
        s_probe_bytes += len;
    }
}

static void probe_cmd(uint8_t c)
{
    digitalWrite(LCD_PIN_DC, LOW);
    probe_tx(&c, 1);
}

static void probe_dat(const uint8_t *d, size_t n)
{
    digitalWrite(LCD_PIN_DC, HIGH);
    probe_tx(d, n);
}

static void probe_dat8(uint8_t d) { probe_dat(&d, 1); }

static void probe_dat16(uint16_t v)
{
    uint8_t b[2];
    b[0] = (uint8_t)(v >> 8);
    b[1] = (uint8_t)(v & 0xFF);
    probe_dat(b, 2);
}

static void probe_vendor_init(void)
{
    probe_cmd(0x11); delay(120);
    probe_cmd(0xF0); probe_dat8(0xC3);
    probe_cmd(0xF0); probe_dat8(0x96);
    probe_cmd(0x36); probe_dat8(LCD_MADCTL);
    probe_cmd(0x3A); probe_dat8(0x05);
    {
        static const uint8_t d[8] = {0x40, 0x82, 0x07, 0x18, 0x27, 0x0A, 0xB6, 0x33};
        probe_cmd(0xE8);
        for (int i = 0; i < 8; i++) { probe_dat8(d[i]); }
    }
    probe_cmd(0xC5); probe_dat8(0x27);
    probe_cmd(0xC2); probe_dat8(0xA7);
    {
        static const uint8_t p[14] = {0xF0, 0x01, 0x06, 0x0F, 0x12, 0x1D, 0x36, 0x54,
                                      0x44, 0x0C, 0x18, 0x16, 0x13, 0x15};
        probe_cmd(0xE0);
        for (int i = 0; i < 14; i++) { probe_dat8(p[i]); }
    }
    {
        static const uint8_t n[14] = {0xF0, 0x01, 0x05, 0x0A, 0x0B, 0x07, 0x32, 0x44,
                                      0x44, 0x0C, 0x18, 0x17, 0x13, 0x16};
        probe_cmd(0xE1);
        for (int i = 0; i < 14; i++) { probe_dat8(n[i]); }
    }
    probe_cmd(0xF0); probe_dat8(0x3C);
    probe_cmd(0xF0); probe_dat8(0x69);
    probe_cmd(0x29);
}

static void probe_fill(uint16_t color, size_t chunk_px)
{
    /* 不开 DMA 时 ESP-IDF 单次事务上限是 64 字节（FIFO 大小），
     * 超出会直接报 "txdata transfer > host maximum" 并且一字节都不发。 */
    if (chunk_px == 0) {
        chunk_px = 16;
    }
    if (chunk_px > 2048) {
        chunk_px = 2048;
    }
    static uint8_t chunk[4096];
    for (size_t i = 0; i < chunk_px; i++) {
        chunk[i * 2] = (uint8_t)(color >> 8);
        chunk[i * 2 + 1] = (uint8_t)(color & 0xFF);
    }
    probe_cmd(0x2A); probe_dat16(0); probe_dat16((uint16_t)(LCD_WIDTH - 1));
    probe_cmd(0x2B); probe_dat16(0); probe_dat16((uint16_t)(LCD_HEIGHT - 1));
    probe_cmd(0x2C);
    uint32_t total = (uint32_t)LCD_WIDTH * (uint32_t)LCD_HEIGHT;
    digitalWrite(LCD_PIN_DC, HIGH);
    while (total > 0) {
        uint32_t n = (total > chunk_px) ? chunk_px : total;
        probe_tx(chunk, (size_t)n * 2);
        total -= n;
    }
}

bool hal_display_spi_probe(int host_id, uint16_t color, uint32_t hz, bool use_dma)
{
    pinMode(LCD_PIN_CS, OUTPUT);
    pinMode(LCD_PIN_DC, OUTPUT);
    pinMode(LCD_PIN_RST, OUTPUT);
    pinMode(LCD_PIN_BL, OUTPUT);
    digitalWrite(LCD_PIN_CS, HIGH);
    digitalWrite(LCD_PIN_BL, HIGH);

    spi_bus_config_t buscfg;
    memset(&buscfg, 0, sizeof(buscfg));
    buscfg.mosi_io_num = LCD_PIN_MOSI;
    buscfg.miso_io_num = -1;
    buscfg.sclk_io_num = LCD_PIN_SCLK;
    buscfg.quadwp_io_num = -1;
    buscfg.quadhd_io_num = -1;
    buscfg.max_transfer_sz = 8192;

    /* 每次测试都把总线拆干净再重建：DMA 开/关是总线级属性，
     * 复用已初始化的总线会让第二次测试悄悄沿用上一次的配置（上一版就栽在这）。 */
    if (s_probe_dev != NULL) {
        spi_bus_remove_device(s_probe_dev);
        s_probe_dev = NULL;
    }
    if (s_probe_host >= 0) {
        spi_bus_free((spi_host_device_t)s_probe_host);
        s_probe_host = -1;
    }

    esp_err_t e1 = spi_bus_initialize((spi_host_device_t)host_id, &buscfg,
                                      use_dma ? SPI_DMA_CH_AUTO : SPI_DMA_DISABLED);
    Serial.printf("[spi-probe] host=%d hz=%u dma=%d bus_init=%d(%s)\n",
                  host_id, hz, (int)use_dma, (int)e1, esp_err_to_name(e1));
    if (e1 != ESP_OK) {
        return false;
    }
    s_probe_host = host_id;

    spi_device_interface_config_t devcfg;
    memset(&devcfg, 0, sizeof(devcfg));
    devcfg.clock_speed_hz = (int)hz;
    devcfg.mode = 0;
    devcfg.spics_io_num = LCD_PIN_CS;
    devcfg.queue_size = 1;

    s_probe_dev = NULL;
    esp_err_t e2 = spi_bus_add_device((spi_host_device_t)host_id, &devcfg, &s_probe_dev);
    Serial.printf("[spi-probe] host=%d add_device=%d(%s)\n", host_id, (int)e2, esp_err_to_name(e2));
    if (e2 != ESP_OK) {
        return false;
    }

    digitalWrite(LCD_PIN_RST, LOW);
    delay(100);
    digitalWrite(LCD_PIN_RST, HIGH);
    delay(200);
    s_probe_err = 0;
    s_probe_bytes = 0;
    probe_vendor_init();
    const uint32_t err_after_init = s_probe_err;
    Serial.printf("[spi-probe] host=%d hz=%u init done err=%u bytes=%u\n",
                  host_id, hz, (unsigned)err_after_init, (unsigned)s_probe_bytes);

    /* 不开 DMA 时单事务上限 64 字节 -> 每块 32 字节（16 像素）；开 DMA 可以大块走 */
    const size_t chunk_px = use_dma ? 2048 : 16;
    const uint32_t t0 = millis();
    probe_fill(color, chunk_px);
    const uint32_t dt = millis() - t0;
    Serial.printf("[spi-probe] host=%d hz=%u dma=%d fill done err=%u bytes=%u ms=%u\n",
                  host_id, hz, (int)use_dma, (unsigned)s_probe_err, (unsigned)s_probe_bytes,
                  (unsigned)dt);
    return true;
}
hal_status_t hal_display_init(void)
{
    /* LovyanGFX 的 init() 负责发 ST7796S 的初始化序列（0x3A/0x36/0x11/0x29…）。
     * 它返回 false（配置非法）或抛异常（panel_error）时，面板会停在默认态 ——
     * 表现正是「背光亮但屏是白的」。这两种都必须接住并如实上报：
     * 此前这里忽略返回值、恒返回 HAL_OK，串口里那句 "display ready" 是假的。
     * 注意这块模组**没有 MISO**，固件读不回面板状态，
     * 所以 init 成功只代表「命令发出去了」，不代表「面板收到了」——
     * 面板是否真的收到，靠 ui_display_selftest_colors() 的纯色轮播来判。 */
    bool panel_ok = false;
    try {
        panel_ok = s_display.init();
    } catch (...) {
        panel_ok = false;
    }
    if (!panel_ok) {
        return HAL_ERR_IO;
    }
    s_display.setRotation(0); /* 竖屏；实测排针朝向若反了改 2 */
    s_display.setColorDepth(16);
    /* 厂商实证序列最后发：它写的 0x36/0x3A 会覆盖 LovyanGFX 通用序列的取值，
     * 末尾 0x29 重新点亮。若这样还是白屏，问题就不在初始化序列上了。 */
    vendor_st7796s_init(s_display);
    s_display.setBrightness(0);

    /* 背光 LEDC 由 LovyanGFX 的 Light_PWM 自行管理（内部 ledcSetup/ledcAttachPin），
     * 此处不得重复配置同一通道 —— 重复配置会覆盖 LovyanGFX 的频率/分辨率设置。 */
    s_backlight_level = 0;
    s_backlight_value = 0;
    return HAL_OK;
}

hal_status_t hal_display_flush(void)
{
    /* LovyanGFX 的 DMA 刷新在调用方绘制结束后由 lvgl 的 flush_cb 驱动；
     * 这里保证缓冲区确实已经送出去（等待 DMA 完成）。 */
    s_display.waitDisplay();
    return HAL_OK;
}

/* LVGL 绘制缓冲 -> 屏幕。UI 层不碰 SPI, 像素搬运统一在这里做。 */
void hal_display_blit_rgb565(int x, int y, int w, int h, const uint16_t *pixels)
{
    if (pixels == NULL || w <= 0 || h <= 0) {
        return;
    }
    /* startWrite/setAddrWindow/writePixels/endWrite 是 LovyanGFX v1 的标准组合:
     * 先开写事务 -> 设窗口 -> 送像素 -> 等 DMA 收尾。 */
    s_display.startWrite();
    s_display.setAddrWindow(x, y, w, h);
    /* 第三参是 **swap**（LovyanGFX 1.1.16 LGFXBase.hpp:335
     * `writePixels(const void*, int32_t, bool swap)`），不是 DMA 开关（DMA 走 writePixelsDMA）。
     *
     * 这条链路的字节序约定：lv_conf.h 的 LV_COLOR_16_SWAP=1 → LVGL 帧缓冲与
     * boot_image.c / wifi_bg.c 等静态图都按**大端（MSB 先行）**存放 —— 那正是
     * ST7796S 要的顺序。若这里再传 swap=true 就是交换两次 = 净效果等于没交换
     * → 全部偏色。故必须传 false：按内存原样送出，MSB 先行。 */
    s_display.writePixels((const uint8_t *)pixels, (size_t)w * (size_t)h * sizeof(uint16_t), false);
    s_display.endWrite();
}

/* 整屏填充（频率阶梯自测用）—— 走与 UI 相同的 blit 通道 */
void hal_display_fill_rgb565(uint16_t color)
{
    static uint16_t s_fill[64];
    for (int i = 0; i < 64; i++) {
        s_fill[i] = color;
    }
    for (int y = 0; y < LCD_HEIGHT; y += 64) {
        hal_display_blit_rgb565(0, y, LCD_WIDTH, 64, s_fill);
    }
}

hal_status_t hal_display_set_backlight(uint8_t level)
{
    if (level > 5) {
        return HAL_ERR_INVALID;
    }
    s_backlight_level = level;
    s_backlight_value = kBacklightLevels[level];
    s_display.setBacklightDuty(s_backlight_value);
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
    /* 从当前 PWM 占空比线性淡到 0（每步 5ms）—— 关机时看着屏幕慢慢暗下去。 */
    s_display.fadeOutBacklight(steps);
    s_backlight_level = 0;
    s_backlight_value = 0;
    return HAL_OK;
}
