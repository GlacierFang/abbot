/*
 * ui_router.cpp —— 页面路由 + 浮层优先级 + 六手势宪法落地
 *
 * 契约来源: abbot/doc/03 §三 浮层优先级 / §3.2 六手势宪法 / §五 页面状态。
 *
 * 铁律:
 *   - 长按 600ms 的判定只由 HAL 做, 本文件只消费 HAL 交来的 GESTURE_LONG。
 *   - 语音一律从页面操作菜单进入, 长按全局唯一含义是"退出"。
 *   - 阅读模块内全局屏蔽录音浮层 (doc/07)。
 *   - 提醒弹窗短按关闭并恢复原页, 长按忽略。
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
#include "ui_shutdown.h"
#include "ui_weather.h"
#include "wifi_model.h"
#include "voice_capture.h"
#include "ui_voice_chat.h"

#include "hal_interfaces.h"   /* 背光、音频（Arduino.h 也从这里进来） */
#include "esp_heap_caps.h"    /* 卡片集在 PSRAM（见 tasks.cpp 的分配点） */

static ui_page_t s_current = PAGE_OOBE;
/*
 * 键盘页的来源：true = 从番茄钟页进（输自定义时长），false = 从 Wi-Fi 扫描页进（输密码）。
 *
 * 两边共用同一个键盘页，但**确认后的落地完全不同** —— 必须记住是从哪进来的。
 */
static bool s_keyboard_from_pomodoro = false;
/*
 * 从数字键盘**回**番茄钟页时为 true —— 那次进页面**不重置**时长
 * （刚设好的分钟数不能被冲回默认 25）。
 */
static bool s_keyboard_return_to_pomodoro = false;
static ui_book_page_t s_current_book = PAGE_BOOKSHELF;
static bool s_in_book = false;

/* 浮层可见状态, 索引即优先级(高->低) */
static bool s_overlay_visible[OVERLAY_COUNT] = {false, false, false};

/*
 * 提示条（OVERLAY_TOAST）的自动隐藏 —— 契约写明是「底部 **2 秒**提示条」
 * (include/ui_router.h OVERLAY_TOAST)。
 *
 * 之前只 push 不隐藏：提示条一旦出现就永远留在屏上，
 * 而 ui_router_handle_gesture() 规定「toast 在屏时不响应手势」→
 * **一次提示之后设备就再也不响应摇杆**（真机同样中招，不是模拟屏的问题）。
 */
#define TOAST_AUTO_HIDE_MS 2000
static uint32_t s_toast_shown_at = 0;

/* 本题会话号计数器（doc/05 §5.1：每题唯一，同题追问沿用同一个） */
static uint32_t s_session_seq = 0;

/* 从页面操作菜单进入语音录音（doc/03 §3.1 的进入方式） */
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

/* 是否已登记（读 /config/profile.json）：未登记时端云功能给温和提示，
 * 本地页（番茄钟/设置/书架/课表）照常可用。 */
static int s_paired = 0;

/* 网络状态快照（Wi-Fi / SSID / 电量）—— 供「拍题导学」判「有没有网」用。
 * 与顶栏同一份口径（顶栏显示连没连，这里就按连没连）。 */
static net_device_status_t s_net_status = { WIFI_STATE_DISCONNECTED, { 0 }, -1 };
/* 已看过的 Wi-Fi 连接结果序号 —— 用来发现「刚刚连上」并跳首页。 */
static uint32_t s_wifi_result_seq = 0;

/* 设备接入状态（自动登记，doc/04 §1.2）：由网络任务经队列投来。 */
static int s_pair_state = UI_PAIR_STATE_NONE;

/* 已载入的学科卡片集（网络任务解好的明文，堆内存 —— 所有权在本层）。 */
static card_pack_t *s_cards = NULL;

/* ===================== 天气与城市（doc/05 §5.2） ===================== */

/* 心跳节奏：开机先来一次（拿到天气），之后每 10 分钟一次。 */
#define UI_HB_FIRST_DELAY_MS   15000u
#define UI_HB_INTERVAL_MS      600000u
/* 网络队列满时的重试间隔 */
#define UI_HB_RETRY_MS           5000u
/* 设完城市后的追一次心跳：服务端 ≤30 秒才重新抓天气，这里 60 秒后再问一次。 */
#define UI_HB_FOLLOWUP_MS       60000u

static uint32_t s_hb_due_ms = 0;      /* 下一次心跳的到期时刻 */
static uint32_t s_hb_gap_ms = UI_HB_INTERVAL_MS;
static int  s_hb_followups = 0;       /* 还剩几次「短间隔」心跳 */
static bool s_hb_started = false;

/* 天气状态：在线读数 / 本地快照 / 状态 */
static nr_weather_t s_weather_live;
static nr_weather_t s_weather_cached;
static ui_weather_state_t s_weather_state = UI_WX_NONE;
static bool s_weather_cache_valid = false;
static bool s_weather_cache_written = false;
static char s_weather_cache_text[UI_WEATHER_TEXT_MAX];  /* 已写进卡里的内容 */
static int  s_weather_cache_temp = 0;

/* 当前城市（上报用的英文地名）与同步标志 */
static char s_city_current[UI_DATA_CITY_MAX];
static bool s_city_synced = false;

/* 读登记标志（定义在“页面动作”段） */
static void ui_paired_refresh(void);

/* 前置声明（定义在下面的“天气与城市”段）——
 * 必须放在使用点之前：ui_weather_handle_reply() 内部会调它们。 */
static void ui_weather_save_cache(const nr_weather_t *w);
static void ui_weather_refresh_display(void);
static void ui_status_refresh(void);
static void ui_heartbeat_post(void);

/**
 * 投递一次语音播报请求（L-2 音频通道）：把服务端给的完整音频 URL 交给网络任务。
 *
 * UI 核只投递，不下载、不落盘、不等播放 —— 全程不卡界面（验收 ③）。
 * 下载 → 落 TF 卡临时文件 → 投音频任务播，都在网络任务里做；
 * 播完音频任务回报 kind=7，UI 删掉临时文件（口径 7：播完即删）。
 *
 * F4-5：请求带上**语音代次** —— 用户在这期间若抢占了语音（长按录音 /
 * 发起新提问），这一段语音就作废（不播、不报错、不重试）。
 */
static void ui_audio_post_to_net(const char *audio_url)
{
    if (audio_url == NULL || audio_url[0] == '\0') {
        return;
    }
    net_request_t req = {};
    req.op = NET_OP_AUDIO;
    req.voice_gen = hal_voice_gen_get();
    snprintf(req.audio_url, sizeof(req.audio_url), "%s", audio_url);
    if (hal_net_request_queue() == NULL ||
        xQueueSend(hal_net_request_queue(), &req, 0) != pdTRUE) {
        /* 网络队列满：这次不播（不排队不补传，用户可以再问一次） */
        ui_toast("语音暂时没准备好，请再问一次");
    }
}

/* ===================== 天气与城市（doc/05 §5.2） ===================== */

