/**
 * tasks.cpp —— FreeRTOS 双核任务骨架
 *
 * 契约: abbot/doc/02 §4.1（双核硬划分）/ §4.2（跨核队列规范）
 *
 *   Core 1（界面核）
 *     task_joystick —— 50Hz 摇杆采样（方向/短按/长按归类，doc/02 §3.4）
 *     task_ui_fsm   —— 事件分发与页面路由骨架
 *   Core 0（IO 核）
 *     task_camera   —— 取景预览 / AF 对焦 / UXGA 抓拍
 *     task_audio    —— I2S 半双工录音与 TTS 流式播放
 *     task_storage  —— TF 卡读写（单线程串行化，不加锁）
 *     task_net_worker —— 网络请求投递（HTTP/TLS 传输尚未接入）
 *
 * 铁律（doc/02 §4.1）：
 *   - Core 1 任务严禁执行阻塞式网络或 TF 卡 IO
 *   - Core 0 产出的结果一律经队列投递回 Core 1，严禁 Core 0 直接调 LVGL
 *   - 任务栈分配在内部 SRAM，大块缓冲走 PSRAM
 */
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <string.h>

#include "audio_retry.h"
#include "board_config.h"
#include "hal_interfaces.h"
#include "hal_shared.h"
#include "net_req.h"
#include "ota_client.h"
#include "preview_pool.h"
#include "lvgl.h"
#include "ui_display_port.h"
#include "ui_pages.h"
#include "ui_router.h"
#include "voice_capture.h"

static const char *TAG = "tasks";

/* ================= Core 1：界面核 ================= */

/** 50Hz 摇杆采样：方向 + 按压归类，全部在 HAL 内裁定 */
static void task_joystick(void *arg)
{
    (void)arg;
    TickType_t last_wake = xTaskGetTickCount();
    for (;;) {
        hal_joystick_poll();
        /* 50Hz —— doc/02 §3.4 的连发时序（400ms 进入 / 150ms 一次）依赖这个节拍 */
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(20));
    }
}

