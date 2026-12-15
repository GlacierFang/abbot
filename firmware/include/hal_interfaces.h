/**
 * hal_interfaces.h —— HAL 层唯一对外契约
 *
 * 逐字抄自 abbot/doc/02-硬件抽象层与底层驱动契约.md §六。
 * 任何模块都只能经下列签名访问 HAL, 严禁直接调用 Wire / SD_MMC /
 * i2s_driver_* / esp_camera_* 等底层 API
 * (唯一例外: hal_storage 与 hal_audio 的实现文件自身)。
 *
 * HAL 层只返回 hal_status_t 语义码, 严禁在 HAL 内拼装面向用户的中文文案;
 * 所有面向用户的文案一律经 doc/03 第四节的 ui_show_friendly_error(ErrorCode) 查表渲染。
 */
#pragma once
#include <Arduino.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "af_state.h"   /* AF 三态（纯 C 状态机，L-3） */

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- 通用返回码 ---------- */
typedef enum {
    HAL_OK              = 0,
    HAL_ERR_INVALID     = -1,   // 参数非法
    HAL_ERR_TIMEOUT     = -2,   // 超时（含 AF 对焦熔断）
    HAL_ERR_IO          = -3,   // 底层总线 / SD 读写失败
    HAL_ERR_NOT_FOUND   = -4,   // 文件或目标不存在
    HAL_ERR_NO_SPACE    = -5,   // 空间不足（原子写入失败时保留原文件）
    HAL_ERR_UNSUPPORTED = -6,   // 该设备/状态不支持（如无 TF 卡）
} hal_status_t;

/* ---------- hal_storage：TF 卡存储（SD_MMC 1-Bit） ---------- */
hal_status_t hal_storage_init_and_scaffold(void);                 // 挂载 + 空白卡自愈建全套目录
hal_status_t hal_storage_get_file_size(const char *path, uint32_t *out_size);
hal_status_t hal_storage_read_range(const char *path, uint32_t offset,
                                    uint8_t *buf, uint32_t len, uint32_t *out_read);
hal_status_t hal_storage_read_text(const char *path, char *buf, uint32_t max_len, uint32_t *out_len);
hal_status_t hal_storage_atomic_write_text(const char *path, const char *text, uint32_t len);
hal_status_t hal_storage_list_files(const char *dir_path, void (*cb)(const char *name, void *ctx), void *ctx);
hal_status_t hal_storage_delete_file(const char *path);
/** 递归删目录（含里面所有文件）—— 删学科包目录用。 */
hal_status_t hal_storage_delete_dir(const char *path);
hal_status_t hal_storage_get_dir_usage(const char *dir_path, uint64_t *out_bytes);
hal_status_t hal_storage_get_file_mtime(const char *path, uint32_t *out_epoch);
bool        hal_storage_is_mounted(void);
/**
 * **重写整张卡**（真·格式化）：卸载 → 以 format_if_mount_failed=true 重新挂载。
 *
 * 挂载失败且错误是 FR_NO_FILESYSTEM / FR_INT_ERR 时，IDF 层会
 * **写 MBR 分区表 + f_mkfs 建 FAT 文件系统**（vfs_fat_sdmmc.c 的 partition_card()）。
 * 用途：卡插进去认不出来（exFAT / FAT16 / 分区表损坏）时的**自救通道** ——
 * 没有读卡器的用户也能把卡救回来。
 *
 * ⚠️ 这会**清空整张卡**：卡上的 /config（配网档案）、/records（阅读进度）、
 *    /books（电子书）、/subjects（学科包）全部消失。
 *    Wi-Fi 配置在 NVS（flash）里，**不受影响**，不用重新配网。
 *
 * 返回 HAL_OK = 格式化成功且已重新挂载；HAL_ERR_UNSUPPORTED = 卡读不到（物理问题）。
 */
hal_status_t hal_storage_format_card(void);
/**
 * 清空卡上**我们自己的内容**（保留目录结构与 /config）：
 * 删掉 /books、/subjects、/records、/cache 下的东西，/config 与 /logs 保留。
 * 不可逆，但比格式化温和（配网档案与目录树都在）。
 */
hal_status_t hal_storage_clear_content(void);
/**
 * 恢复出厂：清内容 + **重置 /config 档案**（登记标志、宵禁、配额全回默认），
 * 设备回到「未登记」状态。Wi-Fi 在 NVS（flash）里，仍保留，不用重新配网。
 */
