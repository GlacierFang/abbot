/**
 * hal_shared.h —— HAL 层内部共享设施
 *
 * 契约出处: abbot/doc/02 §2.1 (I2C 互斥)、§3.4 (摇杆事件)、§4.2 (跨核队列)
 *
 * doc/02 §六的 hal_interfaces.h 是「UI 层可见」的唯一契约，本文件是 HAL 内部实现细节，
 * 不新增对外行为 —— 只把契约里已经写死的锁、队列、事件类型落到代码。
 */
#pragma once

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>

#include "hal_interfaces.h"
#include "net_api.h"
#include "storage_io.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ===================== §2.1 共享 I2C 总线 =====================
 * OV5640(SCCB) 与 MAX17043 **物理共享** I2C_NUM_0 (GPIO 4/5)，频率锁定 100kHz。
 * 全机只有一条 I2C 驱动实例（本文件安装），摄像头侧通过
 * camera_config.pin_sccb_sda = -1 + sccb_i2c_port = I2C_NUM_0 复用它，
 * 因此不会出现两个驱动实例抢同一条物理总线。
 *
 * 任何跨设备访问（读电量、写 OV5640 寄存器、跑 AF）都必须先取锁，
 * 取锁超时 100ms —— 取不到说明对面还在用总线，本次操作直接放弃，不阻塞等待。
 *
 * **锁的粒度是「一段操作」而不是「一次事务」**：底层 _raw 系列函数**不取锁**，
 * 调用方自己拿锁。AF 触发 + 状态轮询必须整段持锁，否则电量读会插进对焦序列中间。
 */
SemaphoreHandle_t hal_i2c_mutex(void);
void hal_display_request_redraw(void);
/* UI 核刷完一整屏后置位；hal_power 唤醒时等它再点背光（避免“先黑后白”）。 */
void hal_display_note_redraw_done(void);
void hal_display_note_redraw_if_requested(void);
void hal_display_wait_redraw_done(void);
bool hal_display_take_redraw_request(void);
bool hal_i2c_acquire(void);
void hal_i2c_release(void);
#define HAL_I2C_LOCK_TIMEOUT_MS 100

/* ---------- 底层 I2C 裸操作（调用方必须已持 g_i2c_bus_mutex） ---------- */
bool hal_i2c_write_raw(uint8_t dev, const uint8_t *buf, size_t len);
bool hal_i2c_read_raw(uint8_t dev, uint8_t *buf, size_t len);
/* 写后重复起始再读（MAX17043 读寄存器用这个） */
bool hal_i2c_write_read_raw(uint8_t dev, const uint8_t *wbuf, size_t wlen, uint8_t *rbuf,
                            size_t rlen);
/* 16 位寄存器写：两字节寄存器号（高字节在前）+ 一字节数据 —— OV5640 用 */
bool hal_i2c_write_reg16_raw(uint8_t dev, uint16_t reg, uint8_t val);
/* 16 位寄存器读：写两字节寄存器号后另起一次读事务取一字节 —— OV5640 用 */
bool hal_i2c_read_reg16_raw(uint8_t dev, uint16_t reg, uint8_t *val);
/* 8 位寄存器读（写寄存器号 + 重复起始读）—— MAX17043 用 */
bool hal_i2c_read_reg8_raw(uint8_t dev, uint8_t reg, uint8_t *out, size_t len);

/**
 * 浅休眠唤醒后重建 I2C 驱动实例（休眠期间外设电源域掉电，驱动状态已失效）。
 */
void hal_i2c_reinstall(void);

/**
 * 一次性初始化：总线锁 + 跨核队列 + 共享 I2C 总线。
 * 必须在任何 HAL 初始化之前调用（setup 最开头）。
 */
void hal_shared_init(void);

/* ===================== §3.4 摇杆事件 =====================
 * 按压归类只在 HAL 裁定一次:
 *   CLICK              30ms ~ 600ms(不含 600) 于释放瞬间判定
 *   LONG_PRESS_START   按住 >= 600ms 时触发
 *   LONG_PRESS_END     松开瞬间触发(UI 在 END 上执行退出动作)
 * 不产出双击事件 —— doc/02 §3.4 已废除 250ms 双击窗口。
 */