/** 界面核：LVGL 渲染 + 事件分发 + 页面路由与浮层优先级 */
static void task_ui_fsm(void *arg)
{
    (void)arg;
    QueueHandle_t q = hal_joystick_queue();
    QueueHandle_t qcmd = hal_ui_command_queue();

    /* LVGL 必须在**使用它的那个任务**里初始化 —— 页面对象与 lv_timer_handler
     * 必须同属一个任务, 否则对象树会跨任务踩内存。 */
    ui_display_port_init();
    ui_router_init();

    /* F9-2：开机回读音量 / 屏幕亮度档位并立刻应用 ——
       否则「重启后仍在」只是设置页里的数字变了，屏幕亮度没变。
       读卡走存储队列（doc/02 §4.2），这里不直接碰 TF 卡。 */
    ui_pages_apply_saved_levels();

    TickType_t last_wake = xTaskGetTickCount();
    for (;;) {
        joystick_event_t ev;
        if (q != NULL && xQueueReceive(q, &ev, pdMS_TO_TICKS(10)) == pdTRUE) {
            /* 有用户操作 —— 重置低功耗空闲计时 */
            hal_power_note_activity();
            /* 事件交给 LVGL 页面状态机（doc/03 §3.2 六手势宪法） */
            ui_router_handle_joystick(&ev);
        }

        ui_command_t cmd;
        if (qcmd != NULL && xQueueReceive(qcmd, &cmd, 0) == pdTRUE) {
            if (cmd.kind == 1) {
                ui_toast(cmd.text);
            } else if (cmd.kind == 2) {
                /* 云端应答：所有权转给 UI 层（UI 负责释放与渲染） */
                ui_router_handle_net_reply(cmd.biz_code, cmd.payload, cmd.payload_len);
                cmd.payload = NULL;
            } else if (cmd.kind == 5) {
                /* 设备接入状态变化（自动登记，doc/04 §1.2） */
                ui_router_set_pair_state((int)cmd.biz_code);
            } else if (cmd.kind == 6) {
                /* 学科卡片包（网络任务解好的明文）—— 所有权转移给 UI 层 */
                ui_router_handle_cards((card_pack_t *)cmd.payload, cmd.biz_code);
                cmd.payload = NULL;
            } else if (cmd.kind == UI_CMD_KIND_AUDIO_DONE) {
                /*
                 * 语音播完了（L-2 音频通道）：删掉临时音频文件。
                 *
                 * 口径 7：播完即删 —— TF 卡上不留音频残留。
                 * 删文件走存储队列（UI 核不直接碰 TF 卡，doc/02 §4.2）。
                 */
                /*
                 * F4-5：只有「这份文件还是本次请求的那份」才删 ——
                 * 临时文件是固定名，若期间来了新的一次下载，删了就把新文件删了。
                 */
                if (cmd.voice_gen == 0 || hal_audio_tmp_owner_gen() == cmd.voice_gen) {
                    hal_audio_delete_temp_file();
                }
                /*
                 * F4-4（产品呈现）：播完了就把状态行清掉（不留在屏幕上）。
                 * 播失败（biz_code < 0）时给一句失败提示，而不是装作没事。
                 *
                 * F4-5：**被用户抢占**不是失败 —— 不给「请稍后重试」，只清状态行。
                 */
                if (cmd.biz_code == 0 || cmd.biz_code == UI_CMD_AUDIO_ABORTED_BY_USER) {
                    /*
                     * 过期回报（用户已经转去做别的事了）不改状态行 ——
                     * 否则会把新一轮的「正在播报」清掉。
                     */
                    if (cmd.voice_gen == 0 || cmd.voice_gen == hal_voice_gen_get()) {
                        ui_router_set_voice_status(UI_VOICE_STATE_NONE);
                    }
                } else {
                    ui_router_set_voice_status(UI_VOICE_STATE_FAILED);
                }
            } else if (cmd.kind == UI_CMD_KIND_AUDIO_STATE) {
                /*
                 * 语音播报状态回报（网络任务 → UI 核，F4-4）：
                 *   正在播报（已下载落盘并投给音频任务）/ 获取失败（请稍后重试）。
                 *
                 * F4-5：回报带语音代次 —— 过期的那一次（用户已经转去做别的事了）
                 * 不许再改状态行，否则会把新一轮的状态覆盖掉。
                 */
                if (cmd.voice_gen == 0 || cmd.voice_gen == hal_voice_gen_get()) {
                    ui_router_set_voice_status((int)cmd.biz_code);
                }
            }
        }

        lv_tick_inc(5);
        lv_timer_handler();
        /* 番茄钟等需要持续推进的界面状态（毫秒计数） */
        ui_router_tick();
        /* 升级自检心跳（doc/04）：界面核每转一圈打一个点。
           升级后的健康自检要看到心跳数 >= 50 才肯确认新版本。 */
        ota_selfcheck_heartbeat();
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(5));
    }
}

/* ================= Core 0：IO 核 ================= */