/**
 * 心跳（bootstrap）应答的识别与处理。
 *
 * **为什么靠 `weather` 字段识别**：net 层只有一条回包通路（kind=2），
 * 拍题应答与心跳应答都走它。心跳应答顶层必有 `weather` 字段
 * （doc/05 §5.2），拍题应答没有 —— 这是唯一可靠的区分方式。
 *
 * 心跳失败时 net 层会造一份带 `offline` 标记的空应答（见 net_dispatch.c），
 * 固件据此切到 TF 卡上的本地快照兜底。
 */
static void ui_weather_handle_reply(const char *payload, uint32_t len)
{
    bool offline = (nr_json_get_bool(payload, len, "offline", false) != 0);
    nr_weather_t w;
    memset(&w, 0, sizeof w);
    nr_parse_weather(payload, len, &w);

    if (offline) {
        /* 没连上服务端：本地有快照就显示快照（标明是缓存），没有就空态 */
        s_weather_state = s_weather_cache_valid ? UI_WX_CACHE : UI_WX_NONE;
    } else if (w.valid) {
        s_weather_live = w;
        s_weather_state = UI_WX_LIVE;
        ui_weather_save_cache(&w);
    } else {
        /* 服务端回了但暂时没数据（空对象 / 缺字段）—— 同一个空态，不当故障 */
        s_weather_state = UI_WX_EMPTY;
    }
    ui_weather_refresh_display();
}

/** 心跳应答（含 `weather` 字段）？ */
static bool ui_reply_is_weather(const char *payload, uint32_t len)
{
    if (payload == NULL || len == 0) {
        return false;
    }
    const char *obj = NULL;
    size_t obj_len = 0;
    return nr_json_get_object(payload, len, "weather", &obj, &obj_len) == 0;
}

/* ---- 天气状态的读写 ---- */

/** 把最近一次在线读数落盘（TF 卡 /cache/weather.json）：离线时的兜底快照。 */
static void ui_weather_save_cache(const nr_weather_t *w)
{
    if (w == NULL || !w->valid) {
        return;
    }
    /* 内容没变就不写（避免反复磨卡） */
    char text[UI_WEATHER_TEXT_MAX];
    snprintf(text, sizeof(text), "%s", w->text);
    if (s_weather_cache_written && strcmp(s_weather_cache_text, text) == 0 &&
        s_weather_cache_temp == w->temp) {
        return;
    }
    /* 天气描述来自服务端（中文短语），不含引号与控制字符 */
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

/** 读本地天气快照（离线兜底）。 */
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

/**
 * 顶栏三格：天气 / Wi-Fi / 电量（doc/03 §二 三区骨架）。
 *
 * 三格都不是页面级信息 —— 天气来自服务端心跳，Wi-Fi 与电量来自设备自身，
 * 所以全局只有这一份，切页时不用补写。电量与 Wi-Fi 状态由网络任务采集
 * （电量走 I2C，与摄像头共用总线，不能在 UI 核读），UI 只读快照。
 */
static void ui_status_refresh(void)
{
    char wx[64];
    char wifi[64];
    static net_device_status_t s_status_st = { WIFI_STATE_DISCONNECTED, { 0 }, -1 };
    net_device_status_t st = s_status_st;

    ui_weather_display_text(s_weather_state, &s_weather_live, &s_weather_cached,
                            wx, sizeof(wx));

    /* 撞上网络任务在写时沿用上一份 —— 半截快照不上屏 */
    if (!net_get_device_status(&st)) {
        st = s_status_st;
    } else {
        s_status_st = st;
        s_net_status = st;
    }
    wifi_model_format_chip(wifi, sizeof(wifi), st.wifi_state, st.ssid);

    ui_pages_set_status(wx, wifi, st.battery_soc);
}

/** 刷新天气文案（顶栏左格）。 */
static void ui_weather_refresh_display(void)
{
    /* 顶栏左格就是天气 —— 心跳一更新就跟着换 */
    ui_status_refresh();
}

/* ---- 城市 ---- */

/** 把城市写进 net 层缓存（经网络队列，跨核不乱写共享内存）。
 *
 * `code` 是城市行政区划码（L-4b，可选）：城市名 + 码一起上报，
 * 服务端按码取坐标（覆盖全部 361 城）；码为空 = 只报名字（老行为）。 */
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
        /* 网络队列满：下次心跳前再试一次 */
        s_city_synced = false;
    }
}

/** 把 TF 卡上保存的城市灌进 net 层缓存（开机 / 重启后恢复）。 */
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
        return;   /* 还没设置过城市 */
    }
    /* 城市码（L-4b）：老卡上没有这个字段 → 空串（服务端按名字取坐标，零退化）。 */
    ui_data_city_code_get(code, sizeof(code));
    s_city_synced = true;

    /* 落盘值有两种可能：
     *   - 新版：中文名（「北京」「石家庄」…）—— 标准城市库里的名字，逐字一致；
     *   - 旧版：英文地名（「Beijing」）—— 老固件只写过 12 个，按兼容表反查回中文名。
     *
     * 上报值：**中文名 + 行政区划码**（L-4b）—— 服务端按码取坐标，
     * 覆盖全部 361 城（含台湾 22 条，码原样上报）。
     * 口径统一成「显示名 = 落盘名 = 上报名 = 中文名」：
     * 不再有「只有 12 个城市报英文名」的分叉（L-4b 之前的旧世界）。 */
    const char *zh = city;
    const ui_city_alias_t *legacy = ui_weather_city_find_by_wire(city);
    if (legacy != NULL) {
        zh = legacy->zh;
    }
    snprintf(s_city_current, sizeof(s_city_current), "%s", zh);
    ui_city_post_to_net(zh, code);
    /* 设置页右侧显示中文名 */
    ui_pages_set_city_label(zh);
}

/* ---- 心跳 ---- */

/** 投递一次心跳（bootstrap）：天气、课表、待同步清单都靠它。 */
static void ui_heartbeat_post(void)
{
    net_request_t req = {};
    req.op = NET_OP_BOOTSTRAP;
    if (hal_net_request_queue() == NULL ||
        xQueueSend(hal_net_request_queue(), &req, 0) != pdTRUE) {
        /* 网络忙：下个周期再试（不弹提示，后台同步不打扰用户） */
        s_hb_due_ms = (uint32_t)millis() + UI_HB_RETRY_MS;
    }
}

/* ===================== 浮层 ===================== */