typedef enum {
    JOY_EVENT_NONE = 0,
    JOY_EVENT_UP,
    JOY_EVENT_DOWN,
    JOY_EVENT_LEFT,
    JOY_EVENT_RIGHT,
    JOY_EVENT_CLICK,
    JOY_EVENT_LONG_PRESS_START,
    JOY_EVENT_LONG_PRESS_END,
    JOY_EVENT_REPEAT /* 连发滚动: 首次触发后 400ms 进入, 每 150ms 一次 */
} joystick_event_type_t;

typedef struct {
    joystick_event_type_t type;
    uint32_t hold_ms; /* SW 按下时长(方向事件为 0) */
    int32_t delta;    /* 方向事件的 ADC 偏移量(相对动态中点) */
} joystick_event_t;

/* ===================== §4.2 跨核队列 ===================== */
#define Q_JOYSTICK_LEN 8
#define Q_UI_COMMAND_LEN 16
#define Q_PHOTO_REQUEST_LEN 4
#define Q_AUDIO_PCM_LEN 8
/*
 * 2026-12-13 内部 RAM 瘦身（真机黑屏复盘，见 lv_conf.h 顶部注释）：
 *
 *   net_request_t = 768B，原来 8 条 = 6144B + 队列头
 *   storage_req_t = 1128B，原来 8 条 = 9024B + 队列头
 *
 * 这两个队列是内部 RAM 里最大的两块静态占用（合计 ≈ 15.3KB）。而它们的
 * 实际并发需求很小：
 *   - net 队列：同一时刻最多 1 个抓拍上传 + 1 个语音通道，4 条已经翻倍冗余。
 *   - storage 队列：task_storage 是**单线程串行**消费，积压 8 条毫无意义 ——
 *     等在第 8 位的请求早就超时了（ui_data 有 gen 代号作废机制）。2 条足够。
 *
 * 省下 3072 + 6768 = 9840B 内部 RAM。
 */
#define Q_NET_REQUEST_LEN 4
#define Q_STORAGE_REQ_LEN 2 /* task_storage 单线程串行化 TF 卡访问的投递口 */

/* ---------- 设备接入状态（kind=5，doc/04 §1.2 自动登记） ---------- */
/**
 * 设备侧「是否已接入学习助手」的状态机。
 *
 * 网关任务（Core 0）在自动登记过程中把状态投回 UI 任务（Core 1），
 * UI 任务据此渲染 OOBE 进度页 —— **UI 不直接发网络请求**，也不自己计时。
 */
#define UI_PAIR_STATE_NONE     0 /* 还没开始 */
#define UI_PAIR_STATE_PENDING  1 /* 正在接入（已联网，登记进行中） */
#define UI_PAIR_STATE_READY    2 /* 已接入云端（密钥已拿到） */
#define UI_PAIR_STATE_FAILED   3 /* 这次没接上，稍后自动重试 */

QueueHandle_t hal_joystick_queue(void);
QueueHandle_t hal_ui_command_queue(void);
QueueHandle_t hal_photo_request_queue(void);
QueueHandle_t hal_audio_pcm_queue(void);
QueueHandle_t hal_net_request_queue(void);
/* hal_storage_req_queue() 与 storage_req_t 已在 storage_io.h 里声明 —— 
 * 那是 UI 读卡层（纯 C）唯一需要看到的存储契约。 */

/* ---------- 内部消息类型 ---------- */

/**
 * ui_command_t.kind = 7：语音播放结束（L-2 音频通道的回执）。
 *
 * 音频任务播完一个 WAV 文件后投这条：UI 收到后**删掉临时文件**（口径 7：播完即删）。
 * `biz_code` 0 = 播放完成，负值 = 播放失败；`text` 带回被播的临时文件路径。
 */
#define UI_CMD_KIND_AUDIO_DONE 7

/**
 * ui_command_t.kind = 8：语音播报状态（F4-4 的产品呈现层）。
 *
 * 网络任务（Core 0）在语音音频通道（L-2）里把进展回报给 UI 核：
 *   biz_code = 1 正在获取语音 / 2 正在播报 / 3 获取失败（提示稍后重试）
 * UI 核据此在解析结果页**底部菜单上方**显示一行状态文案。
 * 状态码定义在 ui_router.h（UI_VOICE_STATE_*）。
 */
#define UI_CMD_KIND_AUDIO_STATE 8

