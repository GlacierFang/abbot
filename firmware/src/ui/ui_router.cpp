/*
 * ui_router.cpp —— 页面路由 + 浮层优先级 + 六手势宪法落地
 *
 * 契约来源: abbot/doc/03 §三 浮层优先级 / §3.2 六手势宪法 / §五 页面状态。
 *
 * 铁律:
 * - 长按 600ms 的判定只由 HAL 做, 本文件只消费 HAL 交来的 GESTURE_LONG。
 * - 语音一律从页面操作菜单进入, 长按全局唯一含义是"退出"。
 * - 阅读模块内全局屏蔽录音浮层 (doc/07)。
 * - 提醒弹窗短按关闭并恢复原页, 长按忽略。
 */
#include "ui_router.h"

#include "net_result.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lvgl.h"
#include "net_api.h"
#include "net_req.h"
#include "ui_data.h"
#include "ui_error.h"
#include "ui_pages.h"
#include "ui_ota_page.h"
#include "ui_weather.h"
#include "wifi_model.h"
#include "voice_capture.h"
#include "ui_voice_chat.h"

#include "hal_interfaces.h" /* 背光、音频（Arduino.h 也从这里进来） */
#include "esp_heap_caps.h"  /* 卡片集在 PSRAM（见 tasks.cpp 的分配点） */

extern "C" void ui_pages_card_set_status(const char *text);

static ui_page_t s_current = PAGE_OOBE;
/*
 * 键盘页的来源：true = 从番茄钟页进（输自定义时长），false = 从 Wi-Fi 扫描页进（输密码）。
 */
static bool s_keyboard_from_pomodoro = false;
/*
 * 从数字键盘**回**番茄钟页时为 true —— 那次进页面**不重置**时长。
 */
static bool s_keyboard_return_to_pomodoro = false;
/*
 * 当前解析结果页是否由「翻卡学习页的语音追问」跳入：
 * 为 true 时，在解析结果页长按退出直接回到原翻卡学习页（PAGE_CARD_STUDY），不回首页。
 */
static bool s_solve_from_card = false;
/* 当前语音会话是从拍题结果页「追问」进来的一串对话：后续每轮仍按 RESULT
 * 上下文发（服务端据此把刚拍那道题的讲解一起带上）。 */
static bool s_solve_follow = false;

static ui_book_page_t s_current_book = PAGE_BOOKSHELF;
static bool s_in_book = false;

/* 浮层可见状态, 索引即优先级(高->低) */
static bool s_overlay_visible[OVERLAY_COUNT] = {false, false, false};

#define TOAST_AUTO_HIDE_MS 2000
static uint32_t s_toast_shown_at = 0;

/* 本题会话号计数器 */
static uint32_t s_session_seq = 0;

/* 从页面操作菜单进入语音录音 */
static void ui_voice_enter(const char *page, const char *pack_id, const char *card_id);

/* F8-2：最近一次语音是不是「卡片追问」—— 是的话，答对就把这张卡记成已学。 */
static char s_voice_card_id[CARD_ID_MAX];
static bool s_voice_is_card = false;

/* 最近一次云端应答（解密后的业务明文）—— 由网络任务经队列投递过来 */
static char *s_last_reply = NULL;
static uint32_t s_last_reply_len = 0;
static int32_t s_last_biz = -1;

/* 提醒弹窗打断前的页面, 供短按关闭后精准恢复 */
static ui_page_t s_reminder_restore_page = PAGE_HOME;
static bool s_reminder_had_page = false;

/* 是否已登记 */
static int s_paired = 0;

/* 网络状态快照 */
static net_device_status_t s_net_status = { WIFI_STATE_DISCONNECTED, { 0 }, -1 };
static uint32_t s_wifi_result_seq = 0;

/* 设备接入状态 */
static int s_pair_state = UI_PAIR_STATE_NONE;

/* 已载入的学科卡片集 */
static card_pack_t *s_cards = NULL;

/* ===================== 天气与城市（doc/05 §5.2） ===================== */

#define UI_HB_FIRST_DELAY_MS 15000u
#define UI_HB_INTERVAL_MS    600000u
#define UI_HB_RETRY_MS       5000u
#define UI_HB_FOLLOWUP_MS    60000u

static uint32_t s_hb_due_ms = 0;
static uint32_t s_hb_gap_ms = UI_HB_INTERVAL_MS;
static int s_hb_followups = 0;
static bool s_hb_started = false;

static nr_weather_t s_weather_live;
static nr_weather_t s_weather_cached;
static ui_weather_state_t s_weather_state = UI_WX_NONE;
static bool s_weather_cache_valid = false;
static bool s_weather_cache_written = false;
static char s_weather_cache_text[UI_WEATHER_TEXT_MAX];
static int s_weather_cache_temp = 0;

static char s_city_current[UI_DATA_CITY_MAX];
static bool s_city_synced = false;

static void ui_paired_refresh(void);
static void ui_weather_save_cache(const nr_weather_t *w);
static void ui_weather_refresh_display(void);
static void ui_status_refresh(void);
static void ui_heartbeat_post(void);

/* 下一次拍照是"识物"而不是"解题"（首页识物格子置位，提交后清掉）。 */
static bool s_identify_next = false;
/* 这次在途的请求是识物（提交时置位，结果到了用掉；用来把结果页切成「识别结果」）。 */
static bool s_identify_pending = false;

static void ui_audio_post_to_net(const char *audio_url, const char *audio_urls)
{
    if (audio_url == NULL || audio_url[0] == '\0') {
        return;
    }
    net_request_t req = {};
    req.op = NET_OP_AUDIO;
    req.voice_gen = hal_voice_gen_get();
    snprintf(req.audio_url, sizeof(req.audio_url), "%s", audio_url);
    if (audio_urls != NULL && audio_urls[0] != '\0') {
        snprintf(req.voice_history, sizeof(req.voice_history), "%s", audio_urls);
    }
    if (hal_net_request_queue() == NULL ||
        xQueueSend(hal_net_request_queue(), &req, 0) != pdTRUE) {
        ui_toast("语音暂时没准备好，请再问一次");
    }
}

/* ===================== 天气与城市 ===================== */

static void ui_weather_handle_reply(const char *payload, uint32_t len)
{
    /* 诊断：天气回包长度与 offline 标志 —— 空态时能区分"没收到"与"解析失败" */
    bool offline = (nr_json_get_bool(payload, len, "offline", false) != 0);
    nr_weather_t w;
    memset(&w, 0, sizeof w);
    nr_parse_weather(payload, len, &w);

    if (offline) {
        s_weather_state = s_weather_cache_valid ? UI_WX_CACHE : UI_WX_NONE;
    } else if (w.valid) {
        s_weather_live = w;
        s_weather_state = UI_WX_LIVE;
        ui_weather_save_cache(&w);
    } else {
        s_weather_state = UI_WX_EMPTY;
    }
    ui_weather_refresh_display();
}

static bool ui_reply_is_weather(const char *payload, uint32_t len)
{
    if (payload == NULL || len == 0) {
        return false;
    }
    const char *obj = NULL;
    size_t obj_len = 0;
    return nr_json_get_object(payload, len, "weather", &obj, &obj_len) == 0;
}