hal_status_t hal_storage_factory_reset(void);
/** 卡已用 / 剩余字节（供存储卡页展示）。卡未挂载时返回 HAL_ERR_UNSUPPORTED。 */
hal_status_t hal_storage_get_space(uint64_t *out_total, uint64_t *out_used);
/**
 * 卡片是否正在被**维护**（格式化 / 清空 / 恢复出厂 进行中）。
 *
 * 为什么要这个标志：音频任务播 TTS 时会**自己**去开卡读 /cache 里的 wav
 * （hal_audio_play_wav_file 直接 SD_MMC.open，不经存储队列）。而格式化会
 * `SD_MMC.end()` 卸载重挂、清空会删掉 /cache —— 音频任务手里的 File 句柄
 * 当场失效，后续 f.read() 读的是失效对象 → 崩溃 / 播报乱码；
 * SD_MMC 驱动本身非线程安全，并发 open 还会破坏 FAT 结构。
 *
 * 维护期间音频任务**不许开卡**（改播设备端提示音或干脆不播）。
 */
bool hal_storage_card_maintenance(void);

/* ---------- hal_display：ST7796S 竖屏 + 背光 PWM ---------- */
hal_status_t hal_display_init(void);
/* 位翻转串行测试（LCD_BITBANG_TEST=1 时由 main 调用）—— 见 board_config.h 的说明 */
void hal_display_bitbang_test(void);
/* 频率阶梯自测：改 SPI 写时钟并重新初始化 + 厂商序列 */
hal_status_t hal_display_set_freq(uint32_t hz);
/* 整屏填充（频率阶梯自测用） */
void hal_display_fill_rgb565(uint16_t color);
/* 位翻转兜底通路：整屏填色 / 画一块像素（LovyanGFX 路径不通时用） */
void hal_display_bitbang_fill_rgb565(uint16_t color);
void hal_display_bitbang_blit_rgb565(int x, int y, int w, int h, const uint16_t *pixels);
/* 位翻转初始化：绕开 SPI 外设复位面板并跑厂商序列（对照/兜底） */
void hal_display_bitbang_begin(void);
/* SPI 外设直测：host_id 传 1=SPI2、2=SPI3；1MHz、模式0、不开 DMA、轮询发送 */
bool hal_display_spi_probe(int host_id, uint16_t color, uint32_t hz, bool use_dma);
hal_status_t hal_display_flush(void);
hal_status_t hal_display_set_backlight(uint8_t level);             // 0~5 档
uint8_t     hal_display_get_backlight(void);
/**
 * 背光从当前 PWM 占空比**平滑淡出**到 0（关机流程用）。
 * steps 为渐暗步数，每步延时 5ms（例如 30 步 ≈ 150ms）。
 */
hal_status_t hal_display_fade_out_backlight(uint16_t steps);

/* ---------- hal_camera：OV5640 拍题 ---------- */
/* 开机时预留摄像头 DMA 要用的 32KB 内部连续 RAM（见 hal_camera.cpp 的说明） */
void hal_camera_reserve_ram(void);
hal_status_t hal_camera_init(void);
hal_status_t hal_camera_start_preview(void);                        // FRAMESIZE_HVGA
hal_status_t hal_camera_capture_jpeg(uint8_t **out_jpg, size_t *out_len);  // 切 UXGA 抓拍，含 1500ms AF 熔断
hal_status_t hal_camera_stop_preview(void);
/** 启动一次单次对焦（**非阻塞**）：只触发，不等结果。UI 随后轮询 hal_camera_af_state()。 */
hal_status_t hal_camera_af_start(void);
/**
 * 查询 AF 状态（对焦中 / 已合焦 / 超时）。
 *
 * 轮询节流由调用方负责（100~200ms 一次，且只在相机页查）——
 * 摄像头与电量计共用 I2C_NUM_0，查太勤会挤占总线。
 */
af_state_t hal_camera_af_state(void);
/** 切到取景预览（RGB565 + HVGA）。抓拍前会自动切回 JPEG。 */
hal_status_t hal_camera_preview_start(void);
/** 退出取景预览（回 JPEG + HVGA）。 */
hal_status_t hal_camera_preview_stop(void);
/** 取一帧预览图（RGB565，拷进 dst；dst 至少 304*228*2 字节）。 */
hal_status_t hal_camera_preview_grab(uint8_t *dst, uint32_t dst_len);
/** 预览字节序开关：true = 逐像素交换两个字节（真机花屏/颜色反相时打开）。 */
void hal_camera_preview_set_swap(bool enable);
/**
 * 关闭摄像头（2026-12-13 发热修正）。
 *
 * 为什么必须有它：esp_camera_init() 一旦调用，驱动就会持续从传感器取帧、
 * 传感器就一直满速出图 —— **跟有没有人调 fb_get 无关**。这就是“不拍照也烫手”
 * 的根因。本板没有引出 PWDN 引脚（见 board_config.h），断不了电，
 * 只能靠 esp_camera_deinit() 停 DMA + 停 XCLK 让传感器进待机。
 *
 * 调用时机：离开拍照页、或抓拍完成后确定不再需要预览时。
 * 下次需要时再 hal_camera_init()（重新初始化约 2~3 秒）。
 */