/**
 * `ui_command_t.kind = 7`（语音播放结束）的 `biz_code`：
 *   0  = 播放完成
 *   <0 = 播放失败（HAL 错误码）
 *   **UI_CMD_AUDIO_ABORTED_BY_USER** = 被用户操作打断（F4-5）——
 *   **不是失败**：不报错、不重试，状态行清掉即可（半双工：录音优先，播报让位）。
 */
#define UI_CMD_AUDIO_ABORTED_BY_USER 1

typedef struct {
    uint8_t kind; /* 1=提示 2=网络应答 3=刷新页面 4=文件已落盘 5=设备接入状态 6=学科卡片包
                   * 7=语音播放结束（L-2 音频通道回执）
                   * 8=语音播报状态（F4-4 呈现层；biz_code = UI_VOICE_STATE_*） */
    int32_t biz_code; /* kind=2 时的业务码（0 成功；-1 网络/协议失败；4004 学段未设置等）
                       * kind=5 时为接入状态码（见 UI_PAIR_STATE_*） */
    char text[128];   /* 提示文案，或网络应答的中文摘要 */
    /* kind=2 时：解密后的业务明文（堆内存，**所有权随队列转移给接收方，由 UI 释放） */
    char *payload;
    uint32_t payload_len;
    /* kind=7/8（语音相关）时：这次播报所属的**语音代次**（F4-5）。
     * UI 核据此判断回报是不是「过期的那一次」——
     * 过期的不动状态行，也别去删别人的临时文件。 */
    uint32_t voice_gen;
} ui_command_t;

typedef struct {
    uint8_t want_uxga; /* 1=UXGA 抓拍, 0=HVGA 预览 */
    uint8_t identify;   /* 1=识物（只回名称/类型/简介），0=拍题导学 */
    char session_id[32]; /* 本题会话号（doc/05 §5.1：同题追问沿用同一个） */
    /* 当前卡片上下文（doc/05 §5.1）：学生拍题时屏幕上正在看的那张知识点卡片。
     * 随请求一路带到 net 层，最终写进 solve 明文的 context.pack_id / context.card_id。
     * 没有卡片上下文时留空 —— 服务端据此退化为「纯画面 + 语音」讲解。 */
    char pack_id[24];
    char card_id[24];
} photo_request_t;

typedef struct {
    uint8_t op;     /* 1=播放 PCM 分块 2=开始录音 3=结束录音 4=播放 WAV 文件
                     * 5=播放设备端合成提示音（freq_hz / duration_ms）
                     * 7=流式播放开始（voice_gen） 8=流式播放结束（report_done） */
    uint16_t len;   /* op=1 时的采样点数 */
    int16_t samples[320];
    char path[72]; /* op=4 时的文件路径 */
    uint16_t freq_hz;     /* op=5 时的提示音频率 */
    uint16_t duration_ms; /* op=5 时的提示音时长 */
    /* op=4 时：播完是否回报 UI（kind=7）。1 = 播完投一条 UI_CMD_KIND_AUDIO_DONE，
     * 由 UI 删掉临时文件（口径 7：播完即删）。 */
    uint8_t report_done;
    /* op=4 时：这次播报所属的**语音代次**（F4-5）。
     * 音频任务出声前核对：代次变了 = 用户已经转去做别的事（开始录音 / 新提问）
     * → 这次播报作废（不出声、不报错、不重试）。 */
    uint32_t voice_gen;
} audio_msg_t;

/**
 * 语音音频的临时文件路径（L-2 音频通道）。
 *
 * 放在 TF 卡上是因为 hal_audio_play_wav_file() 从 SD 卡读文件；
 * 但它**不是缓存** —— 播完由 UI 立刻删掉（口径 7：不缓存、不落盘、不排队、不补传）。
 *
 * 名字固定：同一时刻只播一段音频，固定名让「残留」这件事只有一个可查的路径。
 */
#define AUDIO_TMP_PATH "/cache/voice_tmp.wav"

/* storage_asset_job_t / storage_req_t / hal_storage_req_queue() 已移入 storage_io.h：
 * 那里只依赖 FreeRTOS 与标准 C，UI 侧纯 C 读卡层可以直接包含。 */

