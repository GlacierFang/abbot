/**
 * board_config.h —— ESP32-S3 引脚与总线常量
 *
 * 唯一真相源: abbot/doc/01-硬件物料清单、接线拓扑与物理装配契约.md
 * 引脚矩阵为「零冲突」硬约束, 改任何一个都要先回 doc/01 核账。
 */
#ifndef ABBOT_BOARD_CONFIG_H
#define ABBOT_BOARD_CONFIG_H

#include <stdint.h>

/* ===================== 屏幕 ST7796S (SPI2 / FSPI) ===================== */
/* 摇杆轴映射：本机装配排针朝上，模块 X/Y 相对外壳旋转 90°，
 * 真机实测四个方向都差 90°，等价于对调两轴。置 0 = 按引脚直读。 */
#define JOY_AXIS_SWAP 1
#define JOY_INVERT_Y 1   /* 轴交换后垂直方向仍相反，单独翻一次 */

#define LCD_PIN_MOSI   45   /* SDA  纯高阻输入脚, 无上拉 */
#define LCD_PIN_SCLK   46   /* SCL  纯高阻输入脚, 无上拉 */
#define LCD_PIN_CS     43   /* 片选, 低有效 —— U0TXD */
/*
 * CS 接法 —— 由 LCD_USE_HARDWARE_CS 决定：
 *   1 = 软件控制 CS（引脚 43 = U0TXD）—— 当前采用
 *   0 = CS 直接接地（硬件常选中，固件 pin_cs 置 -1）—— 实测白屏，已弃用
 *
 * 引脚选择的来龙去脉（都是真机实测，不猜）：
 *   · GPIO44 = U0RXD：板载 USB-UART 的 **TX 就接在这里**，空闲时被外部驱动拉高，
 *     与固件驱动的 CS 争用同一根线 → CS 拉不低 → 面板不被选中 → 白屏。
 *   · CS 接地：2026-12-13 实测**仍然白屏**（无法同步初始化指令），此路不通。
 *   · GPIO43 = U0TXD：这块脚本来就是 **MCU 自己往外驱动的**（UART0 的 TX），
 *     外部只有 UART 桥的 RX 在听，不存在电平争用 → 用它当 CS 干净。
 *     固件的 Serial 走 USB-CDC（原生 USB），不占 UART0，斜对角互不打架。
 */
#define LCD_USE_HARDWARE_CS 1

#define LCD_PIN_DC     47   /* 数据/命令 */
#define LCD_PIN_RST    21   /* 硬件复位 */
/* MADCTL(0x36) 取值 —— 照厂商(lcd_init.c)对该模组的实证取值：MX=1 + BGR=1。
 * 若画面左右镜像，把这里的 0x48 改成 0x08（去掉 MX）即可，只差这一个位。 */
#define LCD_MADCTL     0x48

/*
 * 位翻转（bit-bang）串行测试：1 = 开机不走 LovyanGFX，改用和厂商 STM32 驱动
 * 完全相同的位翻转方式初始化面板并刷红/绿/蓝。
 * 目的：把 ESP32 的 SPI2 外设 / DMA / 引脚矩阵配置整层排除掉 ——
 *   能点亮 → 问题在 ESP32 的 SPI 配置（频率/模式/DMA/引脚矩阵）
 *   仍白屏 → 问题在接线或面板本身（与固件 SPI 配置无关）
 * 定位完改回 0。
 */
#define LCD_BITBANG_TEST 0

/*
 * SPI 外设直测：1 = 开机位翻转填红（对照）→ esp-idf spi_master 在 SPI2 填绿 →
 * 在 SPI3 填蓝，并把每个 esp_err_t 打到串口。
 * 位翻转能点亮而 LovyanGFX 1MHz 也白屏，说明问题在 SPI 外设这一层；
 * 这个实验切分「LovyanGFX 配置」与「SPI2 在 GPIO45/46 上是否可用」。测完改回 0。
 */
#define LCD_SPI_PROBE 0

/*
 * SPI 频率阶梯自测：1 = 开机按 1/2/4/8/16MHz 逐档初始化并整屏填色，
 * 屏上最后停住的颜色就代表能正常工作的最高频率（位翻转已证明面板与接线都没问题，
 * 白屏只出在 SPI2 外设路径，最可能是时钟太高）。测完改回 0。
 */
#define LCD_FREQ_LADDER 0
#define LCD_PIN_BL     48   /* 背光 PWM */
#define LCD_WIDTH      320
#define LCD_HEIGHT     480
#define LCD_SPI_FREQ_HZ 18000000   /* 18MHz —— 与屏厂 STM32 例程一致
                                 * （SPI_BaudRatePrescaler_4：72MHz/4 = 18MHz，
                                 * 面板与排线在该速率下已被厂商验证可用）。
                                 * 8MHz 时整屏刷新仍能被肉眼看出逐行刷过，
                                 * 提到 18MHz 把整屏传输时间压到约 0.14 秒。 */