static void ui_weather_save_cache(const nr_weather_t *w)
{
    if (w == NULL || !w->valid) {
        return;
    }
    char text[UI_WEATHER_TEXT_MAX];
    snprintf(text, sizeof(text), "%s", w->text);
    if (s_weather_cache_written && strcmp(s_weather_cache_text, text) == 0 &&
        s_weather_cache_temp == w->temp) {
        return;
    }
    static char buf[160];
    int n = snprintf(buf, sizeof(buf),
                     "{\"weather\":{\"temp\":%d,\"text\":\"%s\"}}",
                     w->temp, w->text);
    if (n <= 0 || (size_t)n >= sizeof(buf)) {
        return;
    }
    if (ui_data_weather_cache_set(buf, (uint32_t)n) == UI_DATA_OK) {
        snprintf(s_weather_cache_text, sizeof(s_weather_cache_text), "%s", w->text);
        s_weather_cache_temp = w->temp;
        s_weather_cache_written = true;
        s_weather_cache_valid = true;
    }
}

static void ui_weather_load_cache(void)
{
    static char buf[512];
    uint32_t n = 0;
    if (ui_data_weather_cache_get(buf, sizeof(buf), &n) != UI_DATA_OK || n == 0) {
        return;
    }
    nr_weather_t w;
    memset(&w, 0, sizeof w);
    if (nr_parse_weather(buf, (size_t)n, &w) == 0 && w.valid) {
        s_weather_cached = w;
        s_weather_cache_valid = true;
        snprintf(s_weather_cache_text, sizeof(s_weather_cache_text), "%s", w.text);
        s_weather_cache_temp = w.temp;
        s_weather_cache_written = true;
    }
}

static void ui_status_refresh(void)
{
    char wx[64];
    char wifi[64];
    static net_device_status_t s_status_st = { WIFI_STATE_DISCONNECTED, { 0 }, -1 };
    net_device_status_t st = s_status_st;

    ui_weather_display_text(s_weather_state, &s_weather_live, &s_weather_cached,
                            wx, sizeof(wx));

    if (!net_get_device_status(&st)) {
        st = s_status_st;
    } else {
        s_status_st = st;
        s_net_status = st;
    }
    wifi_model_format_chip(wifi, sizeof(wifi), st.wifi_state, st.ssid);

    ui_pages_set_status(wx, wifi, st.battery_soc);
}

static void ui_weather_refresh_display(void)
{
    ui_status_refresh();
}

static void ui_city_post_to_net(const char *wire, const char *code)
{
    if (wire == NULL || wire[0] == '\0') {
        return;
    }
    net_request_t req = {};
    req.op = NET_OP_CITY;
    snprintf(req.city, sizeof(req.city), "%s", wire);
    if (code != NULL && code[0] != '\0') {
        snprintf(req.city_code, sizeof(req.city_code), "%s", code);
    }
    if (hal_net_request_queue() == NULL ||
        xQueueSend(hal_net_request_queue(), &req, 0) != pdTRUE) {
        s_city_synced = false;
    }
}

static void ui_city_sync_from_card(void)
{
    if (s_city_synced) {
        return;
    }
    char city[UI_DATA_CITY_MAX];
    char code[UI_DATA_CITY_MAX];
    city[0] = '\0';
    code[0] = '\0';
    if (ui_data_city_get(city, sizeof(city)) != UI_DATA_OK || city[0] == '\0') {
        return;
    }
    ui_data_city_code_get(code, sizeof(code));
    s_city_synced = true;

    const char *zh = city;
    const ui_city_alias_t *legacy = ui_weather_city_find_by_wire(city);
    if (legacy != NULL) {
        zh = legacy->zh;
    }
    snprintf(s_city_current, sizeof(s_city_current), "%s", zh);
    ui_city_post_to_net(zh, code);
    ui_pages_set_city_label(zh);
}

static void ui_heartbeat_post(void)
{
    net_request_t req = {};
    req.op = NET_OP_BOOTSTRAP;
    if (hal_net_request_queue() == NULL ||
        xQueueSend(hal_net_request_queue(), &req, 0) != pdTRUE) {
        s_hb_due_ms = (uint32_t)millis() + UI_HB_RETRY_MS;
    }
}

/* ===================== 浮层 ===================== */

static void ui_overlay_sync_visibility(void)
{
    int i;
    for (i = OVERLAY_COUNT - 1; i >= 0; i--) {
        if (s_overlay_visible[i]) {
            break;
        }
    }
    for (int j = OVERLAY_COUNT - 1; j > i; j--) {
        s_overlay_visible[j] = false;
    }
    for (int j = 0; j < OVERLAY_COUNT; j++) {
        ui_overlay_set_visible((ui_overlay_t)j, s_overlay_visible[j]);
    }
}

ui_overlay_t ui_overlay_push(ui_overlay_t overlay)
{
    if (overlay >= OVERLAY_COUNT) {
        return ui_overlay_top();
    }
    if (overlay == OVERLAY_RECORDING && s_in_book) {
        return ui_overlay_top();
    }
    if (overlay == OVERLAY_REMINDER) {
        voice_capture_interrupt();
    }
    s_overlay_visible[overlay] = true;
    if (overlay == OVERLAY_TOAST) {
        s_toast_shown_at = (uint32_t)millis();
    }
    ui_overlay_sync_visibility();
    return ui_overlay_top();
}

void ui_overlay_pop(ui_overlay_t overlay)
{
    if (overlay >= OVERLAY_COUNT) {
        return;
    }
    s_overlay_visible[overlay] = false;
    ui_overlay_sync_visibility();
}

ui_overlay_t ui_overlay_top(void)
{
    int i;
    for (i = 0; i < OVERLAY_COUNT; i++) {
        if (s_overlay_visible[i]) {
            return (ui_overlay_t)i;
        }
    }
    return OVERLAY_NONE;
}

/* ===================== 页面 ===================== */

