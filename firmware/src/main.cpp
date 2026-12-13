/**
 * main.cpp —— abbot 固件入口
 *
 * 初始化顺序有依赖，不能乱：
 *   1. hal_shared_init —— 总线锁 + 跨核队列 + 共享 I2C 总线（必须最先）
 *   2. 屏幕（ST7796S 竖屏 + 5 档背光）
 *   3. TF 卡（SD_MMC 1-Bit）+ 空白卡自愈建目录
 *   4. 摄像头（OV5640）+ AF 固件装载
 *   5. 音频（I2S 半双工）
 *   6. 摇杆（动态中点校准）
 *   7. 电量计（MAX17043）
 *   8. FreeRTOS 双核任务
 *
 * HAL 接入一律经 doc/02 §六 的 hal_interfaces.h，本文件不直接碰 SPI/LovyanGFX。
 */
#include <Arduino.h>
#include <esp_heap_caps.h>

#include "board_config.h"
#include "hal_interfaces.h"
#include "hal_shared.h"
#include "ota_client.h"
#include "ui_boot_screen.h"

static const char *TAG = "abbot";

void setup()
{
    Serial.begin(115200);
    const uint32_t t0 = millis();
    while (!Serial && (millis() - t0) < 1000) {
        delay(10);
    }

    Serial.println();
    Serial.printf("[%s] boot, chip=%s rev=%d\n", TAG,
                  ESP.getChipModel(), ESP.getChipRevision());
    Serial.printf("[%s] flash=%dMB psram=%dMB\n", TAG,
                  (int)(ESP.getFlashChipSize() / (1024 * 1024)),
                  (int)(ESP.getPsramSize() / (1024 * 1024)));
    Serial.printf("[%s] lcd=%dx%d backlight gpio=%d\n", TAG,
                  LCD_WIDTH, LCD_HEIGHT, LCD_PIN_BL);
    Serial.printf("[%s] heap@boot: internal_free=%u internal_largest=%u psram_free=%u\n",
                  TAG,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    Serial.printf("[%s] long-press threshold = %dms (HAL only)\n", TAG, LONG_PRESS_MS);
    /* 日志口是哪个 —— 决定屏幕 CS 能不能用 GPIO43：
     * 日志走 UART0 时 GPIO43 就是 TX（CS 与日志抢线 → 面板选不中 → 白屏）；
     * 日志走 USB-CDC 时 GPIO43 空着，CS 可以用。 */
#if ARDUINO_USB_CDC_ON_BOOT
    Serial.printf("[%s] 日志口 = USB-CDC（不占 UART0，CS 可以用 GPIO43）\n", TAG);
#else
    Serial.printf("[%s] 日志口 = UART0（占用 GPIO43！屏幕 CS 不能用 43）\n", TAG);
#endif

    /*
     * 外设初始化结果汇总 —— 升级后的健康自检要看它（doc/04）。
     * TF 卡**不算**：没插卡是合法状态（纯在线模式），而固件升级不碰卡，
     * 不能因为没插卡就把一次成功的升级判成失败。
     */
    bool peripherals_ok = true;

    /* 1. 共享设施：总线锁 + 队列 + I2C 总线 */
    hal_shared_init();

    /* 2. 屏幕 */
    if (LCD_SPI_PROBE) {
        /* 一刀切开「LovyanGFX 配置」与「SPI2 在 GPIO45/46 上是否可用」：
         *   红 = 位翻转对照组（已知可用）
         *   绿 = SPI2 @1MHz 能用
         *   蓝 = SPI3 @1MHz 能用
         *   黄 = SPI2 @100kHz 能用（说明只是跑不快）
         *   青 = SPI2 @500kHz 能用
         * 哪个颜色出现，就说明那条路径通。 */
        Serial.printf("[%s] SPI PROBE: bitbang RED -> SPI2 GREEN -> SPI3 BLUE\n", TAG);
        hal_display_bitbang_begin();
        hal_display_bitbang_fill_rgb565(0xF800);
        Serial.printf("[%s] control: bitbang RED\n", TAG);
        delay(2500);
        hal_display_spi_probe(1, 0x07E0, 1000000u);  /* SPI2 @1MHz -> 绿 */
        delay(3500);
        hal_display_spi_probe(2, 0x001F, 1000000u);  /* SPI3 @1MHz -> 蓝 */
        delay(3500);
        hal_display_spi_probe(1, 0xFFE0, 100000u);   /* SPI2 @100kHz -> 黄 */
        delay(3500);
        hal_display_spi_probe(1, 0x07FF, 500000u);   /* SPI2 @500kHz -> 青 */
        Serial.printf("[%s] SPI PROBE done\n", TAG);
        return;
    }
    if (LCD_BITBANG_TEST) {
        /* 位翻转诊断：完全绕开 LovyanGFX / SPI2 外设，验证「接线 + 面板」这一层 */
        Serial.printf("[%s] BITBANG test mode: 不初始化 LovyanGFX\n", TAG);
        hal_display_bitbang_test();
        Serial.printf("[%s] BITBANG test finished, 请把屏上看到的颜色告诉我\n", TAG);
        return;  /* 纯屏幕诊断：不跑后续流程，面板保持在位翻转状态 */
    }
    if (LCD_FREQ_LADDER) {
        /* 频率阶梯 v2。上一版五档全白是固件 bug：阶梯路径没走 hal_display_init，
         * 背光始终是 0，且面板也不一定真正重新初始化 —— 颜色结果无效。
         * 本版顺序：位翻转填红（已验证可用的对照组）→ LovyanGFX 1/2/4/8MHz
         * 依次填绿/黄/青/品红，每档 3 秒。
         *   红之后能变成别的颜色 → 该频率下 LovyanGFX 可用（最后停的色=最高可用频率）
         *   红之后一直是白/黑     → LovyanGFX 路径整体不通，与频率无关 */
        Serial.printf("[%s] LADDER v2: bitbang RED -> LovyanGFX 1/2/4/8MHz\n", TAG);

        /* 1) 对照组：位翻转整屏填红，不经过任何 SPI 外设 */
        hal_display_bitbang_begin();
        hal_display_bitbang_fill_rgb565(0xF800);
        Serial.printf("[%s] control: bitbang RED (背光已开)\n", TAG);
        delay(2500);

        /* 2) LovyanGFX 逐档降频 */
        static const uint32_t kFreqs[4] = {1000000u, 2000000u, 4000000u, 8000000u};
        static const uint16_t kColors[4] = {0x07E0u, 0xFFE0u, 0x07FFu, 0xF81Fu};
        static const char *kNames[4] = {"绿(1MHz)", "黄(2MHz)", "青(4MHz)", "品红(8MHz)"};
        for (int i = 0; i < 4; i++) {
            if (hal_display_set_freq(kFreqs[i]) != HAL_OK) {
                Serial.printf("[%s] freq=%uMHz init FAILED\n", TAG, kFreqs[i] / 1000000u);
                continue;
            }
            hal_display_set_backlight(5);
            hal_display_fill_rgb565(kColors[i]);
            Serial.printf("[%s] freq=%uMHz -> %s\n", TAG, kFreqs[i] / 1000000u, kNames[i]);
            delay(3000);
        }
        Serial.printf("[%s] LADDER done: 最后停的颜色 = 最高可用频率\n", TAG);
        return;  /* 纯屏幕诊断 */
    }
    if (hal_display_init() != HAL_OK) {
        Serial.printf("[%s] display init failed\n", TAG);
        peripherals_ok = false;
    } else {
        Serial.printf("[%s] display ready\n", TAG);
        /* 开机画面：背光还是 0 时先把图刷进屏，逐档点亮的过程正好把图显影出来。
         * 图是编译进固件的 RGB565 静态数组，不依赖 TF 卡与网络（doc/02 §3.1）。 */
        ui_boot_screen_show();
        /* 逐档点亮背光：真机首刷时能肉眼确认 5 档亮度梯度 */
        for (uint8_t lv = 1; lv <= 5; lv++) {
            hal_display_set_backlight(lv);
            Serial.printf("[%s] backlight level %d\n", TAG, lv);
            delay(300);
        }
        hal_display_set_backlight(2);
        hal_display_flush();

        /* 面板通路自检：红 → 绿 → 蓝 整屏轮播。
         * 这块屏没有 MISO，固件读不回面板状态，纯色是唯一一眼判生死的手段：
         *   依次看到红/绿/蓝 = SPI 通路正常，问题在别处；
         *   始终白/灰       = 面板没收到任何命令（初始化序列没生效）。
         * 自检完把开机图刷回来。 */
        Serial.printf("[%s] selftest: red/green/blue, 800ms each\n", TAG);
        ui_display_selftest_colors();
        ui_boot_screen_show();
        Serial.printf("[%s] boot image drawn\n", TAG);
        hal_display_flush();
    }

    /* 3. TF 卡：没插卡不崩溃，切「纯在线阅后即焚模式」（doc/02 §3.5） */
    if (hal_storage_init_and_scaffold() != HAL_OK) {
        Serial.printf("[%s] no TF card -> online-only mode\n", TAG);
    }

    /* 4. 摄像头 */
    if (hal_camera_init() != HAL_OK) {
        Serial.printf("[%s] camera init failed\n", TAG);
        peripherals_ok = false;
    }

    /* 5. 音频 */
    Serial.printf("[%s] heap@camera_done: internal_free=%u internal_largest=%u psram_free=%u\n",
                  TAG,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (hal_audio_init() != HAL_OK) {
        Serial.printf("[%s] audio init failed\n", TAG);
        peripherals_ok = false;
    }

    /* 6. 摇杆：开机 300ms 动态中点校准 */
    if (hal_joystick_init() != HAL_OK) {
        Serial.printf("[%s] joystick init failed\n", TAG);
        peripherals_ok = false;
    }

    /* 7. 电量计 */
    if (hal_power_init() != HAL_OK) {
        Serial.printf("[%s] power init failed\n", TAG);
        peripherals_ok = false;
    }

    /* 8. 双核任务 */
    abbot_tasks_start();

    /*
     * 9. 升级自检（doc/04）——
     *    只在「本次是待验证升级」时才真正跑：查 NVS 标记 ->
     *    外设初始化成功 + 稳定 20 秒 + 界面核心跳 >= 50 ->
     *    才确认新版本；否则把启动分区指回旧分区并重启。
     *
     *    本函数在 setup() 里**阻塞执行**：setup() 不返回，
     *    「Arduino 核心在 setup() 之后自动 mark valid」那条路径就没有机会插手。
     */
    ota_boot_selfcheck_run(peripherals_ok);

    Serial.printf("[%s] ready\n", TAG);
}

void loop()
{
    /* 所有业务在 FreeRTOS 任务里；loop 只负责看门狗与空闲降功耗 */
    hal_power_tick_idle();
    delay(200);
}