/** 拍照任务：AF 对焦 → UXGA 抓拍 → 落盘 → 队列投回 Core 1 */
static void task_camera(void *arg)
{
    (void)arg;
    QueueHandle_t q = hal_photo_request_queue();
    static bool s_preview_on = false;
    preview_pool_init();   /* F4-1：取景预览帧池（双缓冲 + 队列） */
    for (;;) {
        /* ① 取景预览（F4-1）：开着就抓一帧塞进帧池。
           预览开关在 UI 核那边（进/出拍题页），格式切换在这里做。 */
        bool want_preview = preview_pool_is_active();
        if (want_preview != s_preview_on) {
            s_preview_on = want_preview;
            if (s_preview_on) {
                hal_camera_preview_start();
            } else {
                hal_camera_preview_stop();
            }
        }
        if (s_preview_on) {
            uint8_t idx = 0;
            if (preview_pool_acquire(&idx)) {
                uint8_t *dst = preview_pool_pixels(idx);
                if (dst != NULL && hal_camera_preview_grab(dst, PREVIEW_BYTES) == HAL_OK) {
                    preview_pool_commit(idx);
                } else {
                    preview_pool_give_back(idx);
                }
            }
        }

        /* ② 抓拍请求：最多等 20ms —— 预览期间也要能及时响应拍照。 */
        photo_request_t req;
        if (q == NULL || xQueueReceive(q, &req, pdMS_TO_TICKS(20)) != pdTRUE) {
            continue;
        }
        hal_power_note_activity();

        uint8_t *jpg = NULL;
        size_t len = 0;
        if (hal_camera_capture_jpeg(&jpg, &len) != HAL_OK || jpg == NULL) {
            ui_command_t cmd = {};
            cmd.kind = 1;
            snprintf(cmd.text, sizeof(cmd.text), "拍照失败，请重试");
            xQueueSend(hal_ui_command_queue(), &cmd, 0);
            continue;
        }

        if (req.want_uxga) {
            /*
             * 抓拍（UXGA）：JPEG 所有权转给网络任务，由它上传后释放。
             * **不落 TF 卡**：上传源就是内存里这份 JPEG。以前落盘的那份
             * 只是给离线队列备的副本，队列已按 2026-11-26 的决定删掉。
             */
            net_request_t nreq = {};
            nreq.op = NET_OP_SOLVE;
            nreq.hint_level = 0;
            nreq.with_voice = req.with_voice;
            snprintf(nreq.session_id, sizeof(nreq.session_id), "%s", req.session_id);
            /* 当前卡片上下文（doc/05 §5.1）：学生拍题时正在看的那张知识点卡片 */
            snprintf(nreq.pack_id, sizeof(nreq.pack_id), "%s", req.pack_id);
            snprintf(nreq.card_id, sizeof(nreq.card_id), "%s", req.card_id);
            nreq.jpg = jpg;
            nreq.jpg_len = (uint32_t)len;
            if (xQueueSend(hal_net_request_queue(), &nreq, 0) != pdTRUE) {
                Serial.printf("[%s] net queue full, jpg dropped\n", TAG);
                /* 网络队列都满了 —— 这次没送出去。照片不落盘、不入队，
                 * 用户重拍一次即可（2026-11-26 定：不做离线补传）。 */
                hal_camera_release_jpeg(jpg);
            }
        } else {
            /* 预览帧（HVGA）：不上传，直接释放 */
            hal_camera_release_jpeg(jpg);
        }
    }
}

