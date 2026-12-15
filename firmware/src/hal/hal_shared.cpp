/**
 * hal_shared.cpp —— HAL 层共享设施实现（总线锁 + 跨核队列 + 共享 I2C 总线）
 *
 * 契约出处: abbot/doc/02 §2.1 (I2C 互斥) / §4.2 (跨核队列规范)
 *
 * 共享总线设计（doc/02 §2.1）：
 *   OV5640 的 SCCB 与 MAX17043 物理共享 I2C_NUM_0（GPIO 4/5），频率锁定 100kHz。
 *   全机**只有一条 I2C 驱动实例** —— 由本文件安装。
 *   摄像头侧通过 camera_config.pin_sccb_sda = -1 + sccb_i2c_port = I2C_NUM_0
 *   复用这条已配置好的总线（SDK 的 esp_camera.h 明确写着
 *   "If pin_sccb_sda is -1, use the already configured I2C bus by number"），
 *   不会出现两个驱动实例抢同一条物理线。
 *   因此所有跨设备访问都必须持 g_i2c_bus_mutex —— 这把锁不是"防打架"的装饰，
 *   而是保证「同一时刻只有一个人在驱动这条物理总线」。
 *
 * 底层用 IDF 的 legacy i2c master API（i2c_master_write_to_device 等）：
 * 它与 esp32-camera 的 SCCB 走的是同一套 legacy 驱动，因此「摄像头复用我们
 * 装的这条总线」这件事才成立。
 */
#include "hal_shared.h"

#include <Arduino.h>
#include <driver/i2c.h>

#include "board_config.h"

/* ---------- 全局 I2C 总线互斥锁 ---------- */
static SemaphoreHandle_t s_i2c_mutex = NULL;

/* ---------- 语音代次（F4-5） ---------- */
/*
 * 「语音代次」—— 用户每次抢占语音（长按录音 / 发起新提问）就自增。
 *
 * 为什么需要它：AI 语音的下载与播放是**跨核异步**的（UI 核发起，
 * 网络核下载，音频核出声）。这中间用户完全可能已经开始说下一句了 ——
 * 那次播报就**不该再出声**（半双工：录音优先）。
 *
 * 光靠「有没有人在录音」判断不够：用户说完松开后录音就结束了，
 * 但那次下载可能还在路上 —— 代次是「用户意图」的持久标记，比瞬时状态可靠。
 *
 * 跨核安全：只有 Core 1（UI 核）自增；读的都是 32 位对齐的普通读写。
 */
static volatile uint32_t s_voice_gen = 0;

uint32_t hal_voice_gen_bump(void)
{
    return ++s_voice_gen;
}

uint32_t hal_voice_gen_get(void)
{
    return s_voice_gen;
}

/* 临时音频文件的归属代次 —— 谁下载的（见 hal_shared.h 的说明）。 */
static volatile uint32_t s_audio_tmp_owner_gen = 0;

uint32_t hal_audio_tmp_owner_gen(void)
{
    return s_audio_tmp_owner_gen;
}

void hal_audio_tmp_owner_set(uint32_t voice_gen)
{
    s_audio_tmp_owner_gen = voice_gen;
}

/* ---------- 跨核队列 ---------- */
static QueueHandle_t s_q_joystick = NULL;
static QueueHandle_t s_q_ui = NULL;
static QueueHandle_t s_q_photo = NULL;
static QueueHandle_t s_q_audio = NULL;
static QueueHandle_t s_q_net = NULL;
static QueueHandle_t s_q_storage = NULL;

SemaphoreHandle_t hal_i2c_mutex(void)
{
    return s_i2c_mutex;
}

QueueHandle_t hal_joystick_queue(void) { return s_q_joystick; }
QueueHandle_t hal_ui_command_queue(void) { return s_q_ui; }
QueueHandle_t hal_photo_request_queue(void) { return s_q_photo; }
QueueHandle_t hal_audio_pcm_queue(void) { return s_q_audio; }
QueueHandle_t hal_net_request_queue(void) { return s_q_net; }
QueueHandle_t hal_storage_req_queue(void) { return s_q_storage; }

/*
 * 投递一条不等待应答的存储请求（长耗时操作用，见 storage_io.h 注释）。
 * req.reply = NULL -> 存储任务执行完不 give 信号量，UI 靠 ui_storage_state 拿结果。
 */
