/**
 * hal_camera.cpp —— OV5640 拍题与自动对焦
 *
 * 契约: abbot/doc/02 §3.2
 * - XCLK = 12MHz（降频提升 21mm 长排线抗干扰，消除画面绿条/花屏）
 * - PIXFORMAT_JPEG，jpeg_quality = 10（高质量压缩）
 * - fb_count = 1，fb_location = CAMERA_FB_IN_PSRAM
 * - 两级分辨率：预览 FRAMESIZE_HVGA；抓拍切 FRAMESIZE_UXGA，
 *   丢弃切换后的前 2 帧缓冲（等自动曝光/白平衡稳定），抓第 3 帧
 * - VCM 自动对焦固件（约 4KB 寄存器序列）以 const uint8_t 数组编译进固件 Flash，
 *   开机经 SCCB 写入摄像头寄存器；**严禁从 TF 卡动态读取加载补丁**
 * - 触发单次对焦（0x3022 = 0x03），轮询状态寄存器 0x3029，
 *   **1500ms 强制超时熔断** —— 超时立即终止等待并直接抓拍，绝不卡死
 *
 * 总线设计：OV5640 的 SCCB 与 MAX17043 物理共享 I2C_NUM_0（GPIO 4/5）。
 * 这里让摄像头**复用已配置好的共享总线**（pin_sccb_sda = -1 + sccb_i2c_port），
 * 而不是自己再装一个驱动 —— 全机只有一条 I2C 驱动实例，
 * 所有跨设备访问由 g_i2c_bus_mutex 串行化。
 */
#include <Arduino.h>
#include <driver/ledc.h>
#include <driver/i2c.h>
#include <esp_camera.h>
#include <img_converters.h>
#include <esp_heap_caps.h>
#include <sensor.h>
#include <string.h>

#include "board_config.h"
#include "hal_interfaces.h"
#include "hal_shared.h"
#include "ov5640_af_firmware.h"
#include "af_state.h"
#include "preview_pool.h"

static const char *TAG = "hal_camera";

/* LEDC 通道分配：背光占 channel 0（见 hal_display.cpp 的 BL_PWM_CHANNEL），
 * 摄像头 XCLK 另取 channel 2 / timer 1，两者互不干扰。 */
#define CAM_LEDC_CHANNEL LEDC_CHANNEL_2
#define CAM_LEDC_TIMER   LEDC_TIMER_1

/* OV5640 AF 相关寄存器（对齐上游 ov5640_af.c 与 doc/02 §3.2） */
#define OV5640_CMD_MAIN      0x3022 /* AF 命令 */
#define OV5640_CMD_ACK       0x3023
#define OV5640_CMD_PARA0     0x3024
#define OV5640_CMD_PARA4     0x3028
#define OV5640_CMD_FW_STATUS 0x3029 /* AF 固件状态 */
#define OV5640_MCU_CTRL      0x3000 /* AF MCU 控制 */

#define OV5640_AF_TRIG_SINGLE    0x03
#define OV5640_AF_TRIG_CONTINUOUS 0x04
#define OV5640_AF_CMD_PAUSE      0x06
#define OV5640_FW_STATUS_FOCUSED 0x10

/* AF 固件装载区起始地址 */
#define OV5640_AF_FW_BASE 0x8000

/* 熔断时限（1500ms）—— 与状态机里的 AF_TIMEOUT_MS 同一个值，避免两处漂移。 */
#define AF_POLL_TIMEOUT_MS AF_TIMEOUT_MS

static bool s_initialized = false;

/* ------------------------------------------------------------------
 * 摄像头内部 RAM 预留（guard）
 *
 * 背景（1.0.26 实测）：进拍照页时内部 RAM 只剩 free≈34KB、最大连续块 25.5KB，
 * 而 esp_camera_init 的 DMA 缓冲固定要 30720 字节连续块 → 初始化直接失败。
 *
 * 做法：开机时（heap 还很干净、最大块 114KB）先占一块 32KB 连续内部 RAM 不放；
 * 进拍照页调 esp_camera_init 之前把它还回去，那一刻就有一个 32KB 的连续块可用。
 * 这是 hal_storage 里 sdmmc guard 的同一套思路，只是规格换成了摄像头要的大小。
 * ------------------------------------------------------------------ */
/* 2026-12-17（1.0.50 实测）：guard 40KB 时 WiFi 起不来 ——
 *   E wifi: Expected to init 4 rx buffer, actual is 3 → esp_wifi_init 257(NO_MEM)
 *   （静态 RAM 从 1.0.30 的 202KB 长到 1.0.50 的 216KB，再压 40KB guard 就只剩 ~46KB 给 WiFi）
 * 回落到 32KB：相机 DMA 只要 30720 连续块，32KB 本来就够；留 8KB 给 WiFi 起步。 */