/* ===================== 摄像头 OV5640 (DVP) ===================== */
#define CAM_PIN_SIOD   4    /* I2C_NUM_0 SDA, 与 MAX17043 共用 */
#define CAM_PIN_SIOC   5    /* I2C_NUM_0 SCL, 与 MAX17043 共用 */
#define CAM_PIN_VSYNC  6
#define CAM_PIN_HREF   7
#define CAM_PIN_PCLK   13
#define CAM_PIN_XCLK   15
#define CAM_XCLK_HZ    12000000  /* XCLK 锁定 12MHz */

/* D0~D7 数据线, 顺序必须与 doc/01 一致 */
#define CAM_PIN_D0     11
#define CAM_PIN_D1     9
#define CAM_PIN_D2     8
#define CAM_PIN_D3     10
#define CAM_PIN_D4     12
#define CAM_PIN_D5     18
#define CAM_PIN_D6     17
#define CAM_PIN_D7     16

/* ===================== 电量计 MAX17043 (I2C_NUM_0) ===================== */
#define POWER_I2C_ADDR 0x36

/* ===================== 共享 I2C 总线 (doc/02 §2.1) =====================
 * OV5640 的 SCCB 与 MAX17043 **物理共享** I2C_NUM_0，总线频率统一锁定 100kHz。
 * 摄像头侧不另装驱动：camera_config.pin_sccb_sda = -1 + sccb_i2c_port = I2C_NUM_0，
 * 直接复用这里配置的 Wire 总线；MAX17043 也走同一条总线。
 * 因此所有跨设备访问必须持 g_i2c_bus_mutex（见 hal_shared.h），
 * 且**拍照捕获帧数据期间严禁轮询电量计**。
 */
#define I2C_BUS_FREQ_HZ 100000
#define POWER_I2C_SDA 4   /* 与 CAM_PIN_SIOD 同一根线 */
#define POWER_I2C_SCL 5   /* 与 CAM_PIN_SIOC 同一根线 */

/* ===================== 摇杆 (ADC1) ===================== */
#define JOY_PIN_VRX    2    /* ADC1_CH1, 左右 */
#define JOY_PIN_VRY    3    /* ADC1_CH2, 上下 */
#define JOY_PIN_SW     0    /* 下压, 低有效; 开机瞬间严禁按压 */

/* 摇杆模拟轴中心值与死区 —— 真机标定后回填, 见 doc/03 摇杆仲裁表
 * 死区取 doc/02 §3.4 与 §五 防线表 #3 的 **±650**（12-bit ADC 满量程 0~4095）。
 * 中心值不写死：HAL 开机动态校准（300ms 内连采 20 次取均值），
 * 这里的 JOY_ADC_CENTER 仅作校准失败时的兜底。
 */
#define JOY_ADC_CENTER 2048
#define JOY_ADC_DEADBAND 650

/* 长按阈值: HAL 层唯一裁定来源, UI 层严禁另设阈值 */
#define LONG_PRESS_MS  600

/* ===================== 音频 (I2S_NUM_0, 半双工) ===================== */
#define AUDIO_PIN_MIC_SD   1   /* ICS43434 硅麦输出 */
#define AUDIO_PIN_AMP_DIN  14  /* MAX98357 功放输入 */
#define AUDIO_PIN_BCLK     41  /* 功放 BCLK 与硅麦 SCK 并接 */
#define AUDIO_PIN_LRCLK    42  /* 功放 LRCLK 与硅麦 WS 并接 */
#define AUDIO_SAMPLE_RATE   16000
#define AUDIO_BITS         16
#define AUDIO_CHANNELS     1
/* 切入 AUDIO_RECORDING 后丢弃的唤醒瞬态采样点数: 30ms @16kHz */
#define AUDIO_WARMUP_DISCARD_SAMPLES 480

/* ===================== TF 卡 (板载 SD_MMC 1-Bit) ===================== */
/* 注意参数顺序: CLK 在前, CMD 在后 */
#define TF_PIN_CLK 39
#define TF_PIN_CMD 38
#define TF_PIN_D0  40

/* ===================== 保留脚 (严禁外接) =====================
 * GPIO 19/20  原生 USB D-/D+  (USB_CDC_ON_BOOT=1 烧录调试)
 * GPIO 26~37 内部 8 线 OPI PSRAM / Flash
 * GPIO 43    原生 U0TXD
 */

#endif /* ABBOT_BOARD_CONFIG_H */