bool hal_storage_post_async(uint8_t op)
{
    if (s_q_storage == NULL) {
        return false;
    }
    storage_req_t req;
    memset(&req, 0, sizeof(req));
    req.op = op;
    req.reply = NULL;
    return xQueueSend(s_q_storage, &req, 0) == pdTRUE;
}

/**
 * 提交一次抓拍请求（UI 核 → 相机任务）。
 * 队列满不阻塞 UI：直接回 `HAL_ERR_NO_SPACE`，由 UI 层出温和提示。
 */
hal_status_t hal_photo_request_submit(const char *session_id, uint8_t want_uxga, uint8_t with_voice, uint8_t identify,
                                      const char *pack_id, const char *card_id)
{
    if (s_q_photo == NULL) {
        return HAL_ERR_INVALID;
    }
    photo_request_t req;
    memset(&req, 0, sizeof(req));
    req.want_uxga = want_uxga;
    req.with_voice = with_voice;
    req.identify = identify;
    if (session_id != NULL) {
        strncpy(req.session_id, session_id, sizeof(req.session_id) - 1);
    }
    /* 当前卡片上下文：拍题时要拿它对齐学生屏幕上那张卡（doc/05 §5.1） */
    if (pack_id != NULL) {
        strncpy(req.pack_id, pack_id, sizeof(req.pack_id) - 1);
    }
    if (card_id != NULL) {
        strncpy(req.card_id, card_id, sizeof(req.card_id) - 1);
    }
    if (xQueueSend(s_q_photo, &req, 0) != pdTRUE) {
        return HAL_ERR_NO_SPACE;
    }
    return HAL_OK;
}

/* ---------- 音频提示音请求（UI 核 → 音频任务） ---------- */

/**
 * 投递一次提示音请求（不阻塞 UI）。
 * UI 只管发请求，真正出声在音频任务里做（hal_audio_play_tone）。
 */
hal_status_t hal_audio_request_tone(uint16_t freq_hz, uint16_t duration_ms)
{
    if (s_q_audio == NULL) {
        return HAL_ERR_INVALID;
    }
    audio_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.op = 5; /* 设备端合成提示音 */
    msg.freq_hz = freq_hz;
    msg.duration_ms = duration_ms;
    if (xQueueSend(s_q_audio, &msg, 0) != pdTRUE) {
        return HAL_ERR_NO_SPACE;
    }
    return HAL_OK;
}

/** 播放固件内嵌提示音（倒计时结束的 ding）。 */
hal_status_t hal_audio_request_ding(void)
{
    if (s_q_audio == NULL) {
        return HAL_ERR_INVALID;
    }
    audio_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.op = 6; /* 内嵌提示音 */
    if (xQueueSend(s_q_audio, &msg, 0) != pdTRUE) {
        return HAL_ERR_NO_SPACE;
    }
    return HAL_OK;
}

/* ---------- 语音音频通道（L-2） ---------- */

/**
 * 投递一次 WAV 文件播放请求（音频消息 op=4）。
 *
 * 只投递不阻塞：真正出声在音频任务里做（hal_audio_play_wav_file()）。
 */
hal_status_t hal_audio_request_play_wav(const char *path, uint32_t voice_gen)
{
    if (s_q_audio == NULL || path == NULL || path[0] == '\0') {
        return HAL_ERR_INVALID;
    }
    audio_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.op = 4;                /* 播放 WAV 文件 */
    msg.report_done = 1;       /* 播完回报 UI，由 UI 删临时文件 */
    msg.voice_gen = voice_gen; /* F4-5：出声前核对代次，用户已转去别处就作废 */
    snprintf(msg.path, sizeof(msg.path), "%s", path);
    if (xQueueSend(s_q_audio, &msg, 0) != pdTRUE) {
        return HAL_ERR_NO_SPACE;
    }
    return HAL_OK;
}

/**
 * 删掉语音音频临时文件（含原子写留下的 .tmp / .bak 兄弟文件）。
 *
 * 只投递请求给存储任务 —— TF 卡由 task_storage 独占访问，
 * 这里不直接扫盘（doc/02 §4.2）。
 */
void hal_audio_delete_temp_file(void)
{
    QueueHandle_t q = hal_storage_req_queue();
    if (q == NULL) {
        return;
    }
    const char *paths[3] = {
        AUDIO_TMP_PATH,
        AUDIO_TMP_PATH ".tmp",
        AUDIO_TMP_PATH ".bak",
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        storage_req_t req;
        memset(&req, 0, sizeof(req));
        req.op = STORAGE_OP_DELETE;
        snprintf(req.path, sizeof(req.path), "%s", paths[i]);
        xQueueSend(q, &req, 0);
    }
}