static void ui_show_page(ui_page_t page)
{
    if (page >= PAGE_COUNT) {
        return;
    }
    if (s_in_book) {
        lv_obj_add_flag(ui_page_root_book(s_current_book), LV_OBJ_FLAG_HIDDEN);
        s_in_book = false;
    } else if (s_current != page) {
        lv_obj_add_flag(ui_page_root(s_current), LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_t *root = ui_page_root(page);
    if (root == NULL) {
        /* 页面没建出来（内存不足或构建失败）时会走到这里。
         * 以前静默返回，表现为「点了没反应」且日志里毫无线索。 */
        Serial.printf("[ui] page %d root is NULL, switch aborted\n", (int)page);
        return;
    }
    if (page != s_current) {
    }
    lv_obj_clear_flag(root, LV_OBJ_FLAG_HIDDEN);
    s_overlay_visible[OVERLAY_RECORDING] = false;
    s_overlay_visible[OVERLAY_TOAST] = false;
    ui_overlay_sync_visibility();
    s_current = page;
    if (page == PAGE_SETTINGS) {
        ui_pages_settings_sleep_text(hal_power_get_sleep_minutes());
    }
}

void ui_router_go(ui_page_t page)
{
    if (s_current == PAGE_CAMERA && page != PAGE_CAMERA) {
        ui_pages_camera_leave();
    }
    /* 语音问答退出即清历史：下次进来是全新对话（也避免旧上下文串进新问题）。 */
    if (s_current == PAGE_VOICE && page != PAGE_VOICE) {
        ui_voice_chat_clear();
        s_solve_follow = false;
    }
    if (page != PAGE_SOLVE_RESULT) {
        s_solve_from_card = false;
    }
    ui_show_page(page);
    /* Wi-Fi 扫描页自己管光标：
       - 首次进入由 ui_pages_wifi_scan_enter() 复位；
       - 从键盘确认后返回时**保留**光标（否则刚选中的热点被拽回第 0 格）。
       复位两次正是老毛病 —— 这里不复位。 */
    if (page != PAGE_WIFI_SCAN) {
        ui_pages_cursor_reset(page);
    }
    switch (page) {
    case PAGE_POMODORO:
        if (!s_keyboard_return_to_pomodoro) {
            ui_pages_pomodoro_reset();
        }
        s_keyboard_return_to_pomodoro = false;
        break;
    case PAGE_HOME:
        ui_paired_refresh();
        ui_pages_refresh_home();
        break;
    case PAGE_SUBJECT_LIST:
        ui_pages_refresh_subject_list();
        break;
    case PAGE_OTA:
        ui_ota_page_refresh();
        ui_ota_page_request_check();
        break;
    case PAGE_WIFI_SCAN:
        ui_pages_wifi_scan_enter((uint32_t)millis());
        break;
    case PAGE_CAMERA:
        ui_pages_camera_enter();
        break;
    case PAGE_CITY:
        ui_pages_city_enter();
        break;
    case PAGE_CARD_STUDY:
        ui_pages_card_set_status("");
        break;
    case PAGE_VOICE:
        ui_voice_chat_enter();
        break;
    default:
        break;
    }
}

void ui_router_go_book(ui_book_page_t page)
{
    lv_obj_t *root = ui_page_root_book(page);
    if (root == NULL) {
        return;
    }
    if (!s_in_book) {
        lv_obj_add_flag(ui_page_root(s_current), LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(ui_page_root_book(s_current_book), LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_clear_flag(root, LV_OBJ_FLAG_HIDDEN);
    s_overlay_visible[OVERLAY_RECORDING] = false;
    s_overlay_visible[OVERLAY_TOAST] = false;
    ui_overlay_sync_visibility();
    s_current_book = page;
    s_in_book = true;
    if (page == PAGE_BOOKSHELF) {
        ui_pages_refresh_bookshelf();
    } else if (page == PAGE_BOOK_MENU) {
        ui_pages_book_menu_enter();
    } else if (page == PAGE_BOOK_TOC) {
        ui_pages_book_toc_enter();
    } else if (page == PAGE_BOOK_JUMP) {
        ui_pages_book_jump_enter();
    }
}

ui_page_t ui_router_current(void)
{
    return s_current;
}

bool ui_router_in_book_module(void)
{
    return s_in_book;
}

/* ===================== 页面动作 ===================== */

static void ui_paired_refresh(void)
{
    int paired = 0;
    if (ui_data_read_paired(&paired) == UI_DATA_OK) {
        s_paired = paired;
    } else {
        s_paired = 0;
    }
    if (s_pair_state == UI_PAIR_STATE_READY) {
        s_paired = 1;
    }
}

static void ui_page_action(ui_page_t page)
{
    int idx = (page == PAGE_HOME) ? ui_pages_home_index() : ui_pages_cursor_index(page);
    switch (page) {
    case PAGE_CAMERA: {
        char sid[32];
        hal_voice_gen_bump();
        ui_router_set_voice_status(UI_VOICE_STATE_NONE);
        s_session_seq++;
        snprintf(sid, sizeof(sid), "sess_%u", (unsigned)s_session_seq);
        if (ui_pages_camera_is_busy()) {
            ui_toast("正在识别，稍等一下");
            break;
        }
        bool identify = s_identify_next;
        s_identify_next = false;
        if (hal_photo_request_submit(sid, 1, identify ? 1 : 0,
                                     ui_pages_current_pack_id(),
                                     ui_pages_current_card_id()) == HAL_OK) {
            ui_toast(identify ? "拍照成功，正在识别" : "拍照成功，正在解题");
            s_identify_pending = identify;
            ui_pages_camera_set_busy(1);
        } else {
            ui_toast("相机未准备好，请稍后重试");
        }
        break;
    }
    case PAGE_HOME:
        switch (idx) {
        case 0:
            if (!s_paired) {
                if (s_pair_state == UI_PAIR_STATE_PENDING &&
                    s_net_status.wifi_state == WIFI_STATE_CONNECTED) {
                    ui_toast("正在连接学习助手，请稍候");
                    break;
                }
                char ssid[33] = { 0 };
                if (net_wifi_get_saved_ssid(ssid, sizeof ssid) && ssid[0] != '\0') {
                    ui_toast("学习助手未连接，正在自动重试");
                } else {
                    ui_toast("设备未联网，请先连接网络");
                }
                break;
            }
            if (s_net_status.wifi_state != WIFI_STATE_CONNECTED) {
                ui_toast("设备未联网，请先连接网络");
                break;
            }
            ui_pages_camera_set_identify(false);
            ui_router_go(PAGE_CAMERA);
            break;
        case 2: ui_router_go(PAGE_SUBJECT_LIST); break;
        case 3: ui_router_go_book(PAGE_BOOKSHELF); break;
        case 4: ui_router_go(PAGE_POMODORO); break;
        case 6: ui_router_go(PAGE_SETTINGS); break;
        case 1: ui_router_go(PAGE_VOICE); break;
        case 5:
            /* 识物：进拍照页，拍完发 /study/identify（只回名称/类型/简介）。 */
            if (s_net_status.wifi_state != WIFI_STATE_CONNECTED) {
                ui_toast("设备未联网，请先连接网络");
                break;
            }
            s_identify_next = true;
            ui_pages_camera_set_identify(true);
            ui_router_go(PAGE_CAMERA);
            break;
        default: break;
        }
        break;
    case PAGE_LEVELS:
        /* 调节页短按 = 完成，返回设置页（档位早已实时落盘） */
        ui_router_go(PAGE_SETTINGS);
        break;
    case PAGE_STORAGE: {
        int sitem = ui_pages_storage_item();
        if (sitem == UI_STORAGE_ITEM_CLEAR || sitem == UI_STORAGE_ITEM_FORMAT ||
            sitem == UI_STORAGE_ITEM_FACTORY) {
            /* 温和项直接做；危险项弹**确认框**（确定/取消用短按选） */
            ui_pages_storage_activate(sitem);
        }
        break;
    }
    case PAGE_SETTINGS:
        switch (idx) {
        case 0: ui_router_go(PAGE_WIFI_SCAN); break;
        case 3: ui_router_go(PAGE_OTA); break;
        /* 音量 / 屏幕亮度 → 进二级页（页里有仿真图形），不在设置页原地调 */
        case 1:
            ui_pages_levels_enter(0);
            ui_router_go(PAGE_LEVELS);
            break;
        case 2:
            ui_pages_levels_enter(1);
            ui_router_go(PAGE_LEVELS);
            break;
        case 4: ui_router_go(PAGE_CITY); break;
        case 5:
            ui_pages_storage_enter();
            ui_router_go(PAGE_STORAGE);
            break;
        case 6: {
            /* 休眠时长：1/3/5/10/30/60 分钟 → 关闭，循环。 */
            static const int kChoices[] = {1, 3, 5, 10, 30, 60, 0};
            const int nch = (int)(sizeof(kChoices) / sizeof(kChoices[0]));
            int cur = hal_power_get_sleep_minutes();
            int next = kChoices[0];
            for (int i = 0; i < nch; i++) {
                if (kChoices[i] == cur) {
                    next = kChoices[(i + 1) % nch];
                    break;
                }
            }
            hal_power_set_sleep_minutes(next);
            ui_data_sleep_minutes_set(next);
            ui_pages_settings_sleep_text(next);
            break;
        }
        default: ui_toast("该功能尚未开放"); break;
        }
        break;
    case PAGE_POMODORO: {
        int cur_idx = ui_pages_cursor_index(s_current);
        if (ui_pages_pomodoro_select_item(cur_idx) == 1) {
            s_keyboard_from_pomodoro = true;
            ui_pages_keyboard_enter_digits("输入分钟数", (uint32_t)millis());
            ui_router_go(PAGE_KEYBOARD);
        }
        break;
    }
    case PAGE_CITY: {
        if (ui_pages_city_select() == 0) {
            break;
        }
        const char *zh = ui_pages_city_selected_name();
        const char *code = ui_pages_city_selected_code();
        if (zh == NULL) {
            ui_toast("未找到可选城市");
            break;
        }
        const char *alias_en = ui_weather_city_wire_for(zh);
        const char *report = (alias_en != NULL) ? alias_en : zh;
        if (ui_weather_validate_city(report) != 0) {
            ui_toast("城市名不可用");
            break;
        }
        if (ui_data_city_set_ex(zh, code) != UI_DATA_OK) {
            ui_toast("保存失败，请稍后重试");
            break;
        }
        snprintf(s_city_current, sizeof(s_city_current), "%s", report);
        s_city_synced = true;
        /* 先把新城市报给服务端，再马上心跳拿天气；之前心跳和城市上报同时发，
           经常拿回旧城市的天气，得等下一次心跳。 */
        ui_city_post_to_net(report, code);
        ui_pages_set_city_label(zh);
        s_hb_followups = 1;
        s_hb_due_ms = (uint32_t)millis() + 600;
        ui_toast("已保存，正在更新天气…");
        ui_router_go(PAGE_SETTINGS);
        break;
    }
    case PAGE_OOBE:
        switch (idx) {
        case 0:
            ui_router_go(PAGE_WIFI_SCAN);
            break;
        default:
            break;
        }
        break;
    case PAGE_SUBJECT_LIST:
        if (idx >= 0) {
            const char *pack_id = ui_pages_selected_pack_id();
            if (pack_id[0] == '\0') {
                ui_toast("学科包未下载，请先同步");
                break;
            }
            net_request_t req = {};
            req.op = NET_OP_CARDS;
            snprintf(req.pack_id, sizeof(req.pack_id), "%s", pack_id);
            if (hal_net_request_queue() == NULL ||
                xQueueSend(hal_net_request_queue(), &req, 0) != pdTRUE) {
                ui_toast("网络未准备好，请稍候");
            } else {
                ui_toast("正在打开学科包");
            }
        }
        break;
    case PAGE_CARD_STUDY:
        if (ui_pages_card_count() <= 0) {
            break;
        }
        switch (idx) {
        case 0:
            ui_pages_show_card(ui_pages_card_index(), !ui_pages_card_answer_shown());
            break;
        case 1:
            ui_pages_card_set_status("");
            ui_voice_enter("CARD", ui_pages_current_pack_id(),
                           ui_pages_current_card_id());
            break;
        default:
            break;
        }
        break;
    case PAGE_SOLVE_RESULT:
        if (ui_pages_result_is_identify()) {
            /* 识物结果：短按 = 重新拍照（回相机页，保持识物模式）。 */
            s_identify_next = true;
            ui_pages_camera_set_identify(true);
            ui_router_go(PAGE_CAMERA);
            break;
        }
        ui_voice_enter("RESULT", "", "");
        break;
    case PAGE_VOICE:
        ui_voice_chat_set_status("");
        ui_voice_enter("VOICE", "", "");
        break;
    case PAGE_WIFI_SCAN:
        ui_pages_wifi_scan_action((uint32_t)millis());
        break;
    case PAGE_KEYBOARD:
        ui_pages_keyboard_action((uint32_t)millis());
        if (ui_pages_keyboard_confirmed()) {
            if (s_keyboard_from_pomodoro) {
                int minutes = atoi(ui_pages_keyboard_text());
                s_keyboard_from_pomodoro = false;
                ui_pages_keyboard_leave();
                if (minutes > 0 && minutes < ui_pages_pomodoro_min_range()) {
                    ui_toast("番茄钟最短 5 分钟");
                } else if (minutes > ui_pages_pomodoro_max_range()) {
                    ui_toast("番茄钟最长 60 分钟");
                }
                ui_pages_pomodoro_set_custom(minutes);
                s_keyboard_return_to_pomodoro = true;
                ui_router_go(PAGE_POMODORO);
            } else {
                const char *pwd = ui_pages_keyboard_text();
                ui_pages_wifi_scan_connect(ui_pages_keyboard_target(), pwd, (uint32_t)millis());
                s_wifi_result_seq = net_wifi_connect_result_seq();
                ui_pages_keyboard_leave();
                ui_router_go(PAGE_WIFI_SCAN);
            }
        }
        break;
    case PAGE_OTA:
        /* 进页已自动查过：发现新版本时按钮是「开始升级」（需确认才下载安装），
         * 否则按钮是「检查更新」。 */
        if (ui_ota_page_update_ready()) {
            if (ui_ota_page_request_install()) {
                ui_toast("开始升级…");
            } else {
                ui_toast("正在处理中，请稍候");
            }
        } else if (ui_ota_page_request_check()) {
            ui_toast("正在检查更新…");
        } else {
            ui_toast("正在处理中，请稍候");
        }
        break;
    default:
        break;
    }
}

static void ui_page_nav(ui_page_t page, int delta)
{
    if (page == PAGE_HOME) {
        ui_pages_home_move(0, delta);
        return;
    }
    if (page == PAGE_SOLVE_RESULT) {
        ui_pages_solve_scroll(delta);
        return;
    }
    if (page == PAGE_VOICE) {
        ui_voice_chat_scroll(delta);
        return;
    }
    if (page == PAGE_WIFI_SCAN) {
        ui_pages_wifi_scan_move(delta);
        return;
    }
    if (page == PAGE_KEYBOARD) {
        ui_pages_keyboard_move(0, delta, (uint32_t)millis());
        return;
    }
    if (page == PAGE_CITY) {
        ui_pages_city_move(delta);
        return;
    }
    if (page == PAGE_LEVELS) {
        /* 调节页：上下 = 调一档（左右不响应，避免和上下混淆） */
        ui_pages_levels_adjust(delta);
        return;
    }
    if (ui_pages_grid_cols(page) > 0) {
        ui_pages_grid_move(page, 0, delta);
        return;
    }
    ui_pages_cursor_move(page, delta);
}

static void ui_page_side(ui_page_t page, int delta)
{
    if (page == PAGE_LEVELS) {
        /* 调节页左右不响应 —— 上下调档就够，混淆方向只会误操作 */
        return;
    }
    if (page == PAGE_HOME) {
        ui_pages_home_move(delta, 0);
        return;
    }
    if (page == PAGE_KEYBOARD) {
        ui_pages_keyboard_move(delta, 0, (uint32_t)millis());
        return;
    }
    if (page == PAGE_CITY) {
        ui_pages_city_move_col(delta);
        return;
    }
    if (page == PAGE_WIFI_SCAN) {
        ui_pages_wifi_scan_move_col(delta);
        return;
    }
    if (page == PAGE_SETTINGS) {
        if (ui_pages_grid_cols(page) > 0) {
            ui_pages_grid_move(page, delta, 0);
            return;
        }
        return;
    }
    if (ui_pages_grid_cols(page) > 0) {
        ui_pages_grid_move(page, delta, 0);
        return;
    }
    if (page == PAGE_POMODORO) {
        return;
    }
    if (page == PAGE_CARD_STUDY) {
        int n = ui_pages_card_count();
        if (n <= 0) {
            return;
        }
        int next = ui_pages_card_index() + delta;
        if (next < 0) {
            next = n - 1;
        }
        if (next >= n) {
            next = 0;
        }
        ui_pages_show_card(next, false);
    }
}

/* ===================== 电子书模块手势（doc/07） ===================== */

static void ui_brightness(int delta)
{
    uint8_t level = hal_display_get_backlight();
    int next = (int)level + delta;
    if (next < 0) {
        next = 0;
    }
    if (next > 5) {
        next = 5;
    }
    if ((uint8_t)next == level) {
        return;
    }
    hal_display_set_backlight((uint8_t)next);
}

static void ui_book_gesture(ui_gesture_t gesture)
{
    switch (gesture) {
    case GESTURE_UP:
        if (s_current_book == PAGE_BOOKSHELF) {
            ui_pages_bookshelf_move(-1);
        } else if (s_current_book == PAGE_READER) {
            ui_brightness(-1);
        } else if (s_current_book == PAGE_BOOK_MENU) {
            ui_pages_book_menu_move(-1);
        } else if (s_current_book == PAGE_BOOK_TOC) {
            ui_pages_book_toc_move(-1);
        } else if (s_current_book == PAGE_BOOK_JUMP) {
            ui_pages_book_jump_adjust(10);
        }
        break;
    case GESTURE_DOWN:
        if (s_current_book == PAGE_BOOKSHELF) {
            ui_pages_bookshelf_move(1);
        } else if (s_current_book == PAGE_READER) {
            ui_brightness(1);
        } else if (s_current_book == PAGE_BOOK_MENU) {
            ui_pages_book_menu_move(1);
        } else if (s_current_book == PAGE_BOOK_TOC) {
            ui_pages_book_toc_move(1);
        } else if (s_current_book == PAGE_BOOK_JUMP) {
            ui_pages_book_jump_adjust(-10);
        }
        break;
    case GESTURE_LEFT:
        if (s_current_book == PAGE_READER) {
            ui_pages_reader_prev_page();
        } else if (s_current_book == PAGE_BOOK_MENU) {
            if (ui_pages_book_menu_select() == UI_BOOK_ACT_BRIGHT) {
                ui_brightness(-1);
                ui_pages_book_menu_refresh();
            }
        } else if (s_current_book == PAGE_BOOK_TOC) {
            ui_pages_book_toc_page(-1);
        } else if (s_current_book == PAGE_BOOK_JUMP) {
            ui_pages_book_jump_adjust(-1);
        }
        break;
    case GESTURE_RIGHT:
        if (s_current_book == PAGE_READER) {
            ui_pages_reader_next_page();
        } else if (s_current_book == PAGE_BOOK_MENU) {
            if (ui_pages_book_menu_select() == UI_BOOK_ACT_BRIGHT) {
                ui_brightness(1);
                ui_pages_book_menu_refresh();
            }
        } else if (s_current_book == PAGE_BOOK_TOC) {
            ui_pages_book_toc_page(1);
        } else if (s_current_book == PAGE_BOOK_JUMP) {
            ui_pages_book_jump_adjust(1);
        }
        break;
    case GESTURE_CLICK:
        if (s_current_book == PAGE_BOOKSHELF) {
            if (!ui_pages_reader_guard_check()) {
                ui_router_go_book(PAGE_BOOK_LOCKED);
                break;
            }
            if (ui_pages_bookshelf_open_selected() == 0) {
                ui_router_go_book(PAGE_READER);
            } else {
                ui_toast("内容读取失败");
            }
        } else if (s_current_book == PAGE_READER) {
            ui_router_go_book(PAGE_BOOK_MENU);
        } else if (s_current_book == PAGE_BOOK_MENU) {
            int act = ui_pages_book_menu_select();
            if (act == UI_BOOK_ACT_TOC) {
                ui_router_go_book(PAGE_BOOK_TOC);
            } else if (act == UI_BOOK_ACT_JUMP) {
                ui_router_go_book(PAGE_BOOK_JUMP);
            } else if (act == UI_BOOK_ACT_BRIGHT) {
                ui_toast("请用左右键调节亮度");
            } else {
                ui_pages_reader_leave();
                ui_router_go_book(PAGE_BOOKSHELF);
            }
        } else if (s_current_book == PAGE_BOOK_TOC) {
            if (ui_pages_book_toc_select() >= 0) {
                ui_router_go_book(PAGE_READER);
            }
        } else if (s_current_book == PAGE_BOOK_JUMP) {
            if (ui_pages_book_jump_select() >= 0) {
                ui_router_go_book(PAGE_READER);
            }
        }
        break;
    case GESTURE_LONG:
    default:
        break;
    }
}

/* ===================== 手势 ===================== */

static void ui_handle_recording_gesture(ui_gesture_t gesture)
{
    switch (gesture) {
    case GESTURE_CLICK:
        voice_capture_stop();
        ui_overlay_pop(OVERLAY_RECORDING);
        if (s_current == PAGE_VOICE) {
            ui_voice_chat_set_status("正在思考…");
        } else if (s_current == PAGE_CARD_STUDY) {
            ui_pages_card_set_status("正在思考…");
        } else if (s_current == PAGE_SOLVE_RESULT) {
            ui_pages_solve_set_status("正在思考…");
        }
        break;
    case GESTURE_UP:
        voice_capture_cancel();
        ui_overlay_pop(OVERLAY_RECORDING);
        if (s_current == PAGE_VOICE) {
            ui_voice_chat_set_status("");
        } else if (s_current == PAGE_CARD_STUDY) {
            ui_pages_card_set_status("");
        } else if (s_current == PAGE_SOLVE_RESULT) {
            ui_pages_solve_set_status("");
        }
        break;
    case GESTURE_LONG:
        voice_capture_cancel();
        ui_overlay_pop(OVERLAY_RECORDING);
        if (s_current == PAGE_VOICE) {
            ui_voice_chat_set_status("");
        } else if (s_current == PAGE_CARD_STUDY) {
            ui_pages_card_set_status("");
        } else if (s_current == PAGE_SOLVE_RESULT) {
            ui_pages_solve_set_status("");
        }
        break;
    default:
        break;
    }
}

static void ui_voice_enter(const char *page, const char *pack_id, const char *card_id)
{
    if (s_in_book) {
        return;
    }
    voice_context_t ctx = {};
    snprintf(ctx.page, sizeof(ctx.page), "%s", page != NULL ? page : "");
    s_voice_is_card = (page != NULL && strcmp(page, "CARD") == 0);
    s_voice_card_id[0] = 0;
    if (s_voice_is_card && card_id != NULL) {
        snprintf(s_voice_card_id, sizeof(s_voice_card_id), "%s", card_id);
    }
    snprintf(ctx.pack_id, sizeof(ctx.pack_id), "%s", pack_id != NULL ? pack_id : "");
    snprintf(ctx.card_id, sizeof(ctx.card_id), "%s", card_id != NULL ? card_id : "");
    if (page != NULL && strcmp(page, "VOICE") == 0) {
        snprintf(ctx.history, sizeof(ctx.history), "%s", ui_voice_chat_history());
        if (s_solve_follow) {
            /* 拍题追问的后续轮次仍按 RESULT 发，服务端会补上刚拍那道题。 */
            snprintf(ctx.page, sizeof(ctx.page), "%s", "RESULT");
        }
    }
    if (page != NULL && strcmp(page, "RESULT") == 0) {
        s_solve_follow = true;
        ui_voice_chat_clear();
        /* 拍题结果页追问：把刚讲过的解题内容带上去，否则云端只听到一句
         * 「那第二步呢」，根本不知道在问哪道题。按 UTF-8 边界截断。 */
        const char *md = ui_pages_solve_result_text();
        if (md != NULL && md[0] != '\0') {
            static const char prefix[] = "学生刚拍了一道题，之前的讲解结果如下：\n";
            size_t used = strlen(prefix);
            size_t n = strlen(md);
            size_t cap = sizeof(ctx.history) - used - 1;
            if (n > cap) {
                n = cap;
                while (n > 0 && ((unsigned char)md[n] & 0xC0u) == 0x80u) {
                    n--;
                }
            }
            memcpy(ctx.history, prefix, used);
            memcpy(ctx.history + used, md, n);
            ctx.history[used + n] = '\0';
        }
    }
    if (!voice_capture_start(&ctx)) {
        return;
    }
    hal_voice_gen_bump();
    ui_router_set_voice_status(UI_VOICE_STATE_NONE);
    {
        char rbuf[32];
        snprintf(rbuf, sizeof(rbuf), "剩余 %u 秒", (unsigned)(VOICE_MAX_MS / 1000));
        ui_overlay_set_text(OVERLAY_RECORDING, rbuf);
    }
    ui_overlay_set_record_level(0);
    ui_overlay_push(OVERLAY_RECORDING);
}

void ui_router_handle_gesture(ui_gesture_t gesture)
{
    if (gesture == GESTURE_NONE) {
        return;
    }

    ui_overlay_t top = ui_overlay_top();
    if (top == OVERLAY_CONFIRM) {
        /* 确认框：上下/左右 = 选「确定」「取消」，短按 = 选中，长按 = 取消关闭 */
        switch (gesture) {
        case GESTURE_UP:
        case GESTURE_DOWN:
        case GESTURE_LEFT:
        case GESTURE_RIGHT:
            ui_confirm_move(1);
            break;
        case GESTURE_CLICK: {
            int choice = ui_confirm_select();
            if (choice == UI_CONFIRM_CHOICE_OK) {
                int pending = ui_confirm_pending_action();
                /* 确定：执行待办操作（存储卡页的格式化 / 恢复出厂） */
                ui_pages_storage_commit(pending);
            }
            break;
        }
        case GESTURE_LONG:
            ui_confirm_close();
            break;
        default:
            break;
        }
        return;
    }
    if (top == OVERLAY_REMINDER) {
        if (gesture == GESTURE_CLICK) {
            ui_overlay_pop(OVERLAY_REMINDER);
            if (s_reminder_had_page) {
                s_reminder_had_page = false;
                if (s_in_book) {
                    ui_router_go_book(s_current_book);
                } else {
                    ui_router_go(s_reminder_restore_page);
                }
            }
        }
        return;
    }
    if (top == OVERLAY_RECORDING) {
        ui_handle_recording_gesture(gesture);
        return;
    }

    switch (gesture) {
    case GESTURE_CLICK:
        if (s_in_book) {
            ui_book_gesture(gesture);
            break;
        }
        ui_page_action(s_current);
        break;
    case GESTURE_UP:
        if (s_in_book) {
            ui_book_gesture(gesture);
            break;
        }
        ui_page_nav(s_current, -1);
        break;
    case GESTURE_DOWN:
        if (s_in_book) {
            ui_book_gesture(gesture);
            break;
        }
        ui_page_nav(s_current, 1);
        break;
    case GESTURE_LEFT:
    case GESTURE_RIGHT:
        if (s_in_book) {
            ui_book_gesture(gesture);
            break;
        }
        ui_page_side(s_current, (gesture == GESTURE_LEFT) ? -1 : 1);
        break;
    case GESTURE_LONG:
        if (s_in_book) {
            switch (s_current_book) {
            case PAGE_READER:
            case PAGE_BOOK_MENU:
            case PAGE_BOOK_TOC:
            case PAGE_BOOK_JUMP:
                ui_pages_reader_leave();
                ui_router_go_book(PAGE_BOOKSHELF);
                break;
            case PAGE_BOOKSHELF:
            case PAGE_BOOK_LOCKED:
            default:
                ui_router_go(PAGE_HOME);
                break;
            }
        } else if (s_current == PAGE_POMODORO) {
            ui_pages_pomodoro_stop();
            ui_router_go(PAGE_HOME);
        } else if (s_current == PAGE_CARD_STUDY) {
            ui_router_go(PAGE_SUBJECT_LIST);
        } else if (s_current == PAGE_SOLVE_RESULT && s_solve_from_card) {
            s_solve_from_card = false;
            ui_router_go(PAGE_CARD_STUDY);
        } else if (s_current == PAGE_WIFI_SCAN || s_current == PAGE_OTA) {
            ui_router_go(PAGE_SETTINGS);
        } else if (s_current == PAGE_LEVELS) {
            /* 调节页长按 = 直接保存退出（档位早就实时落盘了，不需要再保存一次） */
            ui_router_go(PAGE_SETTINGS);
        } else if (s_current == PAGE_STORAGE) {
            /* 存储卡页长按 = 返回设置页（危险操作的确认在浮层里做） */
            ui_router_go(PAGE_SETTINGS);
        } else if (s_current == PAGE_CITY) {
            if (ui_pages_city_back() == 0) {
                break;
            }
            ui_router_go(PAGE_SETTINGS);
        } else if (s_current == PAGE_KEYBOARD) {
            if (s_keyboard_from_pomodoro) {
                s_keyboard_from_pomodoro = false;
                ui_pages_keyboard_leave();
                s_keyboard_return_to_pomodoro = true;
                ui_router_go(PAGE_POMODORO);
            } else {
                ui_pages_keyboard_leave();
                ui_pages_wifi_scan_keep_list_on_return();
                ui_router_go(PAGE_WIFI_SCAN);
            }
        } else if (s_current != PAGE_HOME && s_current != PAGE_OOBE) {
            ui_router_go(PAGE_HOME);
        }
        break;
    default:
        break;
    }
}

void ui_router_handle_joystick(const joystick_event_t *ev)
{
    if (ev == NULL) {
        return;
    }
    ui_gesture_t gesture = GESTURE_NONE;
    switch (ev->type) {
    case JOY_EVENT_UP:
        gesture = GESTURE_UP;
        break;
    case JOY_EVENT_DOWN:
        gesture = GESTURE_DOWN;
        break;
    case JOY_EVENT_LEFT:
        gesture = GESTURE_LEFT;
        break;
    case JOY_EVENT_RIGHT:
        gesture = GESTURE_RIGHT;
        break;
    case JOY_EVENT_CLICK:
        gesture = GESTURE_CLICK;
        break;
    case JOY_EVENT_LONG_PRESS_END:
        gesture = GESTURE_LONG;
        break;
    case JOY_EVENT_LONG_PRESS_START:
    case JOY_EVENT_REPEAT:
    case JOY_EVENT_NONE:
    default:
        break;
    }
    ui_router_handle_gesture(gesture);
}

void ui_toast(const char *text)
{
    if (text == NULL || text[0] == '\0') {
        return;
    }
    /* 诊断：提示弹出必须留痕 —— 屏幕上闪什么，日志里要对得上 */
    ui_overlay_set_text(OVERLAY_TOAST, text);
    ui_overlay_push(OVERLAY_TOAST);
}

/* ===================== 初始化与刷新 ===================== */

ui_book_page_t ui_router_current_book(void)
{
    return s_current_book;
}

void ui_router_boot_decide(void)
{
    char saved_ssid[33] = { 0 };
    bool has_saved_wifi = net_wifi_get_saved_ssid(saved_ssid, sizeof saved_ssid) &&
                          saved_ssid[0] != '\0';
    bool paired = net_is_paired();
    s_wifi_result_seq = net_wifi_connect_result_seq();
    s_current = (!has_saved_wifi && !paired) ? PAGE_OOBE : PAGE_HOME;
    ui_show_page(s_current);
}

void ui_router_init(void)
{
    /* 休眠时长：从 profile.json 载入并应用到电源管理（默认 10 分钟） */
    {
        int sm = UI_DATA_SLEEP_DEFAULT;
        if (ui_data_sleep_minutes_get(&sm) == UI_DATA_OK) {
            hal_power_set_sleep_minutes(sm);
        }
    }
    lv_obj_t *scr = lv_scr_act();
    ui_pages_init(scr);
    s_in_book = false;
    ui_router_boot_decide();

    /*
     * 2026-12-13 黑屏真因修复：强制整屏重绘一次。
     *
     * main.cpp 开机的「红/绿/蓝自检」和开机图都是 ui_boot_screen_show()
     * 直接调 hal_display_blit_rgb565() 写面板的，**完全绕过 LVGL**。
     * 而 LVGL 那边以为屏幕还是它自己的默认背景，加上
     * disp_drv.full_refresh = 0（局部刷新），它只推送「脏区域」。
     * 结果：面板上残留开机图/黑块，LVGL 认为那片像素没变、不需要重绘 ——
     * 全仓又没有任何一处 lv_obj_invalidate/lv_refr_now（已 grep 确认）。
     * 这就是「开机图能画、一交给 LVGL 就黑屏」的原因。
     *
     * 这里把当前活动屏标记为整屏无效，下一轮 lv_timer_handler 就会
     * 全屏重绘一次，把面板内容与 LVGL 内部状态对齐。之后才回到
     * 正常的局部刷新。
     */
    lv_obj_invalidate(lv_scr_act());
}

void ui_router_tick(void)
{
    uint32_t now = (uint32_t)millis();
    if (s_current == PAGE_CAMERA) {
        ui_pages_camera_tick();
        ui_pages_camera_af_tick();
    }
    ui_pages_pomodoro_tick(now);
    /* 存储卡页的容量刷新（**异步**读，不卡 UI 线程）。
     * 以前这个 tick **没人调用** —— 容量只在进入页面时同步读一次，
     * 那一读会把 UI 线程卡住最多 1.5 秒（卡忙时界面直接僵住）。 */
    if (s_current == PAGE_STORAGE) {
        ui_pages_storage_tick(now);
    }

    /*
     * 写盘失败要**出声**（2026-12-12 自查 M4）。
     *
     * 以前写盘失败（卡空间不足 → 学不进进度 / 存不下设置）**完全静默**：
     * 调用方不看返回值，用户只感觉「这机器最近老丢东西」。这里轮询取走错误码，
     * 有错就弹一条提示。
     *
     * 只在「有错时」弹，且只取最近一次 —— 不刷屏。
     */
    {
        int werr = ui_data_take_write_error();
        if (werr != 0) {
            if (werr == UI_DATA_ERR_NO_SPACE) {
                ui_toast("存储卡空间不足，内容未保存");
            } else if (werr == UI_DATA_ERR_TIMEOUT) {
                ui_toast("存储卡忙，稍后重试");
            } else {
                ui_toast("保存失败，请稍后重试");
            }
        }
    }

    static uint32_t s_status_next_ms = 0;
    if ((int32_t)(now - s_status_next_ms) >= 0) {
        s_status_next_ms = now + 1000;
        ui_status_refresh();
    }

    if (s_overlay_visible[OVERLAY_TOAST] &&
        (uint32_t)(now - s_toast_shown_at) >= TOAST_AUTO_HIDE_MS) {
        s_overlay_visible[OVERLAY_TOAST] = false;
        ui_overlay_sync_visibility();
    }

    if (ui_overlay_top() == OVERLAY_RECORDING) {
        if (!voice_capture_busy()) {
            ui_overlay_pop(OVERLAY_RECORDING);
        } else {
            uint32_t elapsed_ms = voice_capture_elapsed_ms();
            uint32_t left_ms = (elapsed_ms >= VOICE_MAX_MS) ? 0u : (VOICE_MAX_MS - elapsed_ms);
            char buf[32];
            snprintf(buf, sizeof(buf), "剩余 %u 秒", (unsigned)(left_ms / 1000));
            ui_overlay_set_text(OVERLAY_RECORDING, buf);
            ui_overlay_set_record_level(voice_capture_level());
        }
    }

    if (s_current == PAGE_WIFI_SCAN) {
        ui_pages_wifi_scan_tick(now);
    }

    {
        uint32_t rseq = net_wifi_connect_result_seq();
        if (rseq != s_wifi_result_seq) {
            bool ok = (net_wifi_connect_result() == 1);
            s_wifi_result_seq = rseq;
            if (ok && s_current == PAGE_WIFI_SCAN) {
                ui_router_go(PAGE_HOME);
            }
        }
    }

    if (s_current == PAGE_KEYBOARD && ui_pages_keyboard_tick(now)) {
        ui_pages_keyboard_leave();
        ui_pages_wifi_scan_keep_list_on_return();
        ui_router_go(PAGE_WIFI_SCAN);
    }

    if (!s_hb_started) {
        s_hb_started = true;
        s_hb_due_ms = now + UI_HB_FIRST_DELAY_MS;
        ui_city_sync_from_card();
        ui_weather_load_cache();
        ui_weather_refresh_display();
    } else if ((int32_t)(now - s_hb_due_ms) >= 0) {
        ui_city_sync_from_card();
        ui_heartbeat_post();
        if (s_hb_followups > 0) {
            s_hb_followups--;
            s_hb_gap_ms = UI_HB_FOLLOWUP_MS;
        } else {
            s_hb_gap_ms = UI_HB_INTERVAL_MS;
        }
        s_hb_due_ms = now + s_hb_gap_ms;
    }

    bool reading_active = s_in_book && (s_current_book == PAGE_READER) &&
                          (ui_overlay_top() == OVERLAY_NONE) &&
                          (hal_display_get_backlight() > 0);
    ui_pages_reader_tick(now, reading_active);
}

/* ===================== 云端应答 ===================== */

void ui_router_handle_net_reply(int32_t biz_code, char *payload, uint32_t len)
{
    if (s_last_reply != NULL) {
        free(s_last_reply);
        s_last_reply = NULL;
        s_last_reply_len = 0;
    }
    s_last_biz = biz_code;
    if (payload != NULL) {
        s_last_reply = payload;
        s_last_reply_len = len;
    }

    if (ui_reply_is_weather(s_last_reply, s_last_reply_len)) {
        ui_weather_handle_reply(s_last_reply, s_last_reply_len);
        return;
    }

    /* 空回包不是"解析失败"：开机时网络任务会投递一次空结果，
     * 旧代码会因此弹「回复没读出来」。没有业务码也没有载荷 = 无事可做，
     * 直接静默返回（真失败一定带 biz_code，走下面分支照常提示）。 */
    if (s_last_reply == NULL && s_last_biz == 0) {
        return;
    }

    if (s_current == PAGE_VOICE) {
        ui_voice_chat_set_status("");
    } else if (s_current == PAGE_CARD_STUDY) {
        ui_pages_card_set_status("");
    } else if (s_current == PAGE_SOLVE_RESULT) {
        ui_pages_solve_set_status("");
    }

    if (s_last_biz == 4004) {
        char server_msg[128] = { 0 };
        if (nr_json_get_string_trunc(s_last_reply, s_last_reply_len,
                                     "server_msg", server_msg, sizeof(server_msg)) > 0) {
            ui_toast(server_msg);
        } else {
            ui_toast("还没设置好学段，请用配套工具写入设备档案");
        }
        return;
    }
    if (s_last_biz != 0) {
        /* 提交态兜底：失败时页面还停在拍照页（覆盖遮罩一直在 → 画面冻结 +
         * 提示「正在识别，稍等一下」）。成功路径走 go(SOLVE_RESULT) 离页，
         * 由 ui_pages_camera_leave() 复位；失败分支在拍照页就到此为止，
         * 所以在这里复位，人能接着按快门重拍。 */
        if (s_current == PAGE_CAMERA) {
            ui_pages_camera_set_busy(0);
        }
        if (net_clock_is_unverified()) {
            ui_show_friendly_error(ERR_CLOCK_NEED_SYNC);
            return;
        }
        if (s_last_biz == 5001) {
            ui_show_friendly_error(ERR_SERVER_5001);
            return;
        }
        if (s_last_biz < 0) {
            ui_toast("设备未联网，请检查网络连接");
            return;
        }
        if (net_classify_result(s_last_biz) == NET_RESULT_DROP) {
            if (s_last_biz == NET_BIZ_ASR_FAILED) {
                ui_show_friendly_error(ERR_ASR_4003);
            } else if (s_last_biz == NET_BIZ_QUOTA) {
                ui_show_friendly_error(ERR_QUOTA_4291);
            } else {
                ui_toast("本次提问未成功，请重试");
            }
            return;
        }
        ui_toast("网络请求失败，请重试");
        return;
    }

    static nr_solve_result_t res;  /* 3KB+，放静态区避免压 UI 任务的 8KB 栈 */
    if (nr_parse_solve_result(s_last_reply, s_last_reply_len, &res) == 0 &&
        res.status[0] != '\0') {
        bool from_card = s_voice_is_card || (strcmp(res.context_page, "card") == 0);
        bool from_result = (strcmp(res.context_page, "result") == 0);
        if (strcmp(res.context_page, "voice") == 0 || from_card || from_result) {
            /* 卡片追问也用气泡对话页展示（不再塞进粗糙的解题结果页）。
             * 卡片问答就是答疑 —— 和普通语音问答同一条路，没有「答对」这回事
             * （已学由翻看答案单独记，与问答解耦）。 */
            if (from_card) {
                s_voice_is_card = false;
                s_voice_card_id[0] = '\0';
                ui_voice_chat_clear();
            }
            if (res.transcript[0] != '\0') {
                ui_voice_chat_add_question(res.transcript);
            }
            ui_voice_chat_add_answer(res.display_markdown);
            ui_voice_chat_set_status("");
            if (s_current != PAGE_VOICE) {
                ui_router_go(PAGE_VOICE);
            }
        } else if (s_identify_pending) {
            /* 识物：结果页切「识别结果」模式，不再带「还有哪里没想明白？」和
             * 「口述你的思路」—— 识物只要答案，不追问（用户 2026-12-16 指出）。 */
            ui_pages_set_solve_result(res.display_markdown, "");
            ui_pages_set_result_identify(true);
            ui_router_go(PAGE_SOLVE_RESULT);
            s_solve_from_card = false;
            s_identify_pending = false;
        } else {
            ui_pages_set_solve_result(res.display_markdown, res.feynman_question);
            ui_pages_set_result_identify(false);
            ui_router_go(PAGE_SOLVE_RESULT);
            s_solve_from_card = false;
        }

        if (res.has_audio && res.audio_url[0] != '\0') {
            ui_router_set_voice_status(UI_VOICE_STATE_FETCHING);
            ui_audio_post_to_net(res.audio_url, res.audio_urls);
        }
    } else {
        ui_toast("回复没读出来，请再问一次");
    }
}

const char *ui_router_last_reply(uint32_t *out_len)
{
    if (out_len != NULL) {
        *out_len = s_last_reply_len;
    }
    return s_last_reply;
}

/* ===================== 学科卡片包（doc/04 §四） ===================== */

void ui_router_handle_cards(card_pack_t *pack, int rc)
{
    if (s_cards != NULL) {
        ui_pages_set_cards(NULL);
        heap_caps_free(s_cards);
        s_cards = NULL;
    }
    if (pack == NULL) {
        ui_toast("学科包打不开，请稍后重试");
        return;
    }
    if (rc < 0 || pack->count <= 0) {
        heap_caps_free(pack);
        if (rc == CARDS_ERR_KEY) {
            ui_toast("学科包不是这台设备下的，请重新同步");
        } else if (rc == CARDS_ERR_NOTFOUND) {
            ui_toast("学科包还没下载好，请重新同步");
        } else {
            ui_toast("学科包打不开，请稍后重试");
        }
        return;
    }
    s_cards = pack;
    ui_pages_set_cards(s_cards);
    ui_router_go(PAGE_CARD_STUDY);
}

/* ===================== 设备接入状态（自动登记，doc/04 §1.2） ===================== */

void ui_router_set_pair_state(int state)
{
    s_pair_state = state;
    ui_pages_set_pair_state(state);

    if (state == UI_PAIR_STATE_READY) {
        ui_paired_refresh();
        if (s_current == PAGE_OOBE) {
            ui_router_go(PAGE_HOME);
        }
    }
}

void ui_router_set_voice_status(int state)
{
    ui_pages_set_voice_status(state);

    const char *txt = "";
    if (state == UI_VOICE_STATE_FETCHING) {
        txt = "正在获取语音…";
    } else if (state == UI_VOICE_STATE_PLAYING) {
        txt = "正在播报…";
    } else if (state == UI_VOICE_STATE_FAILED) {
        txt = "语音获取失败，请稍后重试";
    }
    ui_voice_chat_set_status(txt);
}
