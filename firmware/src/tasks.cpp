/**
 * tasks.cpp —— FreeRTOS 双核任务骨架
 *
 * 契约: abbot/doc/02 §4.1（双核硬划分）/ §4.2（跨核队列规范）
 *
 * Core 1（界面核）
 *   task_joystick   —— 50Hz 摇杆采样（方向/短按/长按归类，doc/02 §3.4）
 *   task_ui_fsm     —— 事件分发与页面路由骨架
 * Core 0（IO 核）
 *   task_camera     —— 取景预览 / AF 对焦 / UXGA 抓拍
 *   task_audio      —— I2S 半双工录音与 TTS 流式播放
 *   task_storage    —— TF 卡读写（单线程串行化，不加锁）
 *   task_net_worker —— 网络请求投递与端云加密收发
 *
 * 铁律（doc/02 §4.1）：
 * - Core 1 任务严禁执行阻塞式网络或 TF 卡 IO
 * - Core 0 产出的结果一律经队列投递回 Core 1，严禁 Core 0 直接调 LVGL
 * - 任务栈分配在内部 SRAM，大块缓冲走 PSRAM
 */
#include <esp_system.h>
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
#include "ding_audio.h"
#include "hal_shared.h"
#include "net_req.h"
#include "ota_client.h"
#include "preview_pool.h"
#include "lvgl.h"
#include "ui_display_port.h"
#include "ui_error.h"
#include "ui_pages.h"
#include "ui_router.h"
#include "ui_storage_state.h"
#include "ui_storage_space.h"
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
                 * 语音播完了（流式播报，边下边播）：不落盘，没有临时文件要删。
                 * （旧链路「整段 WAV 落盘再播」已经退役 —— 删文件的活随之取消。）
                 */
                if (cmd.biz_code == 0 || cmd.biz_code == UI_CMD_AUDIO_ABORTED_BY_USER) {
                    if (cmd.voice_gen == 0 || cmd.voice_gen == hal_voice_gen_get()) {
                        ui_router_set_voice_status(UI_VOICE_STATE_NONE);
                    }
                } else {
                    ui_router_set_voice_status(UI_VOICE_STATE_FAILED);
                }
            } else if (cmd.kind == UI_CMD_KIND_AUDIO_STATE) {
                if (cmd.voice_gen == 0 || cmd.voice_gen == hal_voice_gen_get()) {
                    ui_router_set_voice_status((int)cmd.biz_code);
                }
            }
        }

        lv_tick_inc(5);
        lv_timer_handler();
        /* 若刚才有重绘请求，lv_timer_handler 已把整屏刷完 -> 通知等待方。 */
        hal_display_note_redraw_if_requested();
        /* 休眠唤醒：面板被重新初始化、GRAM 变白，而 LVGL 认为画面没变。
         * 这里补一次整屏 invalidate，让下一帧把界面重新画满。 */
        if (hal_display_take_redraw_request()) {
            lv_obj_invalidate(lv_scr_act());
        }
        /* 番茄钟等需要持续推进的界面状态（毫秒计数） */
        ui_router_tick();
        /* 升级自检心跳（doc/04）：界面核每转一圈打一个点。
           升级后的健康自检要看到心跳数 >= 50 才肯确认新版本。 */
        ota_selfcheck_heartbeat();
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(5));
    }
}

/* ================= Core 0：IO 核 ================= */