static void ui_overlay_sync_visibility(void)
{
    /* 高优先级浮层出现时, 低优先级必须让位 */
    int i;
    for (i = OVERLAY_COUNT - 1; i >= 0; i--) {
        if (s_overlay_visible[i]) {
            break;
        }
    }
    /* i 是当前最高优先级的可见浮层; 比它低的全部隐藏 */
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
    /* 录音浮层在阅读模块里被屏蔽 */
    if (overlay == OVERLAY_RECORDING && s_in_book) {
        return ui_overlay_top();
    }
    /*
     * 提示卡片打断录音（doc/03 §3.1）：
     * 录音一律丢弃（离线队列已按 2026-11-26 决定删除，不再自动存起来等补传）。
     * 这里只置标志，实际释放缓冲在 Core 0 完成（UI 核不碰 PSRAM）。
     */
    if (overlay == OVERLAY_REMINDER) {
        voice_capture_interrupt();
    }
    s_overlay_visible[overlay] = true;
    /* 提示条：记下出现时刻，2 秒后由 ui_router_tick() 自动收起 */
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
        /*
         * 切页必须把**上一页藏起来**。
         *
         * 不藏的话，页面根对象会一层层叠着（全部建好、只改 HIDDEN 标志），
         * 而**页号大的画在上面** —— 于是「番茄钟（10）长按退出回首页（0）」
         * 看到的还是番茄钟。2026-12-07 在 host 上复现过（真机未接入，没被发现）。
         */
        lv_obj_add_flag(ui_page_root(s_current), LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_t *root = ui_page_root(page);
    if (root == NULL) {
        return;
    }
    lv_obj_clear_flag(root, LV_OBJ_FLAG_HIDDEN);
    /* 切页时关掉浮层, 提醒弹窗除外 —— 它要保留到用户短按关闭 */
    s_overlay_visible[OVERLAY_RECORDING] = false;
    s_overlay_visible[OVERLAY_TOAST] = false;
    ui_overlay_sync_visibility();
    s_current = page;
}

void ui_router_go(ui_page_t page)
{
    /* 离开拍题页 → 关掉取景预览（不再取帧，不耗电，F4-1） */
    if (s_current == PAGE_CAMERA && page != PAGE_CAMERA) {
        ui_pages_camera_leave();
    }
    ui_show_page(page);
    ui_pages_cursor_reset(page);
    switch (page) {
    case PAGE_POMODORO:
        /*
         * 真正进入番茄钟 → 重置时长（默认 25、不记忆）。
         *
         * 但从**数字键盘**输完时长回来时**不能**重置 —— 那会把刚设好的
         * 分钟数冲回 25（产品定：自定义完回页面，再短按开始）。
         */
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
        /* 学科包列表是**真实**已下载的包 —— 进页时重新读一遍卡 */
        ui_pages_refresh_subject_list();
        break;
    case PAGE_OTA:
        /* 固件升级页正文是真实状态 —— 进页时立刻刷新一次 */
        ui_ota_page_refresh();
        break;
    case PAGE_WIFI_SCAN:
        /* 进页就请求一次真扫描（真正的扫描在网络任务里做，UI 不阻塞） */
        ui_pages_wifi_scan_enter((uint32_t)millis());
        break;
    case PAGE_CAMERA:
        /* F4-1：进拍题页 → 打开取景预览 */
        ui_pages_camera_enter();
        break;
    case PAGE_CITY:
        /* 候选城市列表：光标复位（从第一项开始） */
        ui_pages_city_enter();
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
        /* 书架内容来自 TF 卡，进页时重新读一遍 */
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

/** 读登记标志（/config/profile.json）。读不到就按未登记处理。 */
static void ui_paired_refresh(void)
{
    int paired = 0;
    if (ui_data_read_paired(&paired) == UI_DATA_OK) {
        s_paired = paired;
    } else {
        s_paired = 0;
    }
    /*
     * 「已接入」的真相源是 **NVS 里有没有 device_secret**（自动登记写入，
     * doc/04 §1.2），不是 TF 卡上 profile.json 的 paired 字段 ——
     * 那张卡可能压根没有这个字段（空白卡自愈生成的那份就没有）。
     * 所以取两者的「或」：只要网关注册成功过，就算已接入，
     * 不然首页的「拍题导学」会一直误报「还没连上学习助手」。
     */
    if (s_pair_state == UI_PAIR_STATE_READY) {
        s_paired = 1;
    }
}

/**
 * 页面级「确定」动作（doc/03 §三 仲裁表的短按列）。
 *
 * 只有**已有真实实现**的入口才跳转；尚未打通的入口给一句温和提示，
 * 不用假动作糊弄过去。
 */
static void ui_page_action(ui_page_t page)
{
    /* 首页是二维宫格 —— 光标不走列表, 取格子索引 */
    int idx = (page == PAGE_HOME) ? ui_pages_home_index() : ui_pages_cursor_index(page);
    switch (page) {
    case PAGE_CAMERA: {
        /* 短按 = 拍照：投递抓拍请求（UI 核 → 相机任务，doc/02 §4.2） */
        char sid[32];
        /*
         * F4-5：新提问 = 用户抢占语音通道 —— 上一段的 AI 语音作废
         *（正在播的让位、正在下的丢弃），不报错、不重试。
         */
        hal_voice_gen_bump();
        ui_router_set_voice_status(UI_VOICE_STATE_NONE);
        s_session_seq++;
        snprintf(sid, sizeof(sid), "sess_%u", (unsigned)s_session_seq);
        /* 当前卡片上下文（doc/05 §5.1）：拍题时对齐学生屏幕上正在看的那张卡。
         * 没有打开学科包时这两个值是空串，服务端据此退化为纯画面讲解。 */
            /* 识别中 → 不重复拍照（连按就是连发请求） */
            if (ui_pages_camera_is_busy()) {
                ui_toast("正在识别，稍等一下");
                break;
            }
        if (hal_photo_request_submit(sid, 1, 0,
                                     ui_pages_current_pack_id(),
                                     ui_pages_current_card_id()) == HAL_OK) {
            ui_toast("拍照成功，正在解题");
            /* 常驻的「正在识别题目…」—— 原来只有一条 2 秒提示条，
               它一消失画面就和没按过一样，用户只看到「按了没反应」。 */
            ui_pages_camera_set_busy(1);
        } else {
            ui_toast("相机未准备好，请稍后重试");
        }
        break;
    }
    case PAGE_HOME:
        switch (idx) {
        case 0:
            /* 拍题导学要靠云端解题：没登记时先给一句温和提示 */
            if (!s_paired) {
                char ssid[33] = { 0 };
                if (net_wifi_get_saved_ssid(ssid, sizeof ssid) && ssid[0] != '\0') {
                    ui_toast("学习助手未连接，正在自动重试");
                } else {
                    ui_toast("设备未联网，请先连接网络");
                }
                break;
            }
            /* F2-3 产品定（2026-12-07）：**先联网** —— 没网不进相机页。
               （原来只查「是否登记」：已登记但此刻离线也会进相机页，
                 拍完照样解不了题，白白让用户举着手机。） */
            if (s_net_status.wifi_state != WIFI_STATE_CONNECTED) {
                ui_toast("设备未联网，请先连接网络");
                break;
            }
            ui_router_go(PAGE_CAMERA);
            break;
        case 2: ui_router_go(PAGE_SUBJECT_LIST); break;
        case 3: ui_router_go_book(PAGE_BOOKSHELF); break;
        case 4: ui_router_go(PAGE_POMODORO); break;
        case 5: ui_router_go(PAGE_SETTINGS); break;
        /* 语音提问 —— **先进语音问答页**，在那页里再说话（2026-12-09）。
           原来这里一按就弹录音条：底下还是首页六宫格，用户既不知道
           「现在在问什么」，也不知道问完去哪看答案。 */
        case 1: ui_router_go(PAGE_VOICE); break;
        default: break;
        }
        break;
    case PAGE_SETTINGS:
        /* 调档模式里：短按 = 完成（退出模式） */
        if (ui_pages_settings_adjust_active() != 0) {
            ui_pages_settings_adjust_mode(0);
            break;
        }
        switch (idx) {
        case 0: ui_router_go(PAGE_WIFI_SCAN); break;
        case 3: ui_router_go(PAGE_OTA); break;
        /* F9-2：音量 / 屏幕亮度用左右键调节
           （F8-1：原「专注时长」已迁进番茄钟页，这里不再有它） */
        /* 音量 / 屏幕亮度：短按进入调档模式（上下调档，短按完成） */
        case 1: ui_pages_settings_adjust_mode(1); break;
        case 2: ui_pages_settings_adjust_mode(2); break;
        /* 「设备信息」：设备编号 + 固件版本 + 机型（报障要报设备编号，
           而它原来在界面上根本看不到）。
           「电池与省电」已删除（2026-12-11）—— 电量与顶栏重复、
           省电策略是硬编码的调不了。删除后下面几项的序号整体前移一位。 */
        case 4: ui_router_go(PAGE_DEVICE_INFO); break;
        /* 「所在城市」：进候选城市列表（doc/05 §5.2）
           F8-1：「专注时长」迁走后，城市项从第 8 项变成第 7 项。 */
        case 5: ui_router_go(PAGE_CITY); break;
        /* 「关机」：短按进入待确认态；再短按一下 = 取消（doc/02 §3.6） */
        case 6:
            if (ui_shutdown_armed()) {
                ui_shutdown_cancel();
            } else {
                ui_shutdown_request();
            }
            break;
        default: ui_toast("该功能尚未开放"); break;
        }
        break;
    case PAGE_POMODORO:
        /*
         * 短按 = 选中光标所在项（产品定 2026-12-08，A2 方案）。
         *
         * 列表项：15 分钟 / 25 分钟 / 45 分钟 / 自定义 / 开始。
         * 「自定义」返回 1 → 路由层切到数字键盘页。
         * 「开始」在跑着/暂停时 = 暂停/继续（时长锁着，不许改）。
         */
        {
            int idx = ui_pages_cursor_index(s_current);
            if (ui_pages_pomodoro_select_item(idx) == 1) {
                /* 进数字键盘输自定义时长（产品定：走虚拟键盘 A 方案） */
                s_keyboard_from_pomodoro = true;
                ui_pages_keyboard_enter_digits("输入分钟数", (uint32_t)millis());
                ui_router_go(PAGE_KEYBOARD);
            }
        }
        break;
    case PAGE_CITY:
        /* 短按：省层级 → 进该省的市列表；市层级 → 确认选中的城市
         *       （落盘 TF 卡 + 写进 net 层缓存，随心跳上报） */
        {
            if (ui_pages_city_select() == 0) {
                break;   /* 刚进了市列表，还没选完 */
            }
            const char *zh = ui_pages_city_selected_name();
            const char *code = ui_pages_city_selected_code();
            if (zh == NULL) {
                ui_toast("未找到可选城市");
                break;
            }
            /* 上报值（L-4b）：**中文名 + 行政区划码**。
             * 服务端按码取坐标 → 全部 361 城（含 349 个原先查不到的城市、
             * 以及台湾 22 条的第三方 id）都能拿到当地天气。
             * 老服务端只认英文名 → 仍保留英文别名的上报值（零退化）。 */
            const char *alias_en = ui_weather_city_wire_for(zh);
            const char *report = (alias_en != NULL) ? alias_en : zh;
            /* 校验能不能直接给服务端用（不是经纬度，是地名） */
            if (ui_weather_validate_city(report) != 0) {
                ui_toast("城市名不可用");
                break;
            }
            /* 先落盘（离线兜底 + 重启后还在），再上报。
             * 落盘：中文名 + 行政区划码（读-改-写，不覆盖专注时长）。 */
            if (ui_data_city_set_ex(zh, code) != UI_DATA_OK) {
                ui_toast("保存失败，请稍后重试");
                break;
            }
            snprintf(s_city_current, sizeof(s_city_current), "%s", report);
            s_city_synced = true;
            ui_city_post_to_net(report, code);
            ui_pages_set_city_label(zh);
            /* 立刻发一次心跳：服务端 ≤30 秒后重新抓取该城市天气 */
            s_hb_followups = 1;
            s_hb_due_ms = (uint32_t)millis() + 1000;
            ui_heartbeat_post();
            ui_toast("已保存，稍后显示当地天气");
            ui_router_go(PAGE_SETTINGS);
        }
        break;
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
            /*
             * 打开学科包：卡片解密在**网络任务**里做（设备密钥只在 NVS），
             * 这里只发请求，解完经 kind=6 投回来再跳翻卡页。
             */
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
        /* F6-1：没有卡片时这一页只有空状态，菜单项没画出来 ——
           短按不该触发「翻面 / 语音追问」（也没有卡片可追问）。 */
        if (ui_pages_card_count() <= 0) {
            break;
        }
        switch (idx) {
        case 0:
            /* 短按 = 翻面（正面题干 ↔ 背面答案） */
            ui_pages_show_card(ui_pages_card_index(), !ui_pages_card_answer_shown());
            break;
        case 1:
            /* 语音追问这题 —— 带上学科包与卡片号，云端才知道在问哪张卡 */
            ui_voice_enter("CARD", ui_pages_current_pack_id(),
                           ui_pages_current_card_id());
            break;
        default:
            break;
        }
        break;
    case PAGE_SOLVE_RESULT:
        /* 菜单项「口述你的思路」 */
        ui_voice_enter("RESULT", "", "");
        break;
    case PAGE_VOICE:
        /* 语音问答页：短按 = 开始说话（长按退出） */
        ui_voice_enter("VOICE", "", "");
        ui_voice_chat_set_status("正在思考...");
        break;
    case PAGE_DEVICE_INFO:
        /* 设备信息页：短按 = 回设置页（长按退出） */
        ui_router_go(PAGE_SETTINGS);
        break;
    case PAGE_WIFI_SCAN:
        /* 短按：选中热点 →（加密的）进键盘输密码；（开放的）直接连 */
        ui_pages_wifi_scan_action((uint32_t)millis());
        break;
    case PAGE_KEYBOARD:
        /* 短按：输入字符 / 触发功能键；「确认」→ 各自落地 */
        ui_pages_keyboard_action((uint32_t)millis());
        if (ui_pages_keyboard_confirmed()) {
            if (s_keyboard_from_pomodoro) {
                /* 自定义番茄时长：分钟数回番茄钟页（产品定：输完回页面，再短按开始） */
                int minutes = atoi(ui_pages_keyboard_text());
                s_keyboard_from_pomodoro = false;
                ui_pages_keyboard_leave();
                /*
                 * 输的值超出 5~60 会被夹到边界 —— **必须说明**。
                 * 静默改掉的话，用户看到自己选的 1 分钟变成 5 分钟，
                 * 只会以为设备算错了（这正是用户报的现象）。
                 */
                if (minutes > 0 && minutes < ui_pages_pomodoro_min_range()) {
                    ui_toast("番茄钟最短 5 分钟");
                } else if (minutes > ui_pages_pomodoro_max_range()) {
                    ui_toast("番茄钟最长 60 分钟");
                }
                ui_pages_pomodoro_set_custom(minutes);
                /* 回番茄钟时**不重置**时长（否则刚设的分钟数会丢） */
                s_keyboard_return_to_pomodoro = true;
                ui_router_go(PAGE_POMODORO);
            } else {
                /* 输 Wi-Fi 密码 → 回去发起连接 */
                const char *pwd = ui_pages_keyboard_text();
                ui_pages_wifi_scan_connect(ui_pages_keyboard_target(), pwd, (uint32_t)millis());
                ui_pages_keyboard_leave();
                ui_router_go(PAGE_WIFI_SCAN);
            }
        }
        break;
    case PAGE_OTA:
        /* 短按 = 检查更新：UI 只发请求，实际网络活儿由网络任务做（doc/04） */
        {
            net_request_t req = {};
            req.op = NET_OP_OTA_CHECK;
            if (hal_net_request_queue() == NULL ||
                xQueueSend(hal_net_request_queue(), &req, 0) != pdTRUE) {
                ui_toast("网络未准备好，请稍候");
            } else {
                ui_toast("正在检查更新");
            }
        }
        break;
    default:
        break;
    }
}

/** 方向键：列表页移动光标；解析结果页滚动正文（doc/03 §三）。 */
static void ui_page_nav(ui_page_t page, int delta)
{
    if (page == PAGE_HOME) {
        /* 首页宫格: 上下换行 */
        ui_pages_home_move(0, delta);
        return;
    }
    if (page == PAGE_SOLVE_RESULT) {
        ui_pages_solve_scroll(delta);
        return;
    }
    if (page == PAGE_VOICE) {
        /* 语音问答页：上下 = 翻对话记录（对话长了要能往上翻） */
        ui_voice_chat_scroll(delta);
        return;
    }
    if (page == PAGE_WIFI_SCAN) {
        /* Wi-Fi 格子页：上下 = 换行（热点 + 重新扫描） */
        ui_pages_wifi_scan_move(delta);
        return;
    }
    if (page == PAGE_KEYBOARD) {
        /* 键盘：上下换行 */
        ui_pages_keyboard_move(0, delta, (uint32_t)millis());
        return;
    }
    if (page == PAGE_CITY) {
        /* 城市列表：上下移动光标（列表自己管滚动） */
        ui_pages_city_move(delta);
        return;
    }
    if (ui_pages_grid_cols(page) > 0) {
        /* 格子页：上下 = 换行（设置页在调档模式里则是调档） */
        if (page == PAGE_SETTINGS && ui_pages_settings_adjust_active() != 0) {
            ui_pages_settings_adjust(delta);
            return;
        }
        ui_pages_grid_move(page, 0, delta);
        return;
    }
    ui_pages_cursor_move(page, delta);
}

/**
 * 左右键：设置页调专注时长；其它页面的左右暂不作用途。
 * 不新增手势 —— 四向导航里左右本来就是「减/加」。
 */
static void ui_page_side(ui_page_t page, int delta)
{
    if (page == PAGE_HOME) {
        /* 首页宫格: 左右换列 */
        ui_pages_home_move(delta, 0);
        return;
    }
    if (page == PAGE_KEYBOARD) {
        /* 键盘：左右换列 */
        ui_pages_keyboard_move(delta, 0, (uint32_t)millis());
        return;
    }
    if (page == PAGE_CITY) {
        /* 城市格子页：左右 = 行内移动 */
        ui_pages_city_move_col(delta);
        return;
    }
    if (page == PAGE_WIFI_SCAN) {
        /* Wi-Fi 格子页：左右 = 行内移动 */
        ui_pages_wifi_scan_move_col(delta);
        return;
    }
    if (page == PAGE_SETTINGS) {
        /* 格子化之后左右 = 行内移动；
           F9-2 的调档改成「短按进入该格 → 上下调档 → 短按完成」。 */
        if (ui_pages_grid_cols(page) > 0) {
            ui_pages_grid_move(page, delta, 0);
            return;
        }
        return;
    }
    if (ui_pages_grid_cols(page) > 0) {
        /* 格子页：左右 = 行内移动 */
        ui_pages_grid_move(page, delta, 0);
        return;
    }
    if (page == PAGE_POMODORO) {
        /* 番茄钟页改成了**列表**（15/25/45/自定义）—— 左右键无用途。
           上下选行、短按确认（在手势分发处处理）。 */
        return;
    }
    if (page == PAGE_CARD_STUDY) {
        /* 左右键：上一张 / 下一张卡片（doc/03 §四 手势表）。
           翻到下一张时回到正面 —— 上一张的答案没必要留着。 */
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

/** 调背光（阅读页上下键用）。 */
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
            /* 宵禁 / 每日上限：被锁就不进入阅读（doc/07 §2.4） */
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
        /* 长按退出在主分支里统一处理 */
        break;
    }
}

/* ===================== 手势 ===================== */

static void ui_handle_recording_gesture(ui_gesture_t gesture)
{
    switch (gesture) {
    case GESTURE_CLICK:
        /* 短按结束并提交（doc/03 §3.1）：落盘与投递在 Core 0 完成。 */
        voice_capture_stop();
        ui_overlay_pop(OVERLAY_RECORDING);
        break;
    case GESTURE_UP:
        /* 上推取消：不落盘、不入队 */
        voice_capture_cancel();
        ui_overlay_pop(OVERLAY_RECORDING);
        break;
    case GESTURE_LONG:
        /* 长按等同于取消 */
        voice_capture_cancel();
        ui_overlay_pop(OVERLAY_RECORDING);
        break;
    default:
        break;
    }
}

/**
 * 从页面操作菜单进入语音录音（doc/03 §3.1 的进入方式）。
 *
 * 三个入口共用这一处：首页「语音提问」、解析页「口述你的思路」、卡片页「语音追问这题」。
 * UI 核只置意图标志并推浮层 —— 采集、落盘、投递都在 Core 0（不阻塞 UI）。
 */
static void ui_voice_enter(const char *page, const char *pack_id, const char *card_id)
{
    /* 阅读模块内全局屏蔽录音（doc/07 §一）—— 这里再兜一道底。 */
    if (s_in_book) {
        return;
    }
    voice_context_t ctx = {};
    snprintf(ctx.page, sizeof(ctx.page), "%s", page != NULL ? page : "");
    /* F8-2：卡片追问 -> 记住是哪张卡（答对后要记已学） */
    s_voice_is_card = (page != NULL && strcmp(page, "CARD") == 0);
    s_voice_card_id[0] = 0;
    if (s_voice_is_card && card_id != NULL) {
        snprintf(s_voice_card_id, sizeof(s_voice_card_id), "%s", card_id);
    }
    snprintf(ctx.pack_id, sizeof(ctx.pack_id), "%s", pack_id != NULL ? pack_id : "");
    snprintf(ctx.card_id, sizeof(ctx.card_id), "%s", card_id != NULL ? card_id : "");
    /* 语音问答页是**对话式**的 —— 把前几轮问答带上，
       「那第二步呢」这类追问才接得上话（卡片追问/口述思路不带）。 */
    if (page != NULL && strcmp(page, "VOICE") == 0) {
        snprintf(ctx.history, sizeof(ctx.history), "%s", ui_voice_chat_history());
    }
    if (!voice_capture_start(&ctx)) {
        return; /* 失败原因已由语音模块提示过 —— 没录成就没抢占，别作废正在播的语音 */
    }
    /*
     * F4-5：用户开始录音 = 抢占语音通道（半双工：录音优先，播报让位）。
     * 代次 +1 → 正在下载 / 正在播报的 AI 语音就此作废（不报错、不重试）。
     *
     * 放在**录音受理成功之后**：没录成（麦克风忙等）就不该作废正在播的语音。
     */
    hal_voice_gen_bump();
    /* 状态行也一并清掉：那段语音已经不播了，别把「正在获取语音」留在屏幕上 */
    ui_router_set_voice_status(UI_VOICE_STATE_NONE);
    ui_overlay_set_text(OVERLAY_RECORDING, "正在录音…  短按结束  上推取消");
    ui_overlay_push(OVERLAY_RECORDING);
}

void ui_router_handle_gesture(ui_gesture_t gesture)
{
    if (gesture == GESTURE_NONE) {
        return;
    }

    /* 浮层优先: 有浮层时手势先交给浮层, 不落到页面 */
    ui_overlay_t top = ui_overlay_top();
    if (top == OVERLAY_REMINDER) {
        if (gesture == GESTURE_CLICK) {
            /* 短按关闭提示卡片并恢复打断前的页面 */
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
        /* 长按忽略 */
        return;
    }
    if (top == OVERLAY_RECORDING) {
        ui_handle_recording_gesture(gesture);
        return;
    }
    if (top == OVERLAY_TOAST) {
        /*
         * 提示条**不拦手势**（2026-12-09 定）。
         *
         * 原来这里是直接 return —— 提示条在屏的 2 秒里摇杆完全失灵，
         * 用户以为设备死了（自动化脚本连点也会被吞掉）。
         * 提示条本来就只是「告知」，不该阻断操作；
         * 它自己 2 秒后收起（这里也**不**因为收到手势就立刻收 —— 要让人读得完）。
         */
    }

    /* 页面级: 短按 = 确定, 长按 = 退出, 方向键 = 页内导航 */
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
        if (s_current == PAGE_POMODORO) {
            /* 番茄钟页是**列表**了 —— 上下键移光标（在 15/25/45/自定义 四行里选） */
            ui_pages_cursor_move(s_current, -1);
            break;
        }
        ui_page_nav(s_current, -1);
        break;
    case GESTURE_DOWN:
        if (s_in_book) {
            ui_book_gesture(gesture);
            break;
        }
        if (s_current == PAGE_POMODORO) {
            /* 番茄钟页是**列表**了 —— 上下键移光标（在 15/25/45/自定义 四行里选） */
            ui_pages_cursor_move(s_current, 1);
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
        /* 关机待确认态：光标停在「关机」项上时长按 = 确认关机（doc/02 §3.6）。
         * 这一步放在通用「长按 = 退出」之前：待确认态是用户自己刚点进去的，
         * 长按确认关机符合预期；光标不在「关机」项上时，长按仍是退出。 */
        if (s_current == PAGE_SETTINGS && ui_shutdown_armed() &&
            ui_pages_cursor_index(s_current) == UI_SETTINGS_SHUTDOWN_ITEM) {
            ui_shutdown_confirm();
            break;
        }
        /* 退出: 退回上一级 */
        if (s_in_book) {
            switch (s_current_book) {
            case PAGE_READER:
            case PAGE_BOOK_MENU:
            case PAGE_BOOK_TOC:
            case PAGE_BOOK_JUMP:
                ui_pages_reader_leave();   /* 退出阅读：保存进度与当日时长 */
                ui_router_go_book(PAGE_BOOKSHELF);
                break;
            case PAGE_BOOKSHELF:
            case PAGE_BOOK_LOCKED:
            default:
                ui_router_go(PAGE_HOME);
                break;
            }
        } else if (s_current == PAGE_POMODORO) {
            /* 番茄钟: 长按 = 结束并退出 */
            ui_pages_pomodoro_stop();
            ui_router_go(PAGE_HOME);
        } else if (s_current == PAGE_CARD_STUDY) {
            /* 翻卡页: 长按 = 退出返回学科包列表（doc/03 §四） */
            ui_router_go(PAGE_SUBJECT_LIST);
        } else if (s_current == PAGE_CITY) {
            /* 城市页: 长按 = 退一层（市列表 → 省列表）；已在省列表则回设置页 */
            if (ui_pages_city_back() == 0) {
                break;
            }
            ui_router_go(PAGE_SETTINGS);
        } else if (s_current == PAGE_KEYBOARD) {
            if (s_keyboard_from_pomodoro) {
                /* 数字模式：退出回番茄钟页（什么都没输也回得去） */
                s_keyboard_from_pomodoro = false;
                ui_pages_keyboard_leave();
                s_keyboard_return_to_pomodoro = true;
                ui_router_go(PAGE_POMODORO);
            } else {
                /* 键盘页: 长按 = 退出回 Wi-Fi 列表（不打断正在进行的连接）。
                 * 保留刚才扫到的列表与光标 —— 别让用户重扫一遍（F3-3 走查发现）。 */
                ui_pages_keyboard_leave();
                ui_pages_wifi_scan_keep_list_on_return();
                ui_router_go(PAGE_WIFI_SCAN);
            }
        } else if (s_current != PAGE_HOME && s_current != PAGE_OOBE) {
            ui_router_go(PAGE_HOME);
        }
        break;
    default:
        /* 四向导航由页面自己的光标处理 */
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
        /* 长按在**松开瞬间**才生效 (doc/03 §3.2) */
        gesture = GESTURE_LONG;
        break;
    case JOY_EVENT_LONG_PRESS_START:
    case JOY_EVENT_REPEAT:
    case JOY_EVENT_NONE:
    default:
        /* 长按开始不触发动作; 连发滚动由页面自己处理 */
        break;
    }
    ui_router_handle_gesture(gesture);
}

void ui_toast(const char *text)
{
    if (text == NULL || text[0] == '\0') {
        return;
    }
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
    /*
     * 开机判定：**已配过网 → 首页；裸机 → 首次引导**。
     *
     * 单独拆出来，是为了让「模拟设备重启」能重走这条判定，
     * 而不必重建页面（重建会建出第二套页面对象）。
     * 真机没有这个函数 —— 真机重启就是重新上电，判定自然重跑；
     * 管理台的「复位」用它，判据与真机完全同一份。
     */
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
    lv_obj_t *scr = lv_scr_act();
    ui_pages_init(scr);
    s_in_book = false;

    /* 首屏 = 首次开机引导，触发条件按 doc/03 §0：
     * **NVS 里没有已保存 Wi-Fi，且未登记** 才进首屏；
     * 已配过网的设备开机直接进首页（要换网走「系统设置 → 无线网络」）。
     *
     * 判据都读 NVS，不碰网络任务，UI 任务里读不阻塞：
     *   net_wifi_get_saved_ssid() —— NVS 的 ssid（连过一次就写进去）
     *   net_is_paired()           —— NVS 的 device_secret（网关注册成功过）
     * 两者都不成立 = 从没配过网的裸机，进首屏。
     */
    ui_router_boot_decide();
}

void ui_router_tick(void)
{
    /* LVGL 5ms 心跳由 task_ui_fsm 的 lv_timer_handler 驱动;
     * 番茄钟的倒计时挂在这里 —— 用毫秒计数，不做秒级累加。 */
    uint32_t now = (uint32_t)millis();
    /* 取景预览（F4-1）：只在拍题页轮询换帧。 */
    if (s_current == PAGE_CAMERA) {
        ui_pages_camera_tick();
        /* F4-2：AF 状态轮询（内部节流 ~100ms） */
        ui_pages_camera_af_tick();
    }
    ui_pages_pomodoro_tick(now);

    /* 顶栏三格每秒刷一次（doc/03 §二 顶部状态栏刷新约束）：
     * 天气 / Wi-Fi / 电量都不是页面级信息，全局只有这一份。 */
    static uint32_t s_status_next_ms = 0;
    if ((int32_t)(now - s_status_next_ms) >= 0) {
        s_status_next_ms = now + 1000;
        ui_status_refresh();
    }

    /* 关机时序：待确认态 → 收尾 → 背光淡出 → 深睡（doc/02 §3.6）。
     * 只在 RUNNING 态才有实际动作；待确认态靠 ui_shutdown_armed() 判。 */
    if (ui_shutdown_armed()) {
        /* 光标离开「关机」项 = 用户改主意了，把待确认态收掉 */
        if (s_current != PAGE_SETTINGS ||
            ui_pages_cursor_index(s_current) != UI_SETTINGS_SHUTDOWN_ITEM) {
            ui_shutdown_cancel();
        }
    }
    ui_shutdown_tick(now);

    /*
     * 提示条 2 秒后自动收起（契约：底部 2 秒提示条）。
     * 不收的话它会一直挡着，而「toast 在屏时不响应手势」
     * 会让设备从此点不动 —— 一次提示就废掉整台设备。
     */
    if (s_overlay_visible[OVERLAY_TOAST] &&
        (uint32_t)(now - s_toast_shown_at) >= TOAST_AUTO_HIDE_MS) {
        s_overlay_visible[OVERLAY_TOAST] = false;
        ui_overlay_sync_visibility();
    }

    /*
     * 录音浮层：倒计时与音量档（doc/03 §3.1 的动态显示）。
     * 录音结束（短按提交 / 上推取消 / 满 10 秒自动停）后把浮层收掉。
     */
    if (ui_overlay_top() == OVERLAY_RECORDING) {
        if (!voice_capture_busy()) {
            ui_overlay_pop(OVERLAY_RECORDING);
        } else {
            /* 倒计时**不能下溢**：elapsed 超过上限时（麦克风停摆，录音层
             * 还没轮到收尾）直接显示 0，不显示 4294952 秒那种
             * 2^32 级别的荒谬数字。上限用共用宏 VOICE_MAX_MS，
             * 与录音层的墙钟兜底同一个数。 */
            uint32_t elapsed_ms = voice_capture_elapsed_ms();
            uint32_t left_ms = (elapsed_ms >= VOICE_MAX_MS) ? 0u : (VOICE_MAX_MS - elapsed_ms);
            char buf[64];
            snprintf(buf, sizeof(buf), "正在录音…  剩余 %u 秒  音量 %u/5",
                     (unsigned)(left_ms / 1000), (unsigned)voice_capture_level());
            ui_overlay_set_text(OVERLAY_RECORDING, buf);
        }
    }

    /* Wi-Fi 扫描页：轮询真扫描结果与连接状态（doc/03 §五 第 11 页） */
    if (s_current == PAGE_WIFI_SCAN) {
        ui_pages_wifi_scan_tick(now);
    }
    /*
     * 配网成功**直接进功能列表页**（不留在列表页等家长长按退出）。
     * 连接结果由 net 层给：序号变了就是有新结果；只在「此刻正停在列表页」
     * 且结果为成功时跳首页。基线每 tick 都跟着走 —— 否则开机自动连接的旧结果
     * 会在用户后来打开列表页时把他弹回首页。
     */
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
    /* 键盘页：60 秒无操作自动退出（doc/03 §五 第 12 页） */
    if (s_current == PAGE_KEYBOARD && ui_pages_keyboard_tick(now)) {
        ui_pages_keyboard_leave();
        ui_pages_wifi_scan_keep_list_on_return();   /* 同上：保留列表 */
        ui_router_go(PAGE_WIFI_SCAN);
    }

    /* 心跳（bootstrap）：天气、课表、待同步清单都靠它（doc/05 §5.2）。
     * 开机先来一次（拿到天气），之后每 10 分钟一次；
     * 刚设完城市时追一次短间隔的（服务端 ≤30 秒才重新抓取天气）。 */
    if (!s_hb_started) {
        s_hb_started = true;
        s_hb_due_ms = now + UI_HB_FIRST_DELAY_MS;
        /* 开机就把 TF 卡上保存的城市灌进 net 层缓存：
         * 断网时用的就是它，恢复联网后随下一次心跳上报 */
        ui_city_sync_from_card();
        /* 本地天气快照（离线兜底） */
        ui_weather_load_cache();
        ui_weather_refresh_display();
    } else if ((int32_t)(now - s_hb_due_ms) >= 0) {
        ui_city_sync_from_card();
        ui_heartbeat_post();
        if (s_hb_followups > 0) {
            /* 追一次：服务端重抓完天气后再问一次 */
            s_hb_followups--;
            s_hb_gap_ms = UI_HB_FOLLOWUP_MS;
        } else {
            s_hb_gap_ms = UI_HB_INTERVAL_MS;
        }
        s_hb_due_ms = now + s_hb_gap_ms;
    }

    /* 阅读计时（doc/07 §2.4）：只有阅读页在前台、无浮层遮挡、屏幕点亮时
     * 才累计当日阅读时长 —— 菜单页 / 目录页 / 提醒弹窗 / 息屏一律暂停。 */
    bool reading_active = s_in_book && (s_current_book == PAGE_READER) &&
                          (ui_overlay_top() == OVERLAY_NONE) &&
                          (hal_display_get_backlight() > 0);
    ui_pages_reader_tick(now, reading_active);
}

/* ===================== 云端应答 ===================== */

void ui_router_handle_net_reply(int32_t biz_code, char *payload, uint32_t len)
{
    /* 旧缓冲先释放 —— 所有权始终在 UI 层 */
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

    /* 心跳（bootstrap）应答：顶层有 weather 字段 —— 走天气分支，不弹提示。
     * 心跳失败时 net 层会造一份带 offline 标记的空应答（见 net_dispatch.c），
     * 固件据此切到 TF 卡上的本地快照兜底。 */
    if (ui_reply_is_weather(s_last_reply, s_last_reply_len)) {
        ui_weather_handle_reply(s_last_reply, s_last_reply_len);
        return;
    }

    /* 文案一律由 UI 层出（doc/03 §四）：HAL / net 层不拼面向用户的中文 */
    if (s_last_biz == 4004) {
        /* 服务端给了准确文案（学段没设 / 没拍到题 / 时间格式不对）就用它 ——
         * 同一个业务码对应多种原因，设备端自己猜会把用户引向错误的操作
         * （原来硬编码「去设置选学段」，可设置里根本没有学段这一项）。
         * 取不到才退回兜底文案。 */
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
        /* 时钟熔断（doc/04 §1.3）：请求被 net 层拦下 → 给专门的提示，
         * 而不是笼统的「网络请求未成功」 */
        if (net_clock_is_unverified()) {
            ui_show_friendly_error(ERR_CLOCK_NEED_SYNC);
            return;
        }
        if (s_last_biz == 5001) {
            /* 云端暂时性故障（上游超时 / 并发被拒）—— 给专门提示
             * （doc/03 ERR_SERVER_5001），别让用户以为白问了。
             * 不排队、不补传：用户重试一次即可。 */
            ui_show_friendly_error(ERR_SERVER_5001);
            return;
        }
        if (s_last_biz < 0) {
            /* 传输层失败 = 连不上网关（无网络 / 未登记）。
             * 这不是排队事件，就是一句「目前无网络」+ 允许重试。 */
            ui_toast("设备未联网，请检查网络连接");
            return;
        }
        /*
         * 其余按**设备端三态判定**（doc/05 §6，net_result.h）：
         *   DROP  = 云端明确拒收，重试没用（4003 没听清 / 4291 配额用完）
         *   RETRY = 暂时性故障，可以让用户再试一次
         * 这套判定原先住在离线队列模块里；离线补传删掉后它仍然有用 ——
         * 决定这次失败到底该不该让用户重试。各码的友好文案走 ui_error 表。 */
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

    /* 成功：把解题步骤与费曼反问渲染到解析结果页 */
    nr_solve_result_t res;
    if (nr_parse_solve_result(s_last_reply, s_last_reply_len, &res) == 0 &&
        res.status[0] != '\0') {
        /*
         * **语音问答页的答复留在本页**（对话式）：
         *   服务端在应答里回显了这次是哪个上下文问的（context_page）。
         *   - "voice"  = 语音问答页 → 追加到本页对话记录，**不跳走**；
         *   - "card" / "result" = 卡片追问 / 口述思路 → 照旧跳解析结果页。
         *
         * 为什么改：跳到解析结果页就**丢掉了对话** —— 追问「那第二步呢」时
         * 学生看不到自己刚才问了什么，助手也接不上话（历史在设备端攒着）。
         */
        if (strcmp(res.context_page, "voice") == 0) {
            /* 语音问答：追加到本页对话记录，**不跳走**（留住上下文）。 */
            if (res.transcript[0] != '\0') {
                ui_voice_chat_add_question(res.transcript);
            }
            ui_voice_chat_add_answer(res.display_markdown);
            ui_voice_chat_set_status("");
            if (s_current != PAGE_VOICE) {
                ui_router_go(PAGE_VOICE);
            }
        } else {
            /* F8-2：卡片追问**答对** -> 这张卡记成已学（本地 progress.json）。 */
            if (s_voice_is_card && res.correct && s_voice_card_id[0] != '\0') {
                ui_pages_mark_card_learned(s_voice_card_id);
            }
            s_voice_is_card = false;
            s_voice_card_id[0] = '\0';
            ui_pages_set_solve_result(res.display_markdown, res.feynman_question);
            ui_router_go(PAGE_SOLVE_RESULT);
        }
        /*
         * 语音播报（L-2 音频通道）：应答带了音频就播。
         *
         * 口径 1：AI 语音回答必须有 —— 拍题/追问的回答必须从喇叭出声。
         *
         * UI 核只**投递一条请求**：下载、落盘、播放全在网络任务与音频任务里做，
         * 界面不卡（验收 ③）。播完音频任务回报 kind=7，UI 删掉临时文件
         *（口径 7：播完即删，TF 卡不留残留）。
         *
         * 失败不在这里提示 —— 重试与「重新获取」入口是 F4-5 的活，本块只留日志。
         */
        if (res.has_audio && res.audio_url[0] != '\0') {
            /*
             * F4-4（产品呈现）：先给用户一行状态（结果页底部菜单上方），
             * 再把下载投给网络任务 —— 下载进展由网络任务回报（kind=8），
             * 播完回报 kind=7 时把状态行清掉。
             */
            ui_router_set_voice_status(UI_VOICE_STATE_FETCHING);
            ui_audio_post_to_net(res.audio_url);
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
    /* 旧的卡片集先释放（所有权一直在 UI 层） */
    if (s_cards != NULL) {
        /* UI 层（ui_pages）也持有同一个指针 —— 先让它放手，
           否则下面 free 掉之后 UI 侧就变成悬空指针了。 */
        ui_pages_set_cards(NULL);
        /* 卡片集是 PSRAM 块（tasks.cpp 里 heap_caps_malloc 分配的）——
         * 必须用 heap_caps_free 释放，标准 free() 不认 PSRAM 的块头。 */
        heap_caps_free(s_cards);
        s_cards = NULL;
    }
    if (pack == NULL) {
        ui_toast("学科包打不开，请稍后重试");
        return;
    }
    if (rc < 0 || pack->count <= 0) {
        heap_caps_free(pack);
        /* 文案温和，且**不出现加密、密钥这类技术词**（doc/03 §四 铁律） */
        if (rc == CARDS_ERR_KEY) {
            /* 密钥对不上 = 这个包不是这台设备下的（换了设备 / 重新登录过）。
             * 早先写「学习助手未连接」—— 把「密钥不符」说成「没连上」，
             * 用户和售后都会被带偏（真机同样这么显示）。 */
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
        /* 接入成功：顺手刷新「已配对」标志，让首页的端云入口可用。
         * 读卡失败也不阻断跳转 —— 本地页照常。 */
        ui_paired_refresh();
        if (s_current == PAGE_OOBE) {
            /* 设备侧零输入：接入好了直接进首页，不需要家长按任何键 */
            ui_router_go(PAGE_HOME);
        }
    }
}

void ui_router_set_voice_status(int state)
{
    /* 语音状态行在解析结果页上（ui_pages 持有标签与排版） */
    ui_pages_set_voice_status(state);
}
