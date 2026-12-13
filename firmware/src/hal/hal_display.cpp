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


/* ------------------------------------------------------------------ 背光 PWM */
#define BL_PWM_CHANNEL 0
#define BL_PWM_FREQ    5000   /* 5kHz */
#define BL_PWM_BITS    8      /* 8-bit 分辨率 */

/* 5 档亮度表（doc/02 §3.1 强制值） */
static const uint8_t kBacklightLevels[6] = {0, 50, 110, 180, 255, 255};

static uint8_t s_backlight_level = 0; /* 当前档位 0~5 */
static uint8_t s_backlight_value = 0; /* 当前 PWM 占空比 0~255 */

/* ------------------------------------------------------------------
 * 显示传输层（自研，直接用 ESP-IDF spi_master，不依赖 LovyanGFX）
 *
 * 为什么自研：LovyanGFX 在这套硬件上 init() 返回成功、背光也亮，但屏全白。
 * 用 esp-idf spi_master 直驱同一组引脚（45/46/43/47/21）实测：
 *   非 DMA @4MHz  整屏 307268 字节 err=0，747ms，屏上正常出图
 *   DMA    @10MHz 整屏 307268 字节 err=0，247ms，屏上正常出图
 * 即引脚/面板/初始化序列/SPI/DMA 全部正常，问题只在 LovyanGFX 那层封装。
 *
 * 关键设计：DMA 只能读**内部 RAM**。LVGL 绘制缓冲在 PSRAM、开机图在 Flash，
 * 都不能直接喂 DMA —— 所以像素一律先 memcpy 进内部 RAM 常驻缓冲再发。
 * ------------------------------------------------------------------ */
#include <driver/spi_master.h>
#include <driver/ledc.h>
#include <driver/gpio.h>
#include <esp_err.h>

#define LCD_TX_CHUNK_PX 32                   /* 64 字节/块（无 DMA 时单次传输上限） */
/* 上面这个值决定 s_lcd_tx 的大小，也决定单次 spi 传输的字节数。
 *
 * 当前刻意不用 DMA、单次只发 64 字节，是为了隔离一个仍未解释的现象：
 * 命令（1~2 字节）能让面板正确初始化，而大块像素数据下发后画面是花的，
 * 连整屏纯色都花 —— 纯色若到位，位置错也只会显示纯色，所以是数据
 * 在搬运途中被破坏，而不是坐标问题。小传输正常、大传输异常，
 * 分界点就在传输方式上，因此先退到最小、最保守的写法做对照。 */
#define LCD_SPI_HOST_ID SPI2_HOST

static spi_device_handle_t s_lcd_dev = NULL;
static uint32_t s_lcd_hz = LCD_SPI_FREQ_HZ;
/* 内部 RAM 常驻发送缓冲（.bss）：DMA 唯一能读的地方 */
static uint8_t s_lcd_tx[LCD_TX_CHUNK_PX * 2] __attribute__((aligned(4)));
static uint32_t s_lcd_tx_err = 0;   /* 传输失败计数，用于暴露被丢弃的批次 */

static void lcd_tx(const uint8_t *buf, size_t len)
{
    if (s_lcd_dev == NULL || len == 0) {
        return;
    }
    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length = len * 8;
    t.tx_buffer = buf;
    /* polling_transmit：同步返回，返回即发完，调用方不用等 DMA 完成回调。
     * 返回值必须检查：超长传输会被驱动直接拒绝，吞掉错误就是整块像素
     * 数据凭空消失，屏幕上看不出任何"发送失败"的痕迹。 */
    esp_err_t e = spi_device_polling_transmit(s_lcd_dev, &t);
    if (e != ESP_OK) {
        s_lcd_tx_err++;
        if (s_lcd_tx_err <= 5) {
            Serial.printf("[spi] tx FAILED len=%u err=%d (total=%u)\n",
                          (unsigned)len, (int)e, (unsigned)s_lcd_tx_err);
        }
    }
}

static void lcd_cmd(uint8_t c)
{
    digitalWrite(LCD_PIN_DC, LOW);
    lcd_tx(&c, 1);
}

static void lcd_dat(const uint8_t *d, size_t n)
{
    digitalWrite(LCD_PIN_DC, HIGH);
    lcd_tx(d, n);
}

static void lcd_dat8(uint8_t d) { lcd_dat(&d, 1); }