/** 拍照任务：AF 对焦 → UXGA 抓拍 → 队列投回网络任务 */
static void task_camera(void *arg)
{
    (void)arg;
    QueueHandle_t q = hal_photo_request_queue();
    static bool s_preview_on = false;
    /*
     * 2026-12-13 摄像头发热修正：
     *
     * 原来的循环问题：开了预览就每 20ms 转一圈，每圈都 esp_camera_fb_get()。
     * 传感器停在 HVGA RGB565（约 307KB/帧），XCLK 12MHz 下能跑 30~50fps，
     * 于是**只要在拍题页，摄像头就 50fps 满速出流，永不降速** —— 摸上去烫手。
     * 而且 fb_count=1，每圈拿到的几乎都是同一帧，白白让传感器满负荷工作。
     *
     * 现在：预览只跑约 12fps（80ms 一帧）。人眼看取景完全感觉不到顿，
     * 功耗却能降一大截。帧间用 vTaskDelay 真正让出 CPU，不再空转。
     */
    preview_pool_init(); /* F4-1：取景预览帧池（双缓冲 + 队列） */
    uint32_t last_preview_ms = 0;
    uint32_t idle_since_ms = 0;   /* 离开拍照页的时刻；0 = 当前就在页面里 */
    bool camera_powered = false;  /* 驱动到底开着没（开机不再 init） */
    for (;;) {
        /* ① 取景预览（F4-1）：按 12fps 限速抽帧。
           预览开关在 UI 核那边（进/出拍题页），格式切换在这里做。 */
        bool want_preview = preview_pool_is_active();
        if (want_preview != s_preview_on) {
            s_preview_on = want_preview;
            if (s_preview_on) {
                /*
                 * 进拍照页才开摄像头（2026-12-13 发热修正）：
                 * 开机不再 init，所以这里得先把驱动拉起来。
                 * 首次进入约 2~3 秒（初始化 + AF 固件装载）；
                 * 如果在延时关窗内再次进来，驱动还没关，直接复用。
                 */
                idle_since_ms = 0;
                Serial.printf("[%s] preview ON -> camera init\n", TAG);
                if (hal_camera_init() != HAL_OK) {
                    Serial.printf("[%s] camera init on demand failed\n", TAG);
                    /* 屏幕上也要说一声。SCCB 没接/接错时画面就是一块黑的，
                     * 只有串口有线索等于让人对着黑屏猜。 */
                    {
                        ui_command_t cmd = {};
                        cmd.kind = 1;
                        snprintf(cmd.text, sizeof(cmd.text), "%s", ui_error_text(ERR_HW_INIT_FAIL));
                        xQueueSend(hal_ui_command_queue(), &cmd, 0);
                    }
                    s_preview_on = false;
                    preview_pool_set_active(false);
                } else {
                    camera_powered = true;
                    Serial.printf("[%s] camera init OK, preview start\n", TAG);
                    hal_camera_preview_start();
                    last_preview_ms = 0; /* 进入页面立刻出第一帧 */
                }
            } else {
                /*
                 * 退出拍照页 → **立刻**关掉摄像头（停 XCLK，传感器退待机）。
                 *
                 * 之前是“延时 8 秒才 deinit”：用户退出来后传感器还在出流，
                 * 摸上去一直发热，8 秒窗口里也从来没见日志出现 deinit。
                 * 发热的根子是“退出后传感器一直上电”，所以这里不再延时。
                 * 代价：下次进拍照页要重新 init（约 2~3 秒），页面会显示初始化中。
                 */
                hal_camera_preview_stop();
                if (camera_powered) {
                    hal_camera_deinit();
                    camera_powered = false;
                }
                idle_since_ms = 0;
            }
        }

        /* 离开拍照页后相机已在退出瞬间 deinit；这里只兜底：
         * 若还有别的路径没走到（camera_powered 仍为真且不在预览），
         * 下一圈循环立刻关掉，不再等静置时间。 */
        if (!s_preview_on && camera_powered) {
            hal_camera_deinit();
            camera_powered = false;
            idle_since_ms = 0;
        }
        if (s_preview_on) {
            uint32_t now = millis();
            if ((uint32_t)(now - last_preview_ms) >= UI_PREVIEW_INTERVAL_MS) {
                last_preview_ms = now;
                uint8_t idx = 0;
                /* 没空缓冲就跳过这帧（取景宁可丢帧也别堆延迟） */
                if (preview_pool_acquire(&idx)) {
                    uint8_t *dst = preview_pool_pixels(idx);
                    static uint32_t grab_cnt = 0;
                    static uint32_t grab_last_ms = 0;
                    const uint32_t grab_t0 = millis();
                    if (dst != NULL && hal_camera_preview_grab(dst, PREVIEW_BYTES) == HAL_OK) {
                        preview_pool_commit(idx);
                        grab_cnt++;
                        if (grab_cnt <= 3 || (grab_cnt % 60u) == 0u) {
                            /* 诊断（2026-12-16）：grab 耗时 + 帧间隔 —— 判断「画面慢」是取帧慢还是渲染慢 */
                            Serial.printf("[%s] preview frame #%u committed (idx=%u) grab=%ums interval=%ums\n",
                                          TAG, (unsigned)grab_cnt, (unsigned)idx,
                                          (unsigned)(millis() - grab_t0),
                                          grab_last_ms ? (unsigned)(millis() - grab_last_ms) : 0u);
                            grab_last_ms = millis();
                        }
                    } else {
                        preview_pool_give_back(idx);
                        static uint32_t fail_cnt = 0;
                        fail_cnt++;
                        if (fail_cnt <= 3 || (fail_cnt % 60u) == 0u) {
                            Serial.printf("[%s] preview grab FAILED #%u\n", TAG,
                                          (unsigned)fail_cnt);
                        }
                    }
                } else {
                    static uint32_t full_cnt = 0;
                    full_cnt++;
                    if (full_cnt <= 3 || (full_cnt % 60u) == 0u) {
                        Serial.printf("[%s] preview pool empty (no free buffer) #%u\n", TAG,
                                      (unsigned)full_cnt);
                    }
                }
            }
        }

        /* ② 抓拍请求：预览期间最多等 20ms（及时响应拍照）。
           没开预览时等到有请求为止 —— 摄像头不取帧、CPU 也不空转。 */
        photo_request_t req;
        /* ⚠️ 这里不能用 portMAX_DELAY：没预览时任务会一直卡在队列上，
         * 用户进拍照页（UI 核只置 preview_pool active 标志）它收不到通知 →
         * 永远看不到「preview ON」→ 摄像头永远不初始化 → 黑屏没取景框。
         * 改成有限等待，让循环自己能醒过来查预览开关。 */
        TickType_t wait = s_preview_on ? pdMS_TO_TICKS(20) : pdMS_TO_TICKS(50);
        if (q == NULL || xQueueReceive(q, &req, wait) != pdTRUE) {
            continue;
        }
        hal_power_note_activity();

        /*
         * 抓拍前保证驱动在跑 —— 开机不再 init，如果用户直接按快门
         * （没经过预览）或预览刚被关掉，这里得先把摄像头拉起来。
         */
        if (hal_camera_init() != HAL_OK) {
            ui_command_t cmd = {};
            cmd.kind = 1;
            snprintf(cmd.text, sizeof(cmd.text), "%s", ui_error_text(ERR_HW_INIT_FAIL));
            xQueueSend(hal_ui_command_queue(), &cmd, 0);
            continue;
        }
        camera_powered = true;
        /* 抓拍开始 → 取消待机倒计时，抓完重新计。 */
        idle_since_ms = s_preview_on ? 0 : millis();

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
             * **不落 TF 卡**：上传源就是内存里这份 JPEG。
             */
            net_request_t nreq = {};
            nreq.op = req.identify ? NET_OP_IDENTIFY : NET_OP_SOLVE;
            nreq.hint_level = 0;
            snprintf(nreq.session_id, sizeof(nreq.session_id), "%s", req.session_id);
            snprintf(nreq.pack_id, sizeof(nreq.pack_id), "%s", req.pack_id);
            snprintf(nreq.card_id, sizeof(nreq.card_id), "%s", req.card_id);
            nreq.jpg = jpg;
            nreq.jpg_len = (uint32_t)len;
            if (xQueueSend(hal_net_request_queue(), &nreq, 0) != pdTRUE) {
                Serial.printf("[%s] net queue full, jpg dropped\n", TAG);
                hal_camera_release_jpeg(jpg);
            }
        } else {
            /* 预览帧（HVGA）：不上传，直接释放 */
            hal_camera_release_jpeg(jpg);
        }
    }
}

