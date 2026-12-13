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

    /* 0. 引脚探针（诊断用，LCD_PIN_PROBE=1 时开）
     *
     * 目的：**验证「核心板的某个 GPIO」与「面板的哪根针」是不是同一根线**
     *（排线插错位时，线看着全接好了，但信号全错位 —— 面板一个像素都不动）。
     *
     * 用法：万用表**直流档**，表笔搭在面板某一根针脚上，看着串口播报；
     * 串口说「GPIO45 HIGH」时，电压就应该是 3.3V —— 说明面板这根针确实是 GPIO45。
     * 每档保持 8 秒（静态电平，万用表读数稳定，不用盯瞬时摆动），整轮两遍。
     * 屏幕接线: 探针 GPIO 与面板针脚对应关系见每行提示。
     */
    if (LCD_PIN_PROBE) {
        const uint8_t kProbePins[6] = {LCD_PIN_BL, LCD_PIN_CS, LCD_PIN_MOSI, LCD_PIN_SCLK, LCD_PIN_DC, LCD_PIN_RST};
        const char *kProbeNames[6] = {"BLK(背光)", "CS(片选)", "SDA(MOSI)", "SCL(SCLK)", "DC(数据/命令)", "RES(复位)"};
        for (int round = 0; round < 2; round++) {
            Serial.printf("[%s] ===== PROBE 第 %d/2 轮 =====
", TAG, round + 1);
            for (int i = 0; i < 6; i++) {
                pinMode(kProbePins[i], OUTPUT);
                Serial.printf("[%s] PROBE GPIO%u = %s -> HIGH 8s（表笔搭面板 %s 脚，应读 3.3V）
",
                             TAG, (unsigned)kProbePins[i], kProbeNames[i], kProbeNames[i]);
                digitalWrite(kProbePins[i], HIGH);
                delay(8000);
                Serial.printf("[%s] PROBE GPIO%u = %s -> LOW 8s（同一根脚，应读 0V）
",
                             TAG, (unsigned)kProbePins[i], kProbeNames[i]);
                digitalWrite(kProbePins[i], LOW);
                delay(8000);
            }
        }
        Serial.printf("[%s] PROBE done, entering normal boot
", TAG);
    }

    /* 1. 共享设施：总线锁 + 队列 + I2C 总线 */
    hal_shared_init();

    /* 2. 屏幕 */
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