/** 安装共享 I2C 总线：GPIO 4/5 @ 100kHz（doc/02 §2.1 强制） */
static void hal_i2c_install(void)
{
    i2c_config_t conf;
    memset(&conf, 0, sizeof(conf));
    conf.mode = I2C_MODE_MASTER;
    conf.sda_io_num = POWER_I2C_SDA;
    conf.scl_io_num = POWER_I2C_SCL;
    conf.sda_pullup_en = true;
    conf.scl_pullup_en = true;
    conf.master.clk_speed = I2C_BUS_FREQ_HZ;

    esp_err_t err = i2c_param_config(I2C_NUM_0, &conf);
    if (err != ESP_OK) {
        Serial.printf("[hal_shared] i2c_param_config failed: %s\n", esp_err_to_name(err));
        return;
    }
    err = i2c_driver_install(I2C_NUM_0, I2C_MODE_MASTER, 0, 0, 0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        /* INVALID_STATE = 已被安装（例如摄像头先初始化了），可继续复用 */
        Serial.printf("[hal_shared] i2c_driver_install failed: %s\n", esp_err_to_name(err));
    }
}

/**
 * 开机总线自检：确认共享 I2C 上真的挂得住器件。
 *
 * MAX17043（0x36）不看 XCLK，上电就该应答 —— 它不应答基本就是
 * SDA/SCL 接反、没有上拉、或者器件没供电。这三点不成立的话，
 * 后面摄像头 SCCB 也一定不通，先在串口看到这一行能省掉很多猜测。
 *
 * **故意不探摄像头 0x3C**：OV5640 要 XCLK 起来才应答 SCCB，
 * 开机时摄像头时钟还没起，探它只会得到一个误导性的“没找到”。
 */
static void hal_i2c_bus_probe(void)
{
    uint8_t dummy = 0;
    esp_err_t err = i2c_master_read_from_device(I2C_NUM_0, POWER_I2C_ADDR, &dummy, 1,
                                                 pdMS_TO_TICKS(50));
    if (err == ESP_OK) {
        Serial.printf("[hal_shared] i2c 自检：0x%02X(电量计) 在线\n", POWER_I2C_ADDR);
    } else {
        Serial.printf("[hal_shared] i2c 自检：0x%02X 无应答(%s) —— 查 SDA/SCL/上拉/供电\n",
                      POWER_I2C_ADDR, esp_err_to_name(err));
    }
}

void hal_i2c_reinstall(void)
{
    /* 浅休眠后驱动句柄已失效：先删再装，保证引脚与频率重新落到配置上 */
    i2c_driver_delete(I2C_NUM_0);
    hal_i2c_install();
    hal_i2c_bus_probe();
}

/**
 * 一次性初始化：总线锁 + 队列 + 共享 I2C 总线。
 * 必须在任何 HAL 初始化之前调用（setup 最开头）。
 */
void hal_shared_init(void)
{
    if (s_i2c_mutex == NULL) {
        s_i2c_mutex = xSemaphoreCreateMutex();
    }

    if (s_q_joystick == NULL) {
        s_q_joystick = xQueueCreate(Q_JOYSTICK_LEN, sizeof(joystick_event_t));
    }
    if (s_q_ui == NULL) {
        s_q_ui = xQueueCreate(Q_UI_COMMAND_LEN, sizeof(ui_command_t));
    }
    if (s_q_photo == NULL) {
        s_q_photo = xQueueCreate(Q_PHOTO_REQUEST_LEN, sizeof(photo_request_t));
    }
    if (s_q_audio == NULL) {
        s_q_audio = xQueueCreate(Q_AUDIO_PCM_LEN, sizeof(audio_msg_t));
    }
    if (s_q_net == NULL) {
        s_q_net = xQueueCreate(Q_NET_REQUEST_LEN, sizeof(net_request_t));
    }
    if (s_q_storage == NULL) {
        s_q_storage = xQueueCreate(Q_STORAGE_REQ_LEN, sizeof(storage_req_t));
    }

    hal_i2c_install();
}

bool hal_i2c_acquire(void)
{
    if (s_i2c_mutex == NULL) {
        return false;
    }
    return xSemaphoreTake(s_i2c_mutex, pdMS_TO_TICKS(HAL_I2C_LOCK_TIMEOUT_MS)) == pdTRUE;
}