hal_status_t hal_camera_deinit(void);

/* ---------- hal_photo：拍题抓拍请求（UI 核 → 相机任务） ---------- */
/**
 * 提交一次抓拍请求（投递到 `q_photo_request`，doc/02 §4.2 队列表已定的方向）。
 * `session_id` 是本题会话号（doc/05 §5.1：同题追问沿用同一个），可传 NULL。
 * `pack_id` / `card_id` 是当前卡片上下文（doc/05 §5.1），可传 NULL 或空串。
 * 队列满时返回 `HAL_ERR_NO_SPACE`，由 UI 层给出温和中文提示。
 */
hal_status_t hal_photo_request_submit(const char *session_id, uint8_t want_uxga, uint8_t with_voice, uint8_t identify,
                                      const char *pack_id, const char *card_id);

/* ---------- hal_audio：ICS43434 + MAX98357 半双工 I2S ---------- */
hal_status_t hal_audio_init(void);
hal_status_t hal_audio_start_record(void);                         // 16kHz/16bit/Mono，丢弃首 30ms
hal_status_t hal_audio_stop_record(void);
hal_status_t hal_audio_play_wav_file(const char *path);            // 校验 RIFF 头，跳过 44 字节
hal_status_t hal_audio_play_wav_mem(const uint8_t *wav, size_t len); // 播放内存里的 WAV（内嵌提示音）
/** 音频任务当前是否在播放/录音（维护卡片前要等它做完）。 */
bool hal_audio_is_busy(void);
hal_status_t hal_audio_set_volume(uint8_t level);                  // 1~5 档
/**
 * 停止当前播放（TTS 流式 / WAV 文件）并让功放静音。
 *
 * **跨核安全**：只在 Core 1 置标志位，真正的中断由 Core 0 的音频任务观察 ——
 * 本函数严禁在调用方直接 uninstall I2S 驱动（会和 Core 0 抢 I2S_NUM_0）。
 * 关机流程用它保证「正在关机…」这段不再出声。
 */
hal_status_t hal_audio_stop_playback(void);
/**
 * 设备端合成提示音（不依赖 LittleFS / ding.wav 资产）。
 * 在功放上直接推出 freq_hz 的正弦音，时长 duration_ms 毫秒。
 * 音量沿用 hal_audio_set_volume 的 1~5 档。
 * 必须在音频任务里调用（本函数是阻塞的，会占住 I2S 播放通道）。
 */
hal_status_t hal_audio_play_tone(uint16_t freq_hz, uint16_t duration_ms);

/**
 * 投递一次提示音请求（UI 核 → 音频任务，**不阻塞 UI**）。
 * 音频任务收到后调 hal_audio_play_tone() 真正出声。
 * 队列满时返回 `HAL_ERR_NO_SPACE`，由 UI 层给出温和中文提示。
 */
hal_status_t hal_audio_request_tone(uint16_t freq_hz, uint16_t duration_ms);

/* ---------- hal_joystick：双轴摇杆五向事件 ---------- */
hal_status_t hal_joystick_init(void);                              // 开机 300ms 中点校准
hal_status_t hal_joystick_poll(void);
void hal_joystick_flush_after_wake(void);   /* 唤醒后丢弃那一下按压 */                              // 50Hz 调用，完成消抖与归类后投递队列

/* ---------- hal_power：MAX17043 电量计与低功耗 ---------- */
hal_status_t hal_power_init(void);
hal_status_t hal_power_read_battery(float *out_volts, uint8_t *out_soc);  // 持 g_i2c_bus_mutex
hal_status_t hal_power_enter_light_sleep(void);
void hal_power_set_sleep_minutes(int minutes);   /* 0 = 不休眠 */
int  hal_power_get_sleep_minutes(void);                    // GPIO0 唤醒 + 60 秒周期唤醒（无课程闹钟）
hal_status_t hal_power_enter_deep_sleep(void);

/* ---------- 休眠唤醒后的外设恢复（02 第 3.6 节强制） ---------- */
hal_status_t hal_recover_after_sleep(void);                        // 重建 SPI 屏 / I2C / I2S 状态

#ifdef __cplusplus
}
#endif