static void lcd_dat16(uint16_t v)
{
    uint8_t b[2];
    b[0] = (uint8_t)(v >> 8);
    b[1] = (uint8_t)(v & 0xFF);
    lcd_dat(b, 2);
}

static bool lcd_bus_up(uint32_t hz)
{
    pinMode(LCD_PIN_CS, OUTPUT);
    pinMode(LCD_PIN_DC, OUTPUT);
    pinMode(LCD_PIN_RST, OUTPUT);
    pinMode(LCD_PIN_BL, OUTPUT);
    digitalWrite(LCD_PIN_CS, HIGH);

    spi_bus_config_t buscfg;
    memset(&buscfg, 0, sizeof(buscfg));
    buscfg.mosi_io_num = LCD_PIN_MOSI;
    buscfg.miso_io_num = -1;
    buscfg.sclk_io_num = LCD_PIN_SCLK;
    buscfg.quadwp_io_num = -1;
    buscfg.quadhd_io_num = -1;
    buscfg.max_transfer_sz = LCD_TX_CHUNK_PX * 2;

    if (spi_bus_initialize(LCD_SPI_HOST_ID, &buscfg, SPI_DMA_DISABLED) != ESP_OK) {
        return false;
    }

    spi_device_interface_config_t devcfg;
    memset(&devcfg, 0, sizeof(devcfg));
    devcfg.clock_speed_hz = (int)hz;
    /* 模式 0（CPOL=0, CPHA=0）：实测正确。曾按屏厂 spi.c 的
     * CPOL_High + CPHA_2Edge 改成模式 3，真机反而三色阶段直接白屏，
     * 已回退。真正的 bug 在 DC 电平，不在这里。 */
    devcfg.mode = 0;
    devcfg.spics_io_num = LCD_PIN_CS;
    devcfg.queue_size = 1;

    s_lcd_dev = NULL;
    if (spi_bus_add_device(LCD_SPI_HOST_ID, &devcfg, &s_lcd_dev) != ESP_OK) {
        s_lcd_dev = NULL;
        spi_bus_free(LCD_SPI_HOST_ID);
        return false;
    }
    s_lcd_hz = hz;
    Serial.printf("[hal_display] spi up: host=%d hz=%u dma=auto mosi=%d sclk=%d cs=%d dc=%d\n",
                  (int)LCD_SPI_HOST_ID, (unsigned)hz, (int)LCD_PIN_MOSI,
                  (int)LCD_PIN_SCLK, (int)LCD_PIN_CS, (int)LCD_PIN_DC);
    return true;
}

static void lcd_bus_down(void)
{
    if (s_lcd_dev != NULL) {
        spi_bus_remove_device(s_lcd_dev);
        s_lcd_dev = NULL;
    }
    spi_bus_free(LCD_SPI_HOST_ID);
}

static void lcd_set_window(int x, int y, int w, int h)
{
    lcd_cmd(0x2A); lcd_dat16((uint16_t)x); lcd_dat16((uint16_t)(x + w - 1));
    lcd_cmd(0x2B); lcd_dat16((uint16_t)y); lcd_dat16((uint16_t)(y + h - 1));
    lcd_cmd(0x2C);
}

/* 像素搬运：调用方给标准 RGB565（内存小端），这里统一交换成
 * 屏厂要求的高字节先行顺序，见下方 lcd_write_pixels 内的说明。 */
static void lcd_write_pixels(const uint16_t *px, size_t count)
{
    const uint8_t *src = (const uint8_t *)px;
    size_t remain = count * sizeof(uint16_t);
    /* 关键：lcd_set_window() 最后一句是 lcd_cmd(0x2C)，它把 DC 留在低电平。
     * 而 lcd_tx() 不碰 DC —— 不在这里拉高，所有像素字节都会被面板当成
     * 命令解析，画面必然花掉。（位翻转通路的 bb_cmd 每条命令后会把 DC
     * 拉回高，所以它一直是好的，这也解释了为什么只有 SPI 路径出问题。） */
    digitalWrite(LCD_PIN_DC, HIGH);
    while (remain > 0) {
        size_t n = (remain > sizeof(s_lcd_tx)) ? sizeof(s_lcd_tx) : remain;
        /* 字节交换：屏厂例程的 LCD_WR_DATA 是先发 dat>>8 再发 dat，
         * 即每个像素高字节先行。而这里的像素源（LVGL 缓冲、开机图数组、
         * 自检纯色）在内存里都是小端——低字节在前。原样发出去每个像素
         * 就高低颠倒了：近白背景仍然是近白（白屏），文字与边框则变成
         * 杂色斑块和纵向条纹。在搬运这一处统一交换，三条来源一起修正。 */
        size_t i = 0;
        for (; i + 1 < n; i += 2) {
            s_lcd_tx[i]     = src[i + 1];
            s_lcd_tx[i + 1] = src[i];
        }
        if (i < n) {
            s_lcd_tx[i] = src[i];   /* 理论到不了，按像素 2 字节对齐 */
        }
        lcd_tx(s_lcd_tx, n);
        src += n;
        remain -= n;
    }
}

