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
#include <esp_system.h>

#include "board_config.h"
#include "hal_interfaces.h"
#include "hal_shared.h"
#include "net_api.h"
#include "ota_client.h"
#include "ui_boot_screen.h"

static const char *TAG = "abbot";

void setup()
{
    Serial.begin(115200);
    const uint32_t t0 = millis();
    uint32_t boot_shown_ms = 0;
    while (!Serial && (millis() - t0) < 1000) {
        delay(10);
    }

    Serial.println();
    Serial.printf("[%s] boot, chip=%s rev=%d\n", TAG,
                  ESP.getChipModel(), ESP.getChipRevision());
    /* 版本号第一行就打出来：今晚已经两次分不清设备跑的是哪一版了 */
    Serial.printf("[%s] fw=%s\n", TAG, NET_FW_VERSION);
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
    /* 复位原因：区分"正常上电"与"崩溃/看门狗重启"。
     * 屏幕上闪回开机画面 = 设备在重启，这一行是判断依据。 */
    {
        const esp_reset_reason_t rr = esp_reset_reason();
        const char *name = "UNKNOWN";
        switch (rr) {
            case ESP_RST_POWERON:  name = "POWERON"; break;
            case ESP_RST_SW:       name = "SW"; break;
            case ESP_RST_PANIC:    name = "PANIC"; break;
            case ESP_RST_INT_WDT:  name = "INT_WDT"; break;
            case ESP_RST_TASK_WDT: name = "TASK_WDT"; break;
            case ESP_RST_WDT:      name = "WDT"; break;
            case ESP_RST_BROWNOUT: name = "BROWNOUT"; break;
            case ESP_RST_DEEPSLEEP:name = "DEEPSLEEP"; break;
            default: break;
        }
        Serial.printf("[%s] reset reason=%d (%s)\n", TAG, (int)rr, name);
    }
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
         *   蓝 = SPI2 @4MHz 非 DMA（已实测可用，零错误整屏 307KB）
         *   绿 = SPI2 @10MHz 开 DMA（最后停在绿 = DMA 通；停在蓝 = DMA 坏） */
        Serial.printf("[%s] SPI PROBE: bitbang RED -> SPI2 GREEN -> SPI3 BLUE\n", TAG);
        hal_display_bitbang_begin();
        hal_display_bitbang_fill_rgb565(0xF800);
        Serial.printf("[%s] control: bitbang RED\n", TAG);
        delay(2500);
        /* 第一刀：非 DMA @4MHz（上一版已实测可用）-> 蓝 */
        hal_display_spi_probe(1, 0x001F, 4000000u, false);
        delay(4000);
        /* 第二刀：DMA @10MHz，大块传输 -> 绿。
         * 最后停在绿 = DMA 也通（可上高频）；停在蓝 = DMA 坏，只能非 DMA。 */
        hal_display_spi_probe(1, 0x07E0, 10000000u, true);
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
        /* 开机画面：先刷图，再一次性把背光开到默认档。
         * 图是编译进固件的 RGB565 静态数组，不依赖 TF 卡与网络（doc/02 §3.1）。
         *
         * 不再做「1→5 档渐亮」：那 5 次 ledcWrite 除了制造亮度动画之外
         * 没有任何功能价值，却让背光变成必须靠 PWM 恢复的一段脆弱链路 ——
         * 真机上 PWM 一旦没生效，屏幕就永久黑着，连图都看不见。
         * 现在背光只有一个动作：设到默认档。 */
        ui_boot_screen_show();
        hal_display_set_backlight(2);
        Serial.printf("[%s] backlight set to level 2\n", TAG);
        hal_display_flush();

        Serial.printf("[%s] boot image drawn\n", TAG);
        hal_display_flush();
        boot_shown_ms = millis();

        /* 红/绿/蓝整屏自检已移除（2026-12-14）。
         * 它只在 bring-up 阶段有意义——那块屏没有 MISO，纯色是当时唯一
         * 能"一眼判生死"的手段。屏幕通路现已验证，继续保留的代价是：
         * 开机多闪三次全屏（约 4.5 秒），每次上电都在闪，很难看。
         * ui_display_selftest_colors() 保留在 HAL 里，需要时手动调用即可。 */
    }

    /* 3. TF 卡：没插卡不崩溃，切「纯在线阅后即焚模式」（doc/02 §3.5） */
    if (hal_storage_init_and_scaffold() != HAL_OK) {
        Serial.printf("[%s] no TF card -> online-only mode\n", TAG);
    }

    /*
     * 4. 摄像头 —— **不在开机时初始化**（2026-12-13 发热修正）。
     *
     * esp_camera_init() 一旦调用，驱动就会持续从传感器取帧，传感器
     * 就一直满速出图 —— 跟有没有人拍照、有没有人看预览都无关。
     * 本板没引 PWDN，断不了电，所以只能“需要时才开”：
     *   - 开机：不管（连探测都不做，探测也要 init）
     *   - 进拍照页：task_camera 里 hal_camera_init()
     *   - 退出拍照页：task_camera 里 hal_camera_deinit()
     *
     * 代价：首次进拍照页约 2~3 秒（初始化 + AF 固件 4077B 装载）。
     * 收益：不拍照时传感器处于待机，不再持续发热、也不占那 300KBPSRAM 帧缓冲。
     *
     * 如果摄像头真坏了，用户会在进拍照页时看到错误提示，而不是开机就黑屏。
     */
    Serial.printf("[%s] camera deferred (init on entering camera page)\n", TAG);
    /* 开机占住 32KB 连续内部 RAM：进拍照页时 esp_camera_init 要 30720 字节连续块，
     * 等到那时候再要已经只剩 25.5KB 了（见 hal_camera.cpp 的说明）。 */
    hal_camera_reserve_ram();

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

    /* 开机图至少停留 3 秒（现在一闪就被 UI 首帧盖住）。 */
    if (boot_shown_ms != 0) {
        uint32_t held = (uint32_t)(millis() - boot_shown_ms);
        if (held < 3000u) {
            delay(3000u - held);
        }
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