#define CAM_RAM_GUARD_BYTES (32 * 1024)
#define CAM_RAM_GUARD_RETRY (32 * 1024)   /* 退出后重占也用 32KB（最大连续块已变小） */
static void *s_cam_ram_guard = NULL;
static bool s_guard_logged = false;

void hal_camera_reserve_ram(void)
{
    if (s_cam_ram_guard != NULL) {
        return;
    }
    size_t want = s_guard_logged ? CAM_RAM_GUARD_RETRY : CAM_RAM_GUARD_BYTES;
    s_cam_ram_guard = heap_caps_malloc(want, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    /* 重占失败时逐级缩小：32KB → 31KB → 30720+512（相机只要 30720 连续块） */
    if (s_cam_ram_guard == NULL) {
        static const size_t kFallback[] = { 31 * 1024, 30720 + 512 };
        for (size_t i = 0; i < sizeof(kFallback) / sizeof(kFallback[0]); i++) {
            s_cam_ram_guard = heap_caps_malloc(kFallback[i], MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            if (s_cam_ram_guard != NULL) {
                break;
            }
        }
    }
    if (!s_guard_logged) {
        s_guard_logged = true;
        Serial.printf("[%s] camera ram guard: %s (%uKB) internal_free=%u largest=%u\n", TAG,
                      s_cam_ram_guard != NULL ? "ok" : "SKIPPED",
                      (unsigned)(want / 1024),
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    }
}

static uint8_t s_sensor_addr = 0;

/* AF 状态机（L-3）：阻塞抓拍路径与非阻塞查询路径共用同一份状态。 */
static af_state_ctx_t s_af;

/* ---------- 底层寄存器访问（16 位寄存器号 + 1 字节数据） ----------
 * 裸操作，不自己取锁 —— 锁由调用方整段持有（AF 触发 + 状态轮询必须在同一把锁里，
 * 否则电量读会插进对焦序列中间）。 */

static bool cam_write_reg(uint16_t reg, uint8_t val)
{
    return hal_i2c_write_reg16_raw(s_sensor_addr, reg, val);
}

static bool cam_read_reg(uint16_t reg, uint8_t *val)
{
    return hal_i2c_read_reg16_raw(s_sensor_addr, reg, val);
}

/**
 * 装载 VCM 自动对焦固件（编译进 Flash 的常量数组）。
 * 顺序对齐上游 ov5640_af.c：复位 AF MCU → 逐字节写入 0x8000 起 →
 * 清命令寄存器 → 置状态寄存器 → 启动 AF MCU。
 */
static void cam_load_af_firmware(void)
{
    /* 复位 AF MCU */
    cam_write_reg(OV5640_MCU_CTRL, 0x20);

    const uint16_t n = (uint16_t)(sizeof(ABBOT_OV5640_AF_FIRMWARE) / sizeof(ABBOT_OV5640_AF_FIRMWARE[0]));
    for (uint16_t i = 0; i < n; i++) {
        cam_write_reg((uint16_t)(OV5640_AF_FW_BASE + i), ABBOT_OV5640_AF_FIRMWARE[i]);
    }

    /* 清命令与参数寄存器 */
    cam_write_reg(OV5640_CMD_MAIN, 0x00);
    cam_write_reg(OV5640_CMD_ACK, 0x00);
    for (uint16_t r = OV5640_CMD_PARA0; r <= OV5640_CMD_PARA4; r++) {
        cam_write_reg(r, 0x00);
    }
    cam_write_reg(OV5640_CMD_FW_STATUS, 0x7f);

    /* 启动 AF MCU */
    cam_write_reg(OV5640_MCU_CTRL, 0x00);

    /* 官方文档 §4.10.4：固件下载完要检查 AFC on —— 0x3001 bit6=0、0x3005 bit6=1 */
    {
        uint8_t v = 0;
        if (cam_read_reg(0x3001, &v)) {
            cam_write_reg(0x3001, (uint8_t)(v & ~0x40));
        }
        if (cam_read_reg(0x3005, &v)) {
            cam_write_reg(0x3005, (uint8_t)(v | 0x40));
        }
    }
    uint8_t fwst = 0;
    if (cam_read_reg(OV5640_CMD_FW_STATUS, &fwst)) {
        /* 文档：0x7F=已下载未运行，0x7E=启动中，0x70=Idle，0x00=对焦中，0x10=合焦 */
        Serial.printf("[%s] AF fw loaded: %u bytes, fw_status=0x%02X\n", TAG, (unsigned)n, fwst);
    } else {
        Serial.printf("[%s] AF fw loaded: %u bytes, fw_status read FAILED\n", TAG, (unsigned)n);
    }
}

/** 持续自动对焦（0x3022 = 0x04）：预览期间由 AF MCU 自己追焦，场景变了不用人管。
 *  之前只发过单次对焦 0x03（进页面一次 + 抓拍前一次），镜头动了就不管了 ——
 *  用户 2026-12-16 反馈「没有自动对焦」。 */
static void cam_af_continuous(void)
{
    if (!s_initialized) {
        return;
    }
    if (!hal_i2c_acquire()) {
        return;
    }
    bool ok = cam_write_reg(OV5640_CMD_MAIN, OV5640_AF_TRIG_CONTINUOUS);
    hal_i2c_release();
    Serial.printf("[%s] AF continuous %s\n", TAG, ok ? "started" : "write FAILED");
}

hal_status_t hal_camera_af_start(void)
{
    if (!s_initialized) {
        /*
         * 驱动还没开（2026-12-13 按需开合改造后，开机不再 init）。
         * UI 进入拍照页时会立刻调本函数，但相机任务此时可能还在
         * esp_camera_init() 里（首次约 2~3 秒）。
         *
         * 这里的处理：**不判超时、不进终态**，只返回 HAL_ERR_INVALID，
         * 让 UI 下次 tick 再试。如果这里直接 force 成 TIMEOUT，用户会看到
         * “对焦失败”—— 明明是正常的开机延迟。
         */
        return HAL_ERR_INVALID;
    }
    af_state_start(&s_af, millis());
    /* 只触发，不等结果 —— 等结果的是 UI 的轮询（hal_camera_af_state）。 */
    if (!hal_i2c_acquire()) {
        af_state_force(&s_af, AF_STATE_TIMEOUT);
        return HAL_ERR_IO;
    }
    bool ok = cam_write_reg(OV5640_CMD_MAIN, OV5640_AF_TRIG_SINGLE);
    hal_i2c_release();
    if (!ok) {
        /* 触发失败 = 这次对焦做不了（直接判超时，UI 显示超时态，不卡死）。 */
        af_state_force(&s_af, AF_STATE_TIMEOUT);
        return HAL_ERR_IO;
    }
    return HAL_OK;
}

af_state_t hal_camera_af_state(void)
{
    if (s_af.state != AF_STATE_FOCUSING) {
        return s_af.state;
    }
    /* 读状态寄存器：只在「对焦中」才读 —— 终态不再碰 I2C。
       调用方负责节流（100~200ms 一次）。 */
    bool reg_ok = false;
    uint8_t st = 0;
    if (hal_i2c_acquire()) {
        reg_ok = cam_read_reg(OV5640_CMD_FW_STATUS, &st);
        hal_i2c_release();
    }
    return af_state_poll(&s_af, millis(), reg_ok, st, AF_POLL_TIMEOUT_MS);
}

/* ---------- 取景预览（F4-1） ---------- */

static bool s_preview_swap = false;
static int s_preview_format_warned = 0; /* 帧格式异常只报前 5 次，别刷屏 */
static bool s_preview_active = false;

void hal_camera_preview_set_swap(bool enable)
{
    s_preview_swap = enable;
}

/** 切格式：**先 set_pixformat 再 set_framesize**（顺序不能反，doc §五 B0）。 */
static void cam_set_format(pixformat_t fmt, framesize_t size);

static void cam_restore_after_capture(void)
{
    /* 联合检查实时预览开关：若抓拍期间用户已退出拍题页，直接切回 JPEG 待机 */
    if (s_preview_active && preview_pool_is_active()) {
        cam_set_format(PIXFORMAT_RGB565, FRAMESIZE_SVGA);
        cam_af_continuous();   /* 抓拍完回到预览：恢复持续对焦 */
    } else {
        s_preview_active = false;
        cam_set_format(PIXFORMAT_JPEG, FRAMESIZE_HVGA);
    }
}

static void cam_set_format(pixformat_t fmt, framesize_t size)
{
    sensor_t *s = esp_camera_sensor_get();
    if (s == NULL) {
        return;
    }
    if (s->set_pixformat != NULL) {
        s->set_pixformat(s, fmt);
    }
    if (s->set_framesize != NULL) {
        s->set_framesize(s, size);
    }
    /* 2026-12-16：真机预览上下颠倒 → 按 OV5640 应用指南 §4.6（0x3820 bit1 垂直翻转 /
     * 0x3821 bit0 水平镜像）把图像翻正。每次改 framesize 后都要重设（驱动会重写这两个寄存器）。 */
    if (s->set_vflip != NULL) {
        s->set_vflip(s, 1);
    }
    if (s->set_hmirror != NULL) {
        s->set_hmirror(s, 0);
    }
}

hal_status_t hal_camera_preview_start(void)
{
    if (!s_initialized) {
        return HAL_ERR_INVALID;
    }
    /* 预览要 RGB565（LVGL 直接显示），驱动默认的 JPEG 不能直接显示。
       用 QVGA（320x240）出图：预览目标 304x228，数据量更小、刷新更快、发热更低。 */
    cam_set_format(PIXFORMAT_RGB565, FRAMESIZE_SVGA);
    /* LV_COLOR_16_SWAP=1（面板按高字节先发）：相机 OV5640 出的 RGB565 是
     * 小端字节序，而 LVGL 的绘制缓冲已被 LV_COLOR_16_SWAP 交换成高字节先行，
     * 二者必须一致 —— 预览拷贝路径要逐像素换一次字节，否则像素的两个字节
     * 颠倒了，颜色就是反的（红蓝互换/发青）。1.0.19 把这里改成 false 就是
     * 「反色」的直接来源，现在恢复成 true。 */
    /* 2026-12-16 真机：swap=true 时画面「反色」→ 关掉。
     * OV5640 的 RGB565 是 MSB 先出（大端），与 LV_COLOR_16_SWAP=1 的 LVGL 缓冲同序，
     * 再换一次字节反而把高低字节颠倒 → 颜色变样。 */
    hal_camera_preview_set_swap(false);
    cam_af_continuous();   /* 预览期间持续对焦（0x04） */
    /* 切完格式先把驱动里残留的旧帧（JPEG 格式）丢掉。
     * 实测：切到 RGB565 后的第一帧还是 JPEG 数据（帧缓冲队列里还是旧格式的），
     * 而 fb->format 已标成 RGB565 → 长度只有 11KB → 被判“意外帧格式”丢弃。
     * 这里连丢 3 帧，让传感器按新格式重新出帧。 */
    for (int i = 0; i < 3; i++) {
        camera_fb_t *stale = esp_camera_fb_get();
        if (stale != NULL) {
            esp_camera_fb_return(stale);
        }
        delay(30);
    }

    /*
     * 2026-12-13 摄像头发热修正（一）：压住自动增益。
     *
     * OV5640 在室内光线不足时会把 AGC 拉满，而**增益拉满时模组电流能翻
     * 好几倍** —— 这是除帧率之外最大的发热源，且用户完全无法感知。
     * 限到 4x：弱光下画面会暗一点、噪点多一点，但温度降得很明显。
     */
    sensor_t *s = esp_camera_sensor_get();
    if (s != NULL) {
        if (s->set_gainceiling != NULL) {
            s->set_gainceiling(s, GAINCEILING_8X);
        }
        if (s->set_ae_level != NULL) {
            s->set_ae_level(s, 0); /* 曝光补偿取中性，别让它自己往高曝光推 */
        }
    }
    s_preview_active = true;
    return HAL_OK;
}

hal_status_t hal_camera_preview_stop(void)
{
    if (!s_initialized) {
        return HAL_ERR_INVALID;
    }
    /* 不再切回 JPEG：初始化就是 RGB565；抓拍时自己会处理。避免退出时做笨重的
       寄存器表切换（也让退出不再栈溢出/发热）。 */

    /*
     * 2026-12-13 摄像头发热修正（二）：退出拍摄页就真正降速。
     *
     * 原来这里只切格式就完事 —— 传感器仍在按原来的最高帧率持续输出，
     * 只是没人取帧而已。把帧率压到最低 + 收死增益上限，传感器出图频率
     * 降低、模拟电路功耗下降，模组才能真正冷下来。
     *
     * 没有做 esp_camera_deinit()：重初始化要 2~3 秒，还可能导致下一次
     * 进页面时对焦参数丢失，体验代价远大于收益。
     */
    sensor_t *s = esp_camera_sensor_get();
    if (s != NULL) {
        /* 注意：sensor_t **没有** set_framerate 成员（2026-12-13 CI 真机编译
         * 报错：'sensor_t' has no member named 'set_framerate'）。
         * OV5640 的帧率调节不在 sensor_t 接口里，只能靠降增益 + 不再取帧
         * 来降功耗。退出预览后由 task_camera 的延时 deinit 真正关掉驱动。 */
        if (s->set_gainceiling != NULL) {
            s->set_gainceiling(s, GAINCEILING_2X); /* 待机期把增益也收死 */
        }
    }
    s_preview_active = false;
    return HAL_OK;
}

hal_status_t hal_camera_preview_grab(uint8_t *dst, uint32_t dst_len)
{
    if (dst == NULL || dst_len == 0) {
        return HAL_ERR_INVALID;
    }
    if (!s_initialized) {
        return HAL_ERR_INVALID;
    }
    const uint32_t t_get0 = millis();
    camera_fb_t *fb = esp_camera_fb_get();
    const uint32_t t_get = millis() - t_get0;
    if (fb == NULL) {
        return HAL_ERR_TIMEOUT;
    }

    /* **逐行居中裁剪**，不能整段 memcpy。
     *
     * 传感器按 HVGA 出图是 480x320（307200 字节），预览缓冲是 304x228
     * （138624 字节）—— 尺寸不同。旧代码 memcpy 前 138624 字节，等于把
     * 每条 480 像素宽的行按 304 像素宽重新解释：画面会**斜向撕裂**，
     * 看着像花屏/雪花，跟 SCCB 接线没有任何关系。
     *
     * 这里按源行宽取每行起始偏移，居中裁出 304x228。
     */
    const uint32_t src_w = fb->width;
    const uint32_t src_h = fb->height;
    if (fb->format != PIXFORMAT_RGB565 || src_w == 0 || src_h == 0 ||
        (uint32_t)fb->len < src_w * src_h * 2) {
        if (s_preview_format_warned < 5) {
            s_preview_format_warned++;
            Serial.printf("[%s] preview: 意外的帧格式 fmt=%d %ux%u len=%u，预览放弃（检查 pixformat 切换）\n",
                          TAG, (int)fb->format, (unsigned)src_w, (unsigned)src_h, (unsigned)fb->len);
        }
        esp_camera_fb_return(fb);
        return HAL_ERR_INVALID;
    }

    uint32_t cw = (src_w < PREVIEW_W) ? src_w : PREVIEW_W;
    uint32_t ch = (src_h < PREVIEW_H) ? src_h : PREVIEW_H;
    const uint32_t row_bytes = cw * 2;
    if (dst_len < row_bytes) {
        esp_camera_fb_return(fb);
        return HAL_ERR_INVALID;
    }
    if (ch > dst_len / row_bytes) {
        ch = dst_len / row_bytes; /* 缓冲更小时再收一点，绝不越界写 */
    }
    /* 整幅画面缩放到 304x228（最近邻采样），不再居中裁剪：
     * 800x600 源只裁中心 304x228 只能看到 38% 的画面，取景像被放大了一样。 */
    uint32_t i;
    for (i = 0; i < ch; i++) {
        uint32_t sy = (uint32_t)(((uint64_t)i * src_h) / ch);
        const uint8_t *srow = fb->buf + (size_t)sy * src_w * 2;
        uint16_t *drow = (uint16_t *)(dst + (size_t)i * row_bytes);
        uint32_t j;
        for (j = 0; j < cw; j++) {
            uint32_t sx = (uint32_t)(((uint64_t)j * src_w) / cw);
            drow[j] = ((const uint16_t *)srow)[sx];
        }
    }
    esp_camera_fb_return(fb); /* 驱动缓冲立刻归还（fb_count=1，不能占着） */

    /* 计时诊断（1.0.56）：到底慢在等帧还是拷贝？每次进页面先打 3 行 + 之后每 120 帧一行 */
    {
        static uint32_t s_diag_cnt = 0;
        s_diag_cnt++;
        if (s_diag_cnt <= 3 || (s_diag_cnt % 120u) == 0u) {
            Serial.printf("[%s] preview timing #%u: fb_get=%ums copy=%ums (%ux%u)\n", TAG,
                          (unsigned)s_diag_cnt, (unsigned)t_get,
                          (unsigned)(millis() - t_get0 - t_get), (unsigned)src_w, (unsigned)src_h);
        }
    }

    const uint32_t n = ch * row_bytes;
    if (s_preview_swap) {
        uint32_t i;
        for (i = 0; i + 1 < n; i += 2) {
            uint8_t t = dst[i];
            dst[i] = dst[i + 1];
            dst[i + 1] = t;
        }
    }
    return HAL_OK;
}

/* ---------- 对外接口 ---------- */

hal_status_t hal_camera_init(void)
{
    if (s_initialized) {
        return HAL_OK;
    }

    camera_config_t config = {};
    config.ledc_channel = CAM_LEDC_CHANNEL;
    config.ledc_timer = CAM_LEDC_TIMER;
    config.pin_d0 = CAM_PIN_D0;
    config.pin_d1 = CAM_PIN_D1;
    config.pin_d2 = CAM_PIN_D2;
    config.pin_d3 = CAM_PIN_D3;
    config.pin_d4 = CAM_PIN_D4;
    config.pin_d5 = CAM_PIN_D5;
    config.pin_d6 = CAM_PIN_D6;
    config.pin_d7 = CAM_PIN_D7;
    config.pin_vsync = CAM_PIN_VSYNC;
    config.pin_href = CAM_PIN_HREF;
    config.pin_pclk = CAM_PIN_PCLK;
    config.pin_xclk = CAM_PIN_XCLK;
    config.pin_pwdn = -1;
    config.pin_reset = -1;
    config.xclk_freq_hz = CAM_XCLK_HZ;
    /* 复用共享 I2C_NUM_0（由 hal_shared_init 统一安装，GPIO 4/5 @100kHz） */
    config.pin_sccb_sda = -1;
    config.pin_sccb_scl = -1;
    config.sccb_i2c_port = I2C_NUM_0;
    /* OV5640 走 RGB565 初始化（参考官方例程：2640 用 JPEG，564/国产用 RGB565）。
       之前 JPEG 初始化再运行时切 RGB565，预览一直取不到帧。 */
    config.pixel_format = PIXFORMAT_RGB565;
    /* 驱动按初始化时的 frame_size 预分配 DMA 缓冲（内部 RAM，需要连续块）。
     * 早先分配了 QVGA（320x240）然后抓拍时 set_framesize(SVGA) —— 但驱动
     * 缓冲块并不会重新分配：fb->width/height 变成 800x600 而 fb->len 还是 153600，
     * fmt2jpg 拿着截断的缓冲压缩 → 得到花屏/garbage JPEG（识物一律说“织物”）。
     * 现在内部 RAM 已腾出：初始化就开 SVGA（驱动要 32KB DMA 连续块，
     * 开机时最大连续块 ~50KB，够）；预览与抓拍都用 SVGA 缓冲。 */
    config.frame_size = FRAMESIZE_SVGA;
    config.jpeg_quality = 10;
    config.fb_count = 1;
    config.fb_location = CAMERA_FB_IN_PSRAM;
    config.grab_mode = CAMERA_GRAB_LATEST;

    /* 把开机预留的 32KB 连续块还回去，紧接着 esp_camera_init 会拿它做 DMA 缓冲 */
    if (s_cam_ram_guard != NULL) {
        heap_caps_free(s_cam_ram_guard);
        s_cam_ram_guard = NULL;
        Serial.printf("[%s] cam guard released -> internal_free=%u largest=%u\n", TAG,
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    }

    esp_err_t err = esp_camera_init(&config);
    /* 失败时一定打出错误码：SCCB 没接（GPIO4/5）时是 ESP_FAIL / ESP_ERR_NOT_FOUND，
     * 内存不足时是 ESP_ERR_NO_MEM，两者排查方向完全不同。 */
    if (err != ESP_OK) {
        /* 初始化半途失败时 XCLK 可能已经起振、传感器在出流 → 退出后「摄像头还在工作」。
         * 这里把摄像头的 XCLK 停掉（占空比清零），传感器没时钟就进待机。 */
        ledc_stop(LEDC_LOW_SPEED_MODE, CAM_LEDC_CHANNEL, 0);
        Serial.printf("[%s] esp_camera_init failed: %s (0x%x)  <- 检查 SCCB(GPIO4/5) 与内存\n",
                      TAG, esp_err_to_name(err), (unsigned)err);
        Serial.printf("[%s] esp_camera_init failed: %s\n", TAG, esp_err_to_name(err));
        Serial.printf("[%s] dma budget: internal_free=%u internal_largest=%u (帧=%ux%u@%u 字节)\n", TAG,
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                      (unsigned)320, (unsigned)240, (unsigned)1600);
        hal_camera_reserve_ram();   /* 失败：把 guard 占回来 */
        return HAL_ERR_IO;
    }

    sensor_t *s = esp_camera_sensor_get();
    if (s == NULL) {
        Serial.printf("[%s] no sensor\n", TAG);
        return HAL_ERR_IO;
    }
    s_sensor_addr = s->slv_addr;

    /* OV5640 VCM AF 固件装载（编译进 Flash，不读 TF 卡） */
    if (!hal_i2c_acquire()) {
        Serial.printf("[%s] i2c busy, skip AF firmware load\n", TAG);
        return HAL_ERR_TIMEOUT;
    }
    cam_load_af_firmware();
    hal_i2c_release();

    /*
     * 2026-12-13 摄像头发热修正（三）：初始化就把 AGC 上限压住。
     *
     * 驱动只要 init 过就会持续取帧（即使没人调 fb_get），所以不能只靠
     * 预览页里限增益 —— 平时就得是低增益状态。默认 GAINCEILING_16X 在
     * 暗光下会把模拟增益拉满，模组烫手。
     */
    if (s->set_gainceiling != NULL) {
        s->set_gainceiling(s, GAINCEILING_4X);
    }
    if (s->set_ae_level != NULL) {
        s->set_ae_level(s, 0);
    }

    s_initialized = true;
    Serial.printf("[%s] OV5640 AF ready, sensor addr=0x%02X, xclk=%dHz\n", TAG, s_sensor_addr,
                  (int)CAM_XCLK_HZ);
    return HAL_OK;
}

hal_status_t hal_camera_start_preview(void)
{
    if (!s_initialized) {
        return HAL_ERR_INVALID;
    }
    sensor_t *s = esp_camera_sensor_get();
    if (s == NULL || s->set_framesize == NULL) {
        return HAL_ERR_IO;
    }
    s->set_framesize(s, FRAMESIZE_SVGA);
    return HAL_OK;
}

hal_status_t hal_camera_stop_preview(void)
{
    /* 停流由驱动侧处理：不再取帧即停。保留接口以满足 doc/02 §六 契约。 */
    return s_initialized ? HAL_OK : HAL_ERR_INVALID;
}

/* fmt2jpg() 内部把输出缓冲写死成 128KB（jpg_buf_len = 128*1024）并静默截断：
 * 质量 85 时 800x600 的 JPEG 才 40~112KB，刚探不到上限；质量提到 92 后
 * 大图直接顶到 131072 字节 —— 截断的 JPEG 没有 EOI、扫描数据不全，
 * 模型看到的是「没拍清楚 / 云端异常」。改用 fmt2jpg_cb 自己给 PSRAM 缓冲。 */
namespace {
constexpr size_t kJpgOutCap = 512u * 1024u;

struct JpgOutSink {
    uint8_t *buf;
    size_t len;
    bool overflow;
};

size_t jpg_out_append(void *arg, size_t index, const void *data, size_t len)
{
    JpgOutSink *sink = (JpgOutSink *)arg;
    if (sink == NULL || data == NULL) {
        return 0;
    }
    if (index != sink->len || len > kJpgOutCap - sink->len) {
        sink->overflow = true;
        return 0;
    }
    memcpy(sink->buf + index, data, len);
    sink->len = index + len;
    return len;
}
}  // namespace

hal_status_t hal_camera_capture_jpeg(uint8_t **out_jpg, size_t *out_len)
{
    if (out_jpg == NULL || out_len == NULL) {
        return HAL_ERR_INVALID;
    }
    *out_jpg = NULL;
    *out_len = 0;
    if (!s_initialized) {
        return HAL_ERR_INVALID;
    }

    sensor_t *s = esp_camera_sensor_get();
    if (s == NULL || s->set_framesize == NULL) {
        return HAL_ERR_IO;
    }

    /* 不在拍照前等 AF：实测每次都是 1500ms 超时且镜头仍在拉风箱，徒增 1.5 秒延迟。
     * 直接拍；取景期间的持续对焦仍保留。 */

    /* 全程保持 RGB565（初始化格式），只把分辨率升到 SVGA，再用 fmt2jpg 压成 JPEG。
       之前运行时切 PIXFORMAT_JPEG 在 OV5640 上不可靠，而且会再次破坏预览。 */
    const uint32_t cap_t0 = millis();
    s->set_framesize(s, FRAMESIZE_SVGA);

    /* 丢弃前 2 帧缓冲，等自动曝光/白平衡稳定；抓第 3 帧。 */
    camera_fb_t *fb = NULL;
    int frame_no = 0;
    for (int attempt = 0; attempt < 30 && frame_no < 3; attempt++) {
        camera_fb_t *f = esp_camera_fb_get();
        if (f == NULL) {
            delay(20);
            continue;
        }
        if (frame_no < 2) {
            esp_camera_fb_return(f); /* 丢弃 */
            frame_no++;
        } else {
            fb = f;
            frame_no++;
        }
    }
    if (fb == NULL) {
        Serial.printf("[%s] no frame captured\n", TAG);
        cam_restore_after_capture();
        return HAL_ERR_TIMEOUT;
    }

    /* 诊断（2026-12-16）：抓到的帧到底多大、有没有被截断 —— 识别不准时先看这行。
     * 驱动帧缓冲是初始化（QVGA）时按 frame_size 分配的，抓拍升 SVGA 后若没跟上，
     * 这里会看到 len 明显小于 width*height*2。 */
    Serial.printf("[%s] capture fb: %ux%u fmt=%d len=%u (expect %u)\n", TAG,
                  (unsigned)fb->width, (unsigned)fb->height, (int)fb->format,
                  (unsigned)fb->len, (unsigned)(fb->width * fb->height * 2u));

    uint8_t *copy = NULL;
    size_t len = 0;
    if (fb->format == PIXFORMAT_RGB565) {
        JpgOutSink sink = {
            (uint8_t *)heap_caps_malloc(kJpgOutCap, MALLOC_CAP_SPIRAM), 0, false};
        if (sink.buf == NULL) {
            esp_camera_fb_return(fb);
            cam_restore_after_capture();
            return HAL_ERR_NO_SPACE;
        }
        bool enc_ok = fmt2jpg_cb(fb->buf, fb->len, fb->width, fb->height,
                                 PIXFORMAT_RGB565, 92, jpg_out_append, &sink);
        esp_camera_fb_return(fb);
        if (!enc_ok || sink.overflow || sink.len < 4u) {
            Serial.printf("[%s] fmt2jpg_cb failed (%ux%u, len=%u, overflow=%d)\n", TAG,
                          (unsigned)fb->width, (unsigned)fb->height, (unsigned)sink.len,
                          (int)sink.overflow);
            heap_caps_free(sink.buf);
            cam_restore_after_capture();
            return HAL_ERR_IO;
        }
        copy = sink.buf;
        len = sink.len;
    } else {
        /* 兼容驱动直接给 JPEG 的情况 */
        copy = (uint8_t *)heap_caps_malloc(fb->len, MALLOC_CAP_SPIRAM);
        if (copy == NULL) {
            esp_camera_fb_return(fb);
            cam_restore_after_capture();
            return HAL_ERR_NO_SPACE;
        }
        memcpy(copy, fb->buf, fb->len);
        len = fb->len;
        esp_camera_fb_return(fb);
    }

    Serial.printf("[%s] capture jpeg: %u bytes, total %ums\n", TAG, (unsigned)len,
                  (unsigned)(millis() - cap_t0));

    /* 切回预览分辨率（格式也跟着回去：预览是 RGB565，否则抓拍是裸数据） */
    cam_restore_after_capture();

    *out_jpg = copy;
    *out_len = len;
    return HAL_OK;
}

void hal_camera_release_jpeg(uint8_t *jpg)
{
    if (jpg != NULL) {
        heap_caps_free(jpg);
    }
}

/**
 * 关闭摄像头：停 DMA、停 XCLK，让 OV5640 进待机。
 *
 * 本板没有引出 PWDN（board_config.h 里没有 CAM_PIN_PWDN），所以做不到
 * 物理断电；能做的就是 esp_camera_deinit() —— 驱动拆了之后 XCLK 停了，
 * OV5640 没有时钟就不会继续出图，模拟电路功耗大幅下降。
 *
 * 注意：deinit 会释放 fb 缓冲和 sensor 结构体。任何还持有 fb 的调用方
 * 必须先归还（我们所有路径都是即取即还 / 拷走即还，安全）。
 */
hal_status_t hal_camera_deinit(void)
{
    if (!s_initialized) {
        return HAL_OK; /* 本来就没开 */
    }
    /* 先让传感器进软件待机：本板没接 PWDN（无法硬断电），
     * 但可以先停掉 AF MCU、再写 OV5640 software power-down（寄存器 0x3008 bit6），
     * 降低传感器/对焦埋块的功耗（否则退出后仍发热）。 */
    if (s_sensor_addr != 0 && hal_i2c_acquire()) {
        bool ok_af = cam_write_reg(OV5640_MCU_CTRL, 0x20);
        bool ok_pd = cam_write_reg(0x3008, 0x42);
        hal_i2c_release();
        Serial.printf("[%s] sensor standby (af=%d pd=%d)\n", TAG, (int)ok_af, (int)ok_pd);
    }
    esp_err_t err = esp_camera_deinit();
    s_initialized = false;
    s_preview_active = false;
    s_sensor_addr = 0;
        /* 确保 XCLK 真的停：把引脚拿回来拉低（esp_camera_deinit 不一定停钟，传感器无 PWDN 控制） */
    pinMode(CAM_PIN_XCLK, OUTPUT);
    digitalWrite(CAM_PIN_XCLK, LOW);
    /* 把 32KB guard 占回来，否则第二次进相机页只剩 30708B（差 12 字节）→ init 失败 */
    hal_camera_reserve_ram();
if (err != ESP_OK) {
        Serial.printf("[%s] esp_camera_deinit failed: %s\n", TAG, esp_err_to_name(err));
        return HAL_ERR_IO;
    }
    Serial.printf("[%s] camera off (sensor idle, XCLK low, guard back)\n", TAG);
    return HAL_OK;
}