/* 厂商实证初始化序列（中景园 ZJY350S0800TG22 / ST7796S） */
static void lcd_vendor_init(void)
{
    /* 本序列与 hal_display_bitbang_begin() 逐字节一致 —— 那条通路已被真机
     * 证明能正常显示颜色。任何与它不同的寄存器值都是一个未被验证的变量，
     * 排查期间两边必须完全相同，只留"传输方式"这一个差异。
     */
    pinMode(LCD_PIN_RST, OUTPUT);
    digitalWrite(LCD_PIN_RST, LOW);
    delay(100);
    digitalWrite(LCD_PIN_RST, HIGH);
    delay(200);
    lcd_cmd(0x11); delay(120);
    lcd_cmd(0xF0); lcd_dat8(0xC3);
    lcd_cmd(0xF0); lcd_dat8(0x96);
    lcd_cmd(0x36); lcd_dat8(LCD_MADCTL);
    lcd_cmd(0x3A); lcd_dat8(0x05);
    {
        static const uint8_t d[8] = {0x40, 0x82, 0x07, 0x18, 0x27, 0x0A, 0xB6, 0x33};
        lcd_cmd(0xE8);
        for (int i = 0; i < 8; i++) { lcd_dat8(d[i]); }
    }
    lcd_cmd(0xC5); lcd_dat8(0x27);
    lcd_cmd(0xC2); lcd_dat8(0xA7);
    {
        static const uint8_t p[14] = {0xF0, 0x01, 0x06, 0x0F, 0x12, 0x1D, 0x36, 0x54,
                                      0x44, 0x0C, 0x18, 0x16, 0x13, 0x15};
        lcd_cmd(0xE0);
        for (int i = 0; i < 14; i++) { lcd_dat8(p[i]); }
    }
    {
        static const uint8_t n[14] = {0xF0, 0x01, 0x05, 0x0A, 0x0B, 0x07, 0x32, 0x44,
                                      0x44, 0x0C, 0x18, 0x17, 0x13, 0x16};
        lcd_cmd(0xE1);
        for (int i = 0; i < 14; i++) { lcd_dat8(n[i]); }
    }
    lcd_cmd(0xF0); lcd_dat8(0x3C);
    lcd_cmd(0xF0); lcd_dat8(0x69);
    lcd_cmd(0x29);
}

/* 背光 PWM —— 直接用 ESP-IDF LEDC 原生 API。
 *
 * 为什么不用 Arduino 的 ledcSetup()/ledcAttachPin()：
 *   真机现象是「复位瞬间背光闪亮一下，随后永久熄灭」，
 *   说明面板与 BL 引脚都正常，是 bl_pwm_write(0) 之后再也拉不回来。
 *   core 2.x 的 ledcSetup() 在 ESP32-S3 上要靠隐式 timer(channel>>1)，
 *   与 esp32-camera 占用的 LEDC_TIMER_1 处在同一个 timer 池里，
 *   任何一方重配都可能把另一方的通道配置冲掉，失败还是静默的。
 *   原生 API 显式指定 timer/channel，不与任何隐式推导纠缠。
 *
 * 通道分配（与 hal_camera.cpp 的 CAM_LEDC_CHANNEL=2 / CAM_LEDC_TIMER=1 错开）：
 *   BL  -> channel 0, timer 0
 *   CAM -> channel 2, timer 1
 */
static void bl_pwm_setup(void)
{
    /* 排查期：背光走纯 GPIO，与 hal_display_bitbang_begin() 里的
     * digitalWrite(LCD_PIN_BL, HIGH) 完全相同的电气路径。
     *
     * 为什么：LEDC 配置返回 err=0，但屏幕始终不亮；而位翻转通路把 BL
     * 当普通 GPIO 拉高时屏幕能正常显示颜色。先用已验证的驱动方式把画面
     * 拿回来，亮度分档之后单独修。
     */
    pinMode(LCD_PIN_BL, OUTPUT);
    digitalWrite(LCD_PIN_BL, LOW);
    Serial.printf("[bl] gpio mode pin=%d (LEDC bypassed)\n", (int)LCD_PIN_BL);
}