/* ===================== HAL 内部互调（不在 §六 对外契约里） ===================== */
/* LVGL 绘制缓冲 -> 屏幕的像素搬运 (RGB565)。UI 层不碰 SPI, 只能走这里。 */
void hal_display_blit_rgb565(int x, int y, int w, int h, const uint16_t *pixels);
hal_status_t hal_storage_write_binary(const char *path, const uint8_t *data, uint32_t len);
void hal_camera_release_jpeg(uint8_t *jpg);
/* 取一段 PCM：>=0 为实际取到的采样点数；<0 为 hal_status_t 错误码 */
int hal_audio_read_chunk(int16_t *dst, size_t samples);
/** 一次投给音频任务的 PCM 采样点数上限（单声道 16bit）。
 *  与 hal_audio.cpp 的 AUDIO_CHUNK_MAX 一致：640 字节 = 20ms@16kHz。 */
#define AUDIO_CHUNK_PCM_MAX 320

hal_status_t hal_audio_write_pcm(const int16_t *pcm, size_t samples);
/** 结束流式播报（收 TX、清淡入状态；与 hal_audio_write_pcm 配对）。 */
void hal_audio_end_pcm_stream(uint32_t voice_gen);
void hal_audio_set_muted(bool muted);

/**
 * 投递一次 WAV 文件播放请求（音频消息 op=4，L-2 音频通道）。
 *
 * 调用方（网络任务）只管投递，不阻塞；真正出声在音频任务里做
 * （`hal_audio_play_wav_file()`）。播完音频任务会回报 UI
 * （`UI_CMD_KIND_AUDIO_DONE`），由 UI 删掉临时文件（口径 7：播完即删）。
 *
 * 返回 HAL_OK = 已投递；HAL_ERR_NO_SPACE = 音频队列满（这次没播，
 * 调用方要负责清掉临时文件，别留残留在 TF 卡上）。
 */
hal_status_t hal_audio_request_play_wav(const char *path, uint32_t voice_gen);

/** 播放固件内嵌的倒计时提示音（不占 TF 卡、离线可用）。 */
hal_status_t hal_audio_request_ding(void);

/**
 * 流式播报控制（边下边播，TTS 分段播放用）—— 音频消息 op=7 / op=8。
 *
 * 旧链路是「整段 WAV 下完 → 落盘 → 播文件」，长句要等整段下载完才出声；
 * 新链路把服务端分片 PCM（裸 16bit/16kHz 单声道）直接送进音频任务播。
 * 约定：调用方（网络任务）在发送 PCM 之前先发 `stream_begin`，
 * 全部送完后发 `stream_end`；中途若语音代次变了，音频任务立刻收口。
 */
hal_status_t hal_audio_request_stream_begin(uint32_t voice_gen);
hal_status_t hal_audio_request_stream_end(uint32_t voice_gen, bool report_done);

/* ---------- 播放让位守卫（F4-5：半双工，录音优先） ---------- */
/**
 * 设定「本次播放所属的语音代次」—— 播放过程中若代次变了（用户抢占语音），
 * 播报**立即让位**（半双工铁律：录音优先，播报让位，doc/02 §3.3）。
 *
 * 传 0 = 不设守卫（普通播放）。
 */
void hal_audio_set_voice_gen_guard(uint32_t voice_gen);

/**
 * 上一次播放是否被用户抢占掉了（而不是自然播完）。
 *
 * 抢占**不是失败**（F4-5）：不报错、不重试，状态行清掉即可。
 */
bool hal_audio_play_aborted(void);

/* ---------- 语音播报代次（F4-5） ---------- */
/**
 * 「语音代次」—— 用户每次抢占语音（长按录音 / 发起新提问）就自增一次。
 *
 * 用途：正在进行的 AI 语音链路（下载 / 播报）随时可以问一句
 * 「我还是当前这一代吗」—— 不是了，就说明用户已经转去做别的事了，
 * **这次播报作废**（不是失败：不报错、不重试）。
 *
 * 跨核安全：只有 Core 1（UI 核）自增，读写都是 32 位对齐的普通读写。
 */
uint32_t hal_voice_gen_bump(void);
uint32_t hal_voice_gen_get(void);

/* ---------- FreeRTOS 双核任务启动（doc/02 §4.1） ---------- */
void abbot_tasks_start(void);

/* ---------- §3.6 低功耗状态机（内部） ---------- */
/* 有用户操作时调用，重置空闲计时 */
void hal_power_note_activity(void);
/* 由 Core 1 的监控任务周期调用（建议 1Hz），推进 60s/180s 两级降功耗 */
void hal_power_tick_idle(void);

#ifdef __cplusplus
}
#endif