void hal_i2c_release(void)
{
    if (s_i2c_mutex != NULL) {
        xSemaphoreGive(s_i2c_mutex);
    }
}

/* ---------- 底层裸操作：调用方必须已持锁 ---------- */

bool hal_i2c_write_raw(uint8_t dev, const uint8_t *buf, size_t len)
{
    return i2c_master_write_to_device(I2C_NUM_0, dev, buf, len,
                                       pdMS_TO_TICKS(HAL_I2C_LOCK_TIMEOUT_MS)) == ESP_OK;
}

bool hal_i2c_read_raw(uint8_t dev, uint8_t *buf, size_t len)
{
    return i2c_master_read_from_device(I2C_NUM_0, dev, buf, len,
                                        pdMS_TO_TICKS(HAL_I2C_LOCK_TIMEOUT_MS)) == ESP_OK;
}

bool hal_i2c_write_read_raw(uint8_t dev, const uint8_t *wbuf, size_t wlen, uint8_t *rbuf,
                            size_t rlen)
{
    /* 写后重复起始再读 —— MAX17043 读寄存器的时序 */
    return i2c_master_write_read_device(I2C_NUM_0, dev, wbuf, wlen, rbuf, rlen,
                                         pdMS_TO_TICKS(HAL_I2C_LOCK_TIMEOUT_MS)) == ESP_OK;
}

bool hal_i2c_write_reg16_raw(uint8_t dev, uint16_t reg, uint8_t val)
{
    /* 两字节寄存器号（高字节在前）+ 一字节数据 —— 对齐上游 SCCB_Write16 */
    uint8_t buf[3];
    buf[0] = (uint8_t)(reg >> 8);
    buf[1] = (uint8_t)(reg & 0xFF);
    buf[2] = val;
    return hal_i2c_write_raw(dev, buf, sizeof(buf));
}

bool hal_i2c_read_reg16_raw(uint8_t dev, uint16_t reg, uint8_t *val)
{
    /* 写两字节寄存器号后另起一次读事务取一字节 —— 对齐上游 SCCB_Read16 */
    uint8_t addr[2];
    addr[0] = (uint8_t)(reg >> 8);
    addr[1] = (uint8_t)(reg & 0xFF);
    if (!hal_i2c_write_raw(dev, addr, sizeof(addr))) {
        return false;
    }
    return hal_i2c_read_raw(dev, val, 1);
}

bool hal_i2c_read_reg8_raw(uint8_t dev, uint8_t reg, uint8_t *out, size_t len)
{
    /* 写一字节寄存器号 + 重复起始读 —— MAX17043 的读寄存器时序 */
    return hal_i2c_write_read_raw(dev, &reg, 1, out, len);
}

/* ---------- 唤醒后强制整屏重绘请求
 * 浅休眠唤醒时面板被重新初始化、GRAM 回到默认白，
 * 而 LVGL 认为画面没变、不会主动重画 —— 结果就是白屏。
 * HAL 侧置位，UI 核取走并 lv_obj_invalidate(lv_scr_act())。
 * HAL 不直接依赖 LVGL，用这个单向标志解耦。 ---------- */
static volatile bool s_display_redraw_req = false;
static volatile bool s_display_redraw_done = false;
static volatile bool s_display_redraw_pending = false;

void hal_display_request_redraw(void)
{
    s_display_redraw_req = true;
    s_display_redraw_done = false;
}

bool hal_display_take_redraw_request(void)
{
    if (!s_display_redraw_req) {
        return false;
    }
    s_display_redraw_req = false;
    s_display_redraw_pending = true;
    return true;
}

/* UI 核把整屏重绘刷完后调用（在 lv_timer_handler 返回后）。 */
void hal_display_note_redraw_done(void)
{
    s_display_redraw_done = true;
}

/* 带条件的版本：只有本次确实处理过重绘请求才置完成，避免普通帧误放行。 */
void hal_display_note_redraw_if_requested(void)
{
    if (s_display_redraw_pending) {
        s_display_redraw_pending = false;
        s_display_redraw_done = true;
    }
}

/* 等 UI 核把整屏重绘刷完（最多 200ms）。HAL 不依赖 LVGL，靠单向标志等。 */
void hal_display_wait_redraw_done(void)
{
    const uint32_t t0 = millis();
    while (!s_display_redraw_done && (uint32_t)(millis() - t0) < 200u) {
        /* 让出 CPU 给 UI 核把这一帧真的推出去 */
        delay(1);
    }
    s_display_redraw_done = false;
    s_display_redraw_pending = false;
}