static void bl_pwm_write(uint8_t duty)
{
    digitalWrite(LCD_PIN_BL, duty > 0 ? HIGH : LOW);
}

hal_status_t hal_display_set_freq(uint32_t hz)
{
    lcd_bus_down();
    if (!lcd_bus_up(hz)) {
        return HAL_ERR_IO;
    }
    lcd_vendor_init();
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
    /* 模式 0（CPOL=0, CPHA=0）：实测正确。曾按屏厂 spi.c 的
     * CPOL_High + CPHA_2Edge 改成模式 3，真机反而三色阶段直接白屏，
     * 已回退。真正的 bug 在 DC 电平，不在这里。 */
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
    bl_pwm_setup();
    bl_pwm_write(0);
    s_backlight_level = 0;
    s_backlight_value = 0;

    lcd_bus_down();  /* probe/bitbang 可能初始化过同一 host，先彻底拆掉 */
    if (!lcd_bus_up(s_lcd_hz)) {
        Serial.println("[hal_display] spi bus up FAILED");
        return HAL_ERR_IO;
    }
    lcd_vendor_init();
    return HAL_OK;
}

hal_status_t hal_display_flush(void)
{
    /* 传输用同步 polling，返回即已发完，不需要额外等 DMA */
    return HAL_OK;
}

/* LVGL 绘制缓冲 -> 屏幕。UI 层不碰 SPI, 像素搬运统一在这里做。 */
void hal_display_blit_rgb565(int x, int y, int w, int h, const uint16_t *pixels)
{
    if (pixels == NULL || w <= 0 || h <= 0 || s_lcd_dev == NULL) {
        return;
    }
    static uint32_t s_blit_count = 0;
    uint32_t err_before = s_lcd_tx_err;
    lcd_set_window(x, y, w, h);
    lcd_write_pixels(pixels, (size_t)w * (size_t)h);
    s_blit_count++;
    /* 前 3 次搬运报一行：字节数、本次失败次数、累计失败次数。
     * 失败次数不为 0 = 驱动拒绝了某些批次，像素数据根本没上屏。 */
    if (s_blit_count <= 3) {
        Serial.printf("[spi] blit #%u (%d,%d) %dx%d bytes=%u err=%u total_err=%u\n",
                      (unsigned)s_blit_count, x, y, w, h,
                      (unsigned)((size_t)w * (size_t)h * 2u),
                      (unsigned)(s_lcd_tx_err - err_before),
                      (unsigned)s_lcd_tx_err);
    }
}

/* 整屏填充（频率阶梯自测用）—— 走与 UI 相同的 blit 通道 */
void hal_display_fill_rgb565(uint16_t color)
{
    if (s_lcd_dev == NULL) {
        return;
    }
    const uint8_t hi = (uint8_t)(color >> 8);
    const uint8_t lo = (uint8_t)(color & 0xFF);
    for (size_t i = 0; i < LCD_TX_CHUNK_PX; i++) {
        s_lcd_tx[i * 2] = hi;
        s_lcd_tx[i * 2 + 1] = lo;
    }
    lcd_set_window(0, 0, LCD_WIDTH, LCD_HEIGHT);
    digitalWrite(LCD_PIN_DC, HIGH);   /* 同上：0x2C 之后 DC 停在低电平，必须拉高 */
    size_t remain = (size_t)LCD_WIDTH * (size_t)LCD_HEIGHT;
    while (remain > 0) {
        size_t n = (remain > LCD_TX_CHUNK_PX) ? LCD_TX_CHUNK_PX : remain;
        lcd_tx(s_lcd_tx, n * 2);
        remain -= n;
    }
}

hal_status_t hal_display_set_backlight(uint8_t level)
{
    if (level > 5) {
        return HAL_ERR_INVALID;
    }
    s_backlight_level = level;
    s_backlight_value = kBacklightLevels[level];
    bl_pwm_write(s_backlight_value);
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
        bl_pwm_write((uint8_t)((uint32_t)from * (steps - i) / steps));
        delay(5);
    }
    bl_pwm_write(0);
    s_backlight_value = 0;
    s_backlight_level = 0;
    return HAL_OK;
}