/** 音频任务：录音分块与 TTS 播放 */
/* 流式播报状态（边下边播）：op=7 置位、op=8 收口，期间 op=1 的 PCM 直接送功放。 */
static bool s_audio_stream_active = false;
static uint32_t s_audio_stream_gen = 0;

static void task_audio(void *arg)
{
    (void)arg;
    QueueHandle_t q = hal_audio_pcm_queue();
    bool busy_waiting = false;
    uint32_t busy_since = 0;
    for (;;) {
        /*
         * 录音进行中：I2S 的 RX 归录音用（半双工），期间**不碰播放队列** ——
         * 播放会 uninstall I2S 驱动换向，直接把正在录的这段掐断。
         */
        if (voice_capture_busy()) {
            /* 看门狗：状态卡在非 idle 时，音频任务会永远停在这个分支，
             * 播放队列永远不消费（番茄钟到点的提示音会一直压在队列里）。
             * 正常录音最长 30 秒自动收尾：超过 35 秒定性恢复 → 强制取消。 */
            if (!busy_waiting) {
                busy_waiting = true;
                busy_since = (uint32_t)millis();
            } else if ((uint32_t)millis() - busy_since > VOICE_MAX_MS + 5000u) {
                Serial.printf("[%s] voice_capture busy > %ums, force cancel\n", TAG,
                              (unsigned)(VOICE_MAX_MS + 5000u));
                voice_capture_cancel();
                busy_waiting = false;
            }
            voice_capture_audio_poll();
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        busy_waiting = false;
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
            voice_capture_audio_poll();
            break;
        case 3: /* 结束录音 */
            hal_audio_stop_record();
            break;
        case 7: /* 流式播报开始（边下边播） */
            {
                bool superseded = (msg.voice_gen != 0 && hal_voice_gen_get() != msg.voice_gen);
                hal_audio_set_voice_gen_guard(msg.voice_gen);
                if (!superseded) {
                    /* 记一个「流式」状态：后续 op=1 直接送进功放，
                     * 最后一次 op=8 才收口并回报 UI。 */
                    s_audio_stream_active = true;
                    s_audio_stream_gen = msg.voice_gen;
                }
            }
            break;
        case 8: /* 流式播报结束 */
            {
                bool superseded = (msg.voice_gen != 0 && hal_voice_gen_get() != msg.voice_gen);
                if (s_audio_stream_active) {
                    s_audio_stream_active = false;
                    hal_audio_end_pcm_stream(s_audio_stream_gen);
                }
                if (msg.report_done) {
                    ui_command_t done = {};
                    done.kind = UI_CMD_KIND_AUDIO_DONE;
                    done.biz_code = (superseded || hal_audio_play_aborted())
                                        ? UI_CMD_AUDIO_ABORTED_BY_USER
                                        : 0;
                    done.voice_gen = msg.voice_gen;
                    xQueueSend(hal_ui_command_queue(), &done, 0);
                }
            }
            break;
        case 4: /* 播放 WAV 文件 */
            {
                bool superseded = (msg.voice_gen != 0 && hal_voice_gen_get() != msg.voice_gen);
                hal_audio_set_voice_gen_guard(msg.voice_gen);
                hal_status_t st = superseded ? HAL_OK : hal_audio_play_wav_file(msg.path);
                if (msg.report_done) {
                    ui_command_t done = {};
                    done.kind = UI_CMD_KIND_AUDIO_DONE;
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
        case 6: /* 内嵌提示音（倒计时结束的 ding，离线可用） */
        {
            hal_status_t dst = hal_audio_play_wav_mem(kDingWav, kDingWavLen);
            if (dst != HAL_OK) {
                Serial.printf("[%s] ding play failed: %d\n", TAG, (int)dst);
            }
        }
            break;
        default:
            break;
        }
    }
}

/**
 * 读一次 TF 卡档案并投给网络任务。
 */
static void storage_publish_profile(void)
{
    /* 这两个缓冲挪到静态区：调用方栈本来就紧（见 task_storage 的栈大小说明），
     * 而本函数只在 task_storage 启动时调用一次，静态区没有并发问题。 */
    static char buf[512];
    uint32_t len = 0;
    if (hal_storage_read_text("/config/profile.json", buf, (uint32_t)sizeof(buf), &len) != HAL_OK ||
        len == 0) {
        /*
         * 2026-12-13 黑屏复盘：这里原来只 return。读盘失败（典型是内部 RAM
         * 碎片化导致 FatFs 缓冲落 PSRAM、SDMMC DMA 返回 257）时，开机流程
         * 悄无声息地走掉，屏幕上**一个字都没有** —— 用户看到的就是黑屏。
         *
         * ui_error.cpp 里早就有 ERR_NO_TF_CARD / ERR_HW_INIT_FAIL 的兑底文案，
         * 但**没有任何调用点**（全仓 grep 为空）。这里补上。
         *
         * 卡 本身挂上了却读不出文件 → 说明不是没插卡，而是媒介/内存故障，
         * 用 ERR_HW_INIT_FAIL（全屏提示 + 请检查排线后重启），比
         * ERR_NO_TF_CARD（让用户拔插卡）更贴近真实情况。
         */
        ui_command_t cmd = {};
        cmd.kind = 1;
        snprintf(cmd.text, sizeof(cmd.text), "%s",
                 ui_error_text(hal_storage_is_mounted() ? ERR_HW_INIT_FAIL : ERR_NO_TF_CARD));
        xQueueSend(hal_ui_command_queue(), &cmd, 0);
        Serial.printf("[%s] profile 读失败，已投递错误提示到 UI\n", TAG);
        return;
    }
    static nr_profile_doc_t doc;
    if (nr_parse_profile(buf, (size_t)len, &doc) != 0) {
        Serial.printf("[%s] profile.json 解析失败\n", TAG);
        return;
    }
    int remaining = doc.daily_quota - doc.quota_used_count;
    if (remaining < 0) {
        remaining = 0;
    }
    static net_request_t req;
    memset(&req, 0, sizeof(req));
    req.op = NET_OP_PROFILE;
    snprintf(req.edu_stage, sizeof(req.edu_stage), "%s", doc.edu_stage);
    req.enrollment_year = doc.enrollment_year;
    req.remaining_quota = remaining;
    if (xQueueSend(hal_net_request_queue(), &req, 0) != pdTRUE) {
        Serial.printf("[%s] profile 投递失败（网络队列满）\n", TAG);
        return;
    }
}

/**
 * 列目录回调（跑在存储任务里，所以能直接调 hal_storage_get_file_size）。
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
        /* storage_req_t 内嵌 text[1024]，整份按值放栈上是 ~1.1KB —— 挪到静态区。 */
        static storage_req_t req;
        if (q == NULL || xQueueReceive(q, &req, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        hal_power_note_activity();
        /* 应答缓冲的生命周期护栏（storage_io.h）：
         *   调用方可能已经超时放弃（gen 变了）→ 这次回写会踩它已失效的内存
         *   （io 可能是调用方的栈帧）→ 比对不符就**不回写**。 */
        bool reply_alive = true;
        if (req.gen_ptr != NULL && req.gen != *req.gen_ptr) {
            reply_alive = false;
        }
        if (reply_alive && req.writing != NULL) {
            *req.writing = true;
        }
        switch (req.op) {
        case 1: /* 写文本文件（原子四步） */
            hal_storage_atomic_write_text(req.path, req.text, req.len);
            break;
        case 4: /* 写资产文件（net 任务下载好、交给本任务落盘） */
            if (req.asset != NULL) {
                /* 调用方超时放弃（它已经等不到回执）→ **不要再碰这份作业**：
                 * 它的 data/result/done 可能已经被释放（往已删除的信号量 give
                 * = FreeRTOS 断言；用已释放的 data 写盘 = 把垃圾写进 TF 卡）。
                 * 这份作业由**存储任务**在这里负责回收。 */
                if (req.asset->abandoned) {
                    if (req.asset->data != NULL) {
                        heap_caps_free(req.asset->data);
                    }
                    if (req.asset->done != NULL) {
                        vSemaphoreDelete(req.asset->done);
                    }
                    free(req.asset);
                    break;
                }
                hal_status_t st = hal_storage_write_binary(req.path, req.asset->data,
                                                           req.asset->len);
                req.asset->result = (int32_t)st;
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
            if (reply_alive && req.io != NULL) {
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
            if (reply_alive && req.io != NULL) {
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
            if (reply_alive && req.io != NULL) {
                hal_status_t st = hal_storage_list_files(req.path, storage_list_cb, req.io);
                req.io->result = (int32_t)st;
            }
            break;
        case 8: /* 取文件大小（带应答） */
            if (reply_alive && req.io != NULL) {
                uint32_t size = 0;
                hal_status_t st = hal_storage_get_file_size(req.path, &size);
                req.io->out_size = size;
                req.io->result = (int32_t)st;
            }
            break;
        case 9: /* 原子写文本（带应答） */
            if (reply_alive && req.io != NULL) {
                hal_status_t st = hal_storage_atomic_write_text(req.path, req.text, req.len);
                req.io->result = (int32_t)st;
            }
            break;
        case 10: /* 目录占用（带应答） */
            if (reply_alive && req.io != NULL) {
                uint64_t bytes = 0;
                hal_status_t st = hal_storage_get_dir_usage(req.path, &bytes);
                req.io->dir_bytes = bytes;
                req.io->result = (int32_t)st;
            }
            break;
        case 11: /* 是否挂载（带应答） */
            if (reply_alive && req.io != NULL) {
                req.io->mounted = hal_storage_is_mounted() ? 1u : 0u;
                req.io->result = HAL_OK;
            }
            break;
        case 12: /* 递归删目录（带应答）：删学科包目录用 */
            if (reply_alive && req.io != NULL) {
                hal_status_t st = hal_storage_delete_dir(req.path);
                req.io->result = (int32_t)st;
            }
            break;
        case 17: /* 追加写块（带应答）：net 任务流式下载大文件（如漫画 epub）用 */
            if (reply_alive && req.io != NULL) {
                hal_status_t st = hal_storage_append_chunk(req.path, req.offset,
                                                           req.io->buf, req.len);
                req.io->result = (int32_t)st;
            }
            break;
        case 13: /* 整卡格式化：卸载 + 带 format 标志重挂（可同步可异步） */
        {
            /* 异步投递（req.reply == NULL）时结果写进跨核状态，UI 轮询取。 */
            uint32_t t0 = (uint32_t)millis();
            hal_status_t st = hal_storage_format_card();
            if (req.reply == NULL) {
                ui_storage_state_finish(st == HAL_OK, (int32_t)st, (uint32_t)millis());
            } else if (reply_alive && req.io != NULL) {
                req.io->result = (int32_t)st;
            }
            (void)t0;
            break;
        }
        case 14: /* 清空内容（保留 /config） */
        {
            uint32_t t0 = (uint32_t)millis();
            hal_status_t st = hal_storage_clear_content();
            if (req.reply == NULL) {
                ui_storage_state_finish(st == HAL_OK, (int32_t)st, (uint32_t)millis());
            } else if (reply_alive && req.io != NULL) {
                req.io->result = (int32_t)st;
            }
            (void)t0;
            break;
        }
        case 16: /* 恢复出厂：清内容 + 重置 /config 档案 */
        {
            hal_status_t st = hal_storage_factory_reset();
            if (req.reply == NULL) {
                ui_storage_state_finish(st == HAL_OK, (int32_t)st, (uint32_t)millis());
            } else if (reply_alive && req.io != NULL) {
                req.io->result = (int32_t)st;
            }
            break;
        }
        case 15: /* 卡空间（带应答 / 异步发布） */
            if (reply_alive && req.io != NULL) {
                uint64_t total = 0;
                uint64_t used = 0;
                hal_status_t st = hal_storage_get_space(&total, &used);
                req.io->total_bytes = total;
                req.io->used_bytes = used;
                req.io->result = (int32_t)st;
            } else if (reply_alive) {
                /* **异步**读空间（UI 不等）：结果发布到跨核模块，UI 轮询取。
                 * 同步读会把 UI 线程卡住最多 1.5 秒 —— 存储卡页每 2 秒刷一次容量，
                 * 卡一忙界面就周期性僵住（学生按什么都没反应）。 */
                uint64_t total = 0;
                uint64_t used = 0;
                hal_status_t st = hal_storage_get_space(&total, &used);
                if (st == HAL_OK) {
                    ui_storage_space_publish(total, used);
                }
            }
            break;
        default:
            break;
        }
        if (req.reply != NULL) {
            /* 代号不符 = 调用方已经放弃这次请求（超时返回了）→ **不要 give**：
             * 那次 give 会让下一次调用立刻拿到一个陈旧回执。 */
            if (reply_alive) {
                xSemaphoreGive(req.reply);
            }
        }
        if (req.writing != NULL) {
            *req.writing = false;
        }
    }
}

/**
 * 网络任务：端云请求的**实际执行者**（Core 0，doc/02 §4.1）。
 */
static void task_net_worker(void *arg)
{
    (void)arg;
    QueueHandle_t q = hal_net_request_queue();

    net_clock_boot_init();
    net_wifi_init_auto_connect();
    net_sync_ntp_time();

    bool audio_pending = false;
    char audio_url[256];
    /* 多段播报：后面几段的 URL 列表（空格分隔）+ 读取位置。
     * ⚠ 必须 static：t_net 栈只有 12KB，1.0.63 放栈上把它顶爆了
     * （OTA 时 Stack canary 触发重启）。 */
    static char audio_rest[1200];
    static size_t audio_rest_off = 0;
    /* 断点续传用：这段音频已经播掉了多少字节（文件偏移）。
     * 0 = 整段从头下；>0 = 从这个偏移接着下（1.0.69）。 */
    static uint32_t audio_resume_off = 0;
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
        if (audio_pending && audio_retry_due(&audio_retry, millis())) {
            if (hal_voice_gen_get() != audio_gen) {
                audio_pending = false;
                Serial.printf("[%s] 语音已作废（用户抢占）\n", TAG);
            } else {
                /* 多段播报：从 audio_rest 取下一段 URL（audio_url 空时）。 */
                if (audio_url[0] == '\0') {
                    while (audio_rest[audio_rest_off] == ' ') {
                        audio_rest_off++;
                    }
                    size_t n = 0;
                    while (audio_rest[audio_rest_off + n] != '\0' &&
                           audio_rest[audio_rest_off + n] != ' ' &&
                           n + 1 < sizeof(audio_url)) {
                        audio_url[n] = audio_rest[audio_rest_off + n];
                        n++;
                    }
                    audio_url[n] = '\0';
                    audio_rest_off += n;
                }
                bool has_next = false;
                {
                    size_t k = audio_rest_off;
                    while (audio_rest[k] == ' ') {
                        k++;
                    }
                    has_next = (audio_rest[k] != '\0');
                }
                /* 边下边播（2026-12-16）：一段一个完整 WAV，边收边送功放；
                 * 中间段收口交给最后一段（is_last=false 时不卸 I2S）。 */
                uint32_t next_resume = 0;
                audio_fetch_result_t fr = net_stream_audio_to_speaker(
                    audio_url, audio_gen, !has_next, audio_resume_off, &next_resume);
                if (fr == AUDIO_FETCH_OK) {
                    audio_resume_off = 0;
                    if (has_next) {
                        audio_url[0] = '\0';
                        audio_retry_start(&audio_retry, millis());
                        /* audio_pending 保持 true：下一轮循环立刻播下一段 */
                    } else {
                        audio_pending = false;
                    }
                } else if (fr == AUDIO_FETCH_ABORTED) {
                    audio_pending = false;
                    audio_resume_off = 0;
                } else if (audio_retry_on_failure(&audio_retry, fr, millis())) {
                    audio_pending = true;
                    /* next_resume > 0 → 这段能断点续传：下次只补尾巴，
                     * 已播出去的部分不重播（听感上就没有「断一下」）。 */
                    audio_resume_off = next_resume;
                    if (next_resume > 0) {
                        /* 续传只是补一小截，别再等 1~2 秒 */
                        audio_retry.next_at_ms = millis();
                    }
                    Serial.printf("[%s] 语音流式失败，第 %d 次尝试后重试%s\n",
                                  TAG, audio_retry.attempts_done,
                                  next_resume > 0 ? "（断点续传）" : "");
                } else {
                    audio_pending = false;
                    audio_resume_off = 0;
                    Serial.printf("[%s] 语音流式失败，重试用尽\n", TAG);
                    /* 可续传的那次失败没收口（怕把 I2S 卸了接不上），这里补收口；
                     * 不可续传的失败函数里已经收口过了，别重复收口（会二次卸 I2S）。 */
                    if (next_resume > 0) {
                        hal_audio_request_stream_end(audio_gen, 1);
                    }
                    ui_command_t vst = {};
                    vst.kind = UI_CMD_KIND_AUDIO_STATE;
                    vst.biz_code = UI_VOICE_STATE_FAILED;
                    vst.voice_gen = audio_gen;
                    xQueueSend(hal_ui_command_queue(), &vst, 0);
                }
            }
        }

        if (net_clock_is_unverified() && q != NULL && uxQueueMessagesWaiting(q) == 0 &&
            (int32_t)(millis() - next_clock_retry_ms) >= 0) {
            next_clock_retry_ms = millis() + 60000;
            net_clock_retry_sync(5000);
        }
        net_clock_checkpoint_if_due();

        if ((q == NULL || uxQueueMessagesWaiting(q) == 0) &&
            (int32_t)(millis() - next_clock_report_ms) >= 0) {
            next_clock_report_ms = millis() + 60000;
            net_clock_report_pending();
        }

        net_request_t req = {};
        bool got = (q != NULL) && (xQueueReceive(q, &req, pdMS_TO_TICKS(100)) == pdTRUE);

        net_wifi_service_connect();
        net_wifi_watchdog();
        net_wifi_connect_poll();
        net_wifi_service_scan();
        net_poll_device_status();

        if (got) {
            hal_power_note_activity();

            if (req.op == NET_OP_CARDS) {
                card_pack_t *pack = (card_pack_t *)heap_caps_malloc(
                    sizeof(card_pack_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (pack == NULL) {
                    pack = (card_pack_t *)malloc(sizeof(card_pack_t));
                }
                int rc = (pack != NULL) ? net_cards_load(req.pack_id, pack) : CARDS_ERR_IO;
                ui_command_t ccmd = {};
                ccmd.kind = 6;
                ccmd.biz_code = rc;
                ccmd.payload = (char *)pack;
                ccmd.payload_len = (pack != NULL) ? (uint32_t)sizeof(card_pack_t) : 0;
                xQueueSend(hal_ui_command_queue(), &ccmd, 0);
                continue;
            }

            if (req.op == NET_OP_OTA_CHECK) {
                ota_check_start();
                continue;
            }
            if (req.op == NET_OP_OTA_INSTALL) {
                ota_start();
                continue;
            }

            if (req.op == NET_OP_AUDIO) {
                snprintf(audio_url, sizeof(audio_url), "%s", req.audio_url);
                audio_rest[0] = '\0';
                audio_rest_off = 0;
                if (req.voice_history[0] != '\0') {
                    /* 多段播报：voice_history 字段复用为 URL 列表（含第一段）。 */
                    snprintf(audio_rest, sizeof(audio_rest), "%s", req.voice_history);
                    audio_url[0] = '\0'; /* 第一次播放时从列表里取第一段 */
                }
                audio_gen = req.voice_gen;
                audio_pending = true;
                audio_retry_start(&audio_retry, millis());
                continue;
            }

            char *resp = NULL;
            int biz = net_dispatch(&req, &resp);

            if (req.jpg != NULL) {
                hal_camera_release_jpeg(req.jpg);
            }

            if (req.op == NET_OP_VOICE && req.pcm != NULL) {
                voice_capture_free_pcm(req.pcm);
            }

            ui_command_t cmd = {};
            cmd.kind = 2;
            cmd.biz_code = biz;
            cmd.payload = resp;
            cmd.payload_len = resp ? (uint32_t)strlen(resp) : 0;
            xQueueSend(hal_ui_command_queue(), &cmd, 0);

            if (!paired) {
                paired = net_is_paired();
            }
        }

        /* 服务端回 4002「设备未登记」（管理台删了设备）：本机还留着旧密钥 →
         * 以为已配对 → 永不重新登记 → 死锁。清旧密钥，让它重新自动登记。
         * 标志可能由任意加密请求置位（bootstrap / 时钟上报都走那条路），
         * 所以放在循环级检查，不放在某个请求分支里。 */
        if (net_take_unregistered() && paired) {
            Serial.printf("[tasks] 服务端说设备未登记 → 清旧密钥，准备重新登记\n");
            net_clear_secret();
            paired = false;
        }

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
    /* 栈放内部 SRAM（doc/02 §2.2）；大缓冲走 PSRAM
     * task_ui_fsm 扩容至 8192 字节，安全容纳 2KB 解析正文结构体与 LVGL 布局调用栈 */
    xTaskCreatePinnedToCore(task_joystick, "t_joystick", 3072, NULL, 2, NULL, 1);
    xTaskCreatePinnedToCore(task_ui_fsm, "t_ui_fsm", 8192, NULL, 1, NULL, 1);
    xTaskCreatePinnedToCore(task_camera, "t_camera", 12288, NULL, 3, NULL, 0);
    /* t_audio 原 4096：播报 WAV 时栈上叠 audio_msg_t(~720B) + hal_audio_play_wav_file
     * 的 pcm[320](640B) + SD/File 对象与 printf —— 真机实测 Stack canary watchpoint
     * triggered (t_audio)，正在取 TTS 音频时重启。提到 8192。 */
    xTaskCreatePinnedToCore(task_audio, "t_audio", 8192, NULL, 3, NULL, 0);
    /* 4096 不够：t_storage 栈上有一份 storage_req_t（path 72 + text 1024 ≈ 1.1KB），
     * 开机第一件事 storage_publish_profile() 的栈帧还要再叠 buf[512] + 两个大结构体
     * → 实测 Stack canary watchpoint triggered (t_storage) 无限重启。提到 12288。 */
    xTaskCreatePinnedToCore(task_storage, "t_storage", 12288, NULL, 3, NULL, 0);
    /* t_net 原 6144：真机 HTTP + JSON 解析把栈撑爆
     * （Stack canary watchpoint triggered (t_net)），与 t_storage 对齐到 12288。 */
    xTaskCreatePinnedToCore(task_net_worker, "t_net", 12288, NULL, 3, NULL, 0);
}