/** 音频任务：录音分块与 TTS 流式播放 */
static void task_audio(void *arg)
{
    (void)arg;
    QueueHandle_t q = hal_audio_pcm_queue();
    for (;;) {
        /*
         * 录音进行中：I2S 的 RX 归录音用（半双工），期间**不碰播放队列** ——
         * 播放会 uninstall I2S 驱动换向，直接把正在录的这段掐断。
         */
        if (voice_capture_busy()) {
            voice_capture_audio_poll();
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        audio_msg_t msg;
        if (q == NULL || xQueueReceive(q, &msg, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        hal_power_note_activity();
        switch (msg.op) {
        case 1: /* 播放 PCM 分块 */
            hal_audio_write_pcm(msg.samples, msg.len);
            break;
        case 2: /* 开始录音 */
            /* 真正的开录动作在 voice_capture_audio_poll() 里（它管上下文与缓冲）；
             * 这里只负责把音频任务叫醒。 */
            voice_capture_audio_poll();
            break;
        case 3: /* 结束录音 */
            hal_audio_stop_record();
            break;
        case 4: /* 播放 WAV 文件 */
            {
                /*
                 * F4-5：出声前先核对语音代次 ——
                 * 用户在这期间已经抢占语音（长按录音 / 发起新提问）的话，
                 * 这一段就作废了：不出声，也**不算失败**（不报错、不重试）。
                 *
                 * 半双工铁律：录音优先，播报让位（doc/02 §3.3）。
                 */
                bool superseded = (msg.voice_gen != 0 && hal_voice_gen_get() != msg.voice_gen);
                /* 出声期间若用户抢占，播报立刻让位（守卫在播放循环里观察） */
                hal_audio_set_voice_gen_guard(msg.voice_gen);
                hal_status_t st = superseded ? HAL_OK : hal_audio_play_wav_file(msg.path);
                /*
                 * 播完回报 UI（L-2 音频通道）：UI 收到后删掉临时文件
                 *（口径 7：播完即删，TF 卡不留残留）。
                 *
                 * 回报里带上路径 —— 播的是哪个文件，UI 就删哪个。
                 */
                if (msg.report_done) {
                    ui_command_t done = {};
                    done.kind = UI_CMD_KIND_AUDIO_DONE;
                    /*
                     * biz_code：0 = 播完；负值 = 播放失败。
                     * F4-5：**被用户抢占**（让位 / 作废）单列一个正数码 ——
                     * 那不是失败，UI 不该给「请稍后重试」这种提示。
                     */
                    done.biz_code = (superseded || hal_audio_play_aborted())
                                        ? UI_CMD_AUDIO_ABORTED_BY_USER
                                        : ((st == HAL_OK) ? 0 : (int32_t)st);
                    done.voice_gen = msg.voice_gen;
                    snprintf(done.text, sizeof(done.text), "%s", msg.path);
                    xQueueSend(hal_ui_command_queue(), &done, 0);
                }
            }
            break;
        case 5: /* 设备端合成提示音（不阻塞 UI 任务：UI 只投递，音频任务出声） */
            hal_audio_play_tone(msg.freq_hz, msg.duration_ms);
            break;
        default:
            break;
        }
    }
}

/**
 * 读一次 TF 卡档案并投给网络任务。
 *
 * TF 卡由本任务独占串行化访问（doc/02 §4.2），**net 任务不得直接扫盘**；
 * 因此档案的读取与解析都在这里做，net 层只收 `edu_stage` / `enrollment_year` /
 * 剩余配额三个值，之后组装明文时自动注入（doc/05 §5.1）。
 */
static void storage_publish_profile(void)
{
    char buf[512];
    uint32_t len = 0;
    if (hal_storage_read_text("/config/profile.json", buf, (uint32_t)sizeof(buf), &len) != HAL_OK ||
        len == 0) {
        return;
    }
    nr_profile_doc_t doc;
    if (nr_parse_profile(buf, (size_t)len, &doc) != 0) {
        Serial.printf("[%s] profile.json 解析失败\n", TAG);
        return;
    }
    int remaining = doc.daily_quota - doc.quota_used_count;
    if (remaining < 0) {
        remaining = 0;
    }
    net_request_t req;
    memset(&req, 0, sizeof(req));
    req.op = NET_OP_PROFILE;
    snprintf(req.edu_stage, sizeof(req.edu_stage), "%s", doc.edu_stage);
    req.enrollment_year = doc.enrollment_year;
    req.remaining_quota = remaining;
    if (xQueueSend(hal_net_request_queue(), &req, 0) != pdTRUE) {
        Serial.printf("[%s] profile 投递失败（网络队列满）\n", TAG);
        return;
    }
    Serial.printf("[%s] profile 已投递：%s %d 剩余 %d\n", TAG, doc.edu_stage,
                  doc.enrollment_year, remaining);
}

/**
 * 列目录回调（跑在存储任务里，所以能直接调 hal_storage_get_file_size）。
 * 每个文件名一行，'\n' 分隔；超出缓冲就停。
 */
static void storage_list_cb(const char *name, void *ctx)
{
    storage_io_t *io = (storage_io_t *)ctx;
    if (io == NULL || io->list_buf == NULL || name == NULL) {
        return;
    }
    size_t n = strlen(name);
    if (io->out_len + n + 2u > io->list_cap) {
        return;
    }
    memcpy(io->list_buf + io->out_len, name, n);
    io->out_len += (uint32_t)n;
    io->list_buf[io->out_len++] = '\n';
    io->list_buf[io->out_len] = '\0';
    io->list_count++;
}

/** 存储任务：TF 卡访问在此单线程串行化 */
static void task_storage(void *arg)
{
    (void)arg;
    QueueHandle_t q = hal_storage_req_queue();

    /* 开机先把档案交给网络任务 —— 之后每次联网请求都会带上学段 */
    storage_publish_profile();

    for (;;) {
        storage_req_t req;
        if (q == NULL || xQueueReceive(q, &req, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        hal_power_note_activity();
        switch (req.op) {
        case 1: /* 写文本文件（原子四步） */
            hal_storage_atomic_write_text(req.path, req.text, req.len);
            break;
        case 4: /* 写资产文件（net 任务下载好、交给本任务落盘） */
            if (req.asset != NULL) {
                hal_status_t st = hal_storage_write_binary(req.path, req.asset->data,
                                                           req.asset->len);
                req.asset->result = (int32_t)st;
                /* 只回填结果 + 给信号；**不释放** data 与作业对象 ——
                 * 它们归网络任务，网络任务醒来后自己释放。 */
                if (req.asset->done != NULL) {
                    xSemaphoreGive(req.asset->done);
                }
            }
            break;
        case 2: /* 删除文件 */
            hal_storage_delete_file(req.path);
            break;
        case 3: /* 读文本文件 */
            hal_storage_read_text(req.path, req.text, (uint32_t)sizeof(req.text), &req.len);
            break;
        case 5: /* 读文本（带应答）：UI 数据读取层用 */
            if (req.io != NULL) {
                uint32_t n = 0;
                hal_status_t st = HAL_ERR_INVALID;
                if (req.io->buf != NULL && req.io->buf_cap >= 2) {
                    st = hal_storage_read_text(req.path, (char *)req.io->buf,
                                               req.io->buf_cap, &n);
                }
                req.io->out_len = n;
                req.io->result = (int32_t)st;
            }
            break;
        case 6: /* 读区间（带应答）：分页用 */
            if (req.io != NULL) {
                uint32_t got = 0;
                hal_status_t st = HAL_ERR_INVALID;
                if (req.io->buf != NULL && req.io->buf_cap > 0) {
                    st = hal_storage_read_range(req.path, req.offset, req.io->buf,
                                                req.io->buf_cap, &got);
                }
                req.io->out_len = got;
                req.io->result = (int32_t)st;
            }
            break;
        case 7: /* 列目录（带应答）：文件名以 '\n' 分隔 */
            if (req.io != NULL) {
                hal_status_t st = hal_storage_list_files(req.path, storage_list_cb, req.io);
                req.io->result = (int32_t)st;
            }
            break;
        case 8: /* 取文件大小（带应答） */
            if (req.io != NULL) {
                uint32_t size = 0;
                hal_status_t st = hal_storage_get_file_size(req.path, &size);
                req.io->out_size = size;
                req.io->result = (int32_t)st;
            }
            break;
        case 9: /* 原子写文本（带应答） */
            if (req.io != NULL) {
                hal_status_t st = hal_storage_atomic_write_text(req.path, req.text, req.len);
                req.io->result = (int32_t)st;
            }
            break;
        case 10: /* 目录占用（带应答） */
            if (req.io != NULL) {
                uint64_t bytes = 0;
                hal_status_t st = hal_storage_get_dir_usage(req.path, &bytes);
                req.io->dir_bytes = bytes;
                req.io->result = (int32_t)st;
            }
            break;
        case 11: /* 是否挂载（带应答） */
            if (req.io != NULL) {
                req.io->mounted = hal_storage_is_mounted() ? 1u : 0u;
                req.io->result = HAL_OK;
            }
            break;
        case 12: /* 递归删目录（带应答）：删学科包目录用 */
            if (req.io != NULL) {
                hal_status_t st = hal_storage_delete_dir(req.path);
                req.io->result = (int32_t)st;
            }
            break;
        default:
            break;
        }
        /* 带应答的操作：回执信号量在结果写好之后才给（调用方 take 到即数据已就绪） */
        if (req.reply != NULL) {
            xSemaphoreGive(req.reply);
        }
    }
}

/**
 * 网络任务：端云请求的**实际执行者**（Core 0，doc/02 §4.1）。
 *
 * 职责：取请求 → 交给 net 层加签 / 加密 / 收发 / 验签 / 解密 →
 * 把解密后的业务明文经 q_ui_command（kind=2）投回 Core 1。
 * UI 层不碰协议细节，net 层也不碰 UI（doc/02 §4.1 双核铁律）。
 */
static void task_net_worker(void *arg)
{
    (void)arg;
    QueueHandle_t q = hal_net_request_queue();

    /* 先判定时钟可信度（doc/04 §1.3 熔断），再联网校时。 */
    net_clock_boot_init();
    /* 上电先联网：Wi-Fi 连接 + NTP 校时（doc/04 §1）。 */
    net_wifi_init_auto_connect();
    net_sync_ntp_time();

    /*
     * 自动登记（零码，doc/04 §1.2）：
     * 联网后如果本机还没有密钥，就自报身份向网关登记一次。
     * **设备侧零输入** —— 不弹码、不进虚拟键盘、不要求家长敲任何东西。
     * 没接上就**自动重试**（下方主循环里做），不把家长拖进登记流程。
     */
    /*
     * F4-5：语音音频下载的**挂起重试**状态（网络任务本地持有）。
     *
     * 为什么不直接在请求分支里重试：那里重试要 sleep，网络任务会被占住
     * （心跳、校时都在这个任务里）。挂起来由主循环按到期时刻再取，
     * 网络任务不空转、别的请求也能照常处理。
     */
    bool audio_pending = false;
    char audio_url[256];
    uint32_t audio_gen = 0;
    audio_retry_state_t audio_retry = { 0, 0 };

    bool paired = net_is_paired();
    uint32_t next_register_ms = 0;
    uint32_t next_clock_retry_ms = millis() + 60000;
    uint32_t next_clock_report_ms = millis() + 5000;

    ui_command_t st = {};
    st.kind = 5;
    st.biz_code = paired ? UI_PAIR_STATE_READY : UI_PAIR_STATE_PENDING;
    xQueueSend(hal_ui_command_queue(), &st, 0);

    for (;;) {
        /*
         * F4-5：语音音频下载（挂起重试状态机）。
         *
         * 三个出口：
         *   1. 下载成功 → 交给音频任务播（用户已抢占语音则作废，不播不报错）；
         *   2. 网络层失败 → 还有额度就等 1s / 2s 再试（状态行维持「正在获取语音」）；
         *   3. 额度用尽 → 才报「语音获取失败，请稍后重试」。
         *
         * 「被用户操作打断」单独一类：用户长按录音抢占了语音通道，这一段语音
         * 就作废了 —— 那不是失败，不报错、不重试（半双工：录音优先）。
         */
        if (audio_pending && audio_retry_due(&audio_retry, millis())) {
            /* 下载之前先问一句：用户是不是已经转去做别的事了？ */
            if (hal_voice_gen_get() != audio_gen) {
                audio_pending = false;
                hal_audio_delete_temp_file();
                Serial.printf("[%s] 语音已作废（用户抢占）\n", TAG);
            } else {
                /* 归属代次 = 这一份临时文件是谁的（删除时据此判断能不能删） */
                hal_audio_tmp_owner_set(audio_gen);
                audio_fetch_result_t fr = net_fetch_audio_asset(audio_url, AUDIO_TMP_PATH);
                if (fr == AUDIO_FETCH_OK) {
                    audio_pending = false;
                    if (hal_voice_gen_get() != audio_gen) {
                        /* 下载期间被抢占了 —— 这段语音过期，删掉不出声 */
                        hal_audio_delete_temp_file();
                        Serial.printf("[%s] 语音下载完成但已过期，丢弃\n", TAG);
                    } else if (hal_audio_request_play_wav(AUDIO_TMP_PATH, audio_gen) != HAL_OK) {
                        /* 音频队列满：这次没播出去，文件留着也没用 —— 删掉 */
                        hal_audio_delete_temp_file();
                        Serial.printf("[%s] 音频队列满，语音未播\n", TAG);
                        ui_command_t vst = {};
                        vst.kind = UI_CMD_KIND_AUDIO_STATE;
                        vst.biz_code = UI_VOICE_STATE_FAILED;
                        vst.voice_gen = audio_gen;
                        xQueueSend(hal_ui_command_queue(), &vst, 0);
                    } else {
                        /* 下载完成、已投给音频任务 —— 状态切到「正在播报」 */
                        ui_command_t vst = {};
                        vst.kind = UI_CMD_KIND_AUDIO_STATE;
                        vst.biz_code = UI_VOICE_STATE_PLAYING;
                        vst.voice_gen = audio_gen;
                        xQueueSend(hal_ui_command_queue(), &vst, 0);
                    }
                } else if (audio_retry_on_failure(&audio_retry, fr, millis())) {
                    /* 还有额度 → 等 1s / 2s 再试；状态行维持「正在获取语音」，不报错 */
                    Serial.printf("[%s] 语音下载失败，第 %d 次尝试后重试\n",
                                 TAG, audio_retry.attempts_done);
                } else {
                    /* 额度用尽 → 这次是真的取不回来了，报错（口径 7） */
                    audio_pending = false;
                    hal_audio_delete_temp_file();
                    Serial.printf("[%s] 语音下载失败，重试用尽\n", TAG);
                    ui_command_t vst = {};
                    vst.kind = UI_CMD_KIND_AUDIO_STATE;
                    vst.biz_code = UI_VOICE_STATE_FAILED;
                    vst.voice_gen = audio_gen;
                    xQueueSend(hal_ui_command_queue(), &vst, 0);
                }
            }
        }

        /* 显式清零：xQueueReceive 只有在返回 pdTRUE 时才写 req，
         * 留着未初始化的内容会让 -Wmaybe-uninitialized 在 -O 下报错。 */
        /* 时钟熔断态：队列空闲时重试 NTP 校时（doc/04 §1.3 熔断解除条件）——
         * 只在无待处理请求时做，避免拖慢正在跑的业务请求。 */
        if (net_clock_is_unverified() && q != NULL && uxQueueMessagesWaiting(q) == 0 &&
            (int32_t)(millis() - next_clock_retry_ms) >= 0) {
            next_clock_retry_ms = millis() + 60000;
            net_clock_retry_sync(5000);
        }
        /* 整点低磨损检查点（doc/04 §1.3）—— 到点才写一次 NVS。 */
        net_clock_checkpoint_if_due();

        /* 校时上报（doc/05 §5.3）：NTP 校时后把本地墙钟补报服务端。
         * 只在队列空闲时做 —— 不跟业务请求抢 Core 0 的网络时间；
         * 失败不重试到死，60 秒后再来一轮。 */
        if ((q == NULL || uxQueueMessagesWaiting(q) == 0) &&
            (int32_t)(millis() - next_clock_report_ms) >= 0) {
            next_clock_report_ms = millis() + 60000;
            net_clock_report_pending();
        }

        net_request_t req = {};
        bool got = (q != NULL) && (xQueueReceive(q, &req, pdMS_TO_TICKS(100)) == pdTRUE);

        /* Wi-Fi 服务（Core 0 的活，doc/02 §4.1）：
         *   - 扫描请求 → 真正扫一次，把结果收进缓存；
         *   - 连接请求 → 发起连接（非阻塞）并推进连接状态。
         * UI 核只提交请求、读状态，这三行是唯一的执行点。 */
        /* 关机请求（Core 0 执行）：关射频，不删 NVS 里存的 SSID/密码。 */
        net_wifi_service_shutdown();

        net_wifi_service_connect();
        net_wifi_connect_poll();
        net_wifi_service_scan();

        /* 顶栏用的设备状态快照（Wi-Fi 态 / 电量）—— 在网络任务里采集，
         * UI 核只读副本（电量走 I2C，与摄像头共用总线，不能在 UI 核读）。 */
        net_poll_device_status();

        if (got) {
            hal_power_note_activity();

            if (req.op == NET_OP_CARDS) {
                /*
                 * 学科卡片包：解密 + 解析在**网络任务**里做（设备密钥只在 NVS，
                 * UI 层不碰密钥）。解完经 kind=6 投回 Core 1 渲染。
                 */
                /* 卡片集约 148KB（128 张 × 1192 字节）—— **优先放 PSRAM**，
                 * 内部 RAM 只做回落（板子是 8MB OPI PSRAM，见 platformio.ini
                 * 的 board_build.arduino.memory_type = qio_opi）。
                 * 注意 heap_caps_malloc 分配的块用 free() 释放是安全的
                 * （IDF 的 free 认得 heap_caps 的块头）。 */
                card_pack_t *pack = (card_pack_t *)heap_caps_malloc(
                    sizeof(card_pack_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (pack == NULL) {
                    pack = (card_pack_t *)malloc(sizeof(card_pack_t));
                }
                int rc = (pack != NULL) ? net_cards_load(req.pack_id, pack) : CARDS_ERR_IO;
                ui_command_t ccmd = {};
                ccmd.kind = 6;              /* 卡片数据 */
                ccmd.biz_code = rc;
                ccmd.payload = (char *)pack; /* 所有权转移给 UI */
                ccmd.payload_len = (pack != NULL) ? (uint32_t)sizeof(card_pack_t) : 0;
                xQueueSend(hal_ui_command_queue(), &ccmd, 0);
                continue;
            }

            if (req.op == NET_OP_OTA_CHECK) {
                /*
                 * 固件升级（doc/04 固件升级章节）：整个流程在**网络任务**里跑 ——
                 * 查更新、下载、校验、写备用分区都在这一处完成。
                 * UI 只读状态（ota_get_status），不碰网络、也不碰密钥。
                 */
                ota_start();
                continue;
            }

            if (req.op == NET_OP_AUDIO) {
                /*
                 * 语音音频通道（L-2）+ F4-5 自动重试：
                 * 这里只**挂起**这次下载（URL + 语音代次 + 重试计数），
                 * 真正的下载在主循环里按到期时刻做 —— 网络任务不 sleep，
                 * 心跳 / 校时 / 其它请求照常处理。
                 */
                snprintf(audio_url, sizeof(audio_url), "%s", req.audio_url);
                audio_gen = req.voice_gen;
                audio_pending = true;
                audio_retry_start(&audio_retry, millis());
                continue;
            }

            char *resp = NULL;
            int biz = net_dispatch(&req, &resp);

            /* JPEG 所有权随请求转移过来 —— 用完必须在这里释放 */
            if (req.jpg != NULL) {
                hal_camera_release_jpeg(req.jpg);
            }

            /* PCM 同理：录音模块把缓冲所有权交给请求，用完必须释放（否则 PSRAM 泄漏）。 */
            if (req.op == NET_OP_VOICE && req.pcm != NULL) {
                voice_capture_free_pcm(req.pcm);
            }

            ui_command_t cmd = {};
            cmd.kind = 2;
            cmd.biz_code = biz;
            cmd.payload = resp;              /* 所有权转移给 Core 1 */
            cmd.payload_len = resp ? (uint32_t)strlen(resp) : 0;
            xQueueSend(hal_ui_command_queue(), &cmd, 0);

            /* 自动登记可能已经成功 —— 刷新本地标志，
               免得主循环又去重复登记（网关幂等，但没必要白跑一趟）。 */
            if (!paired) {
                paired = net_is_paired();
            }
        }

        /*
         * 自动登记重试：没接上就每隔 15 秒再试一次，直到成功。
         * 放在主循环里（而不是阻塞在上电那一处），是为了**不占住请求队列** ——
         * 等待期间照样能处理拍照/语音等业务请求。
         */
        if (!paired) {
            uint32_t now = millis();
            if ((int32_t)(now - next_register_ms) >= 0) {
                if (net_auto_register()) {
                    paired = true;
                    st.biz_code = UI_PAIR_STATE_READY;
                } else {
                    st.biz_code = UI_PAIR_STATE_FAILED;
                    next_register_ms = now + 15000;
                }
                xQueueSend(hal_ui_command_queue(), &st, 0);
            }
        }
    }
}

/* ================= 启动 ================= */

void abbot_tasks_start(void)
{
    /* 栈放内部 SRAM（doc/02 §2.2）；大缓冲走 PSRAM */
    xTaskCreatePinnedToCore(task_joystick, "t_joystick", 3072, NULL, 2, NULL, 1);
    xTaskCreatePinnedToCore(task_ui_fsm, "t_ui_fsm", 4096, NULL, 1, NULL, 1);
    xTaskCreatePinnedToCore(task_camera, "t_camera", 6144, NULL, 3, NULL, 0);
    xTaskCreatePinnedToCore(task_audio, "t_audio", 4096, NULL, 3, NULL, 0);
    xTaskCreatePinnedToCore(task_storage, "t_storage", 4096, NULL, 3, NULL, 0);
    xTaskCreatePinnedToCore(task_net_worker, "t_net", 4096, NULL, 3, NULL, 0);
    Serial.printf("[%s] tasks started (core1: joystick+ui, core0: camera+audio+storage+net)\n", TAG);
}
