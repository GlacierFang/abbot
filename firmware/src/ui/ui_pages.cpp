/*
 * ui_pages.cpp —— 13 个核心页面 + 电子书子页面 + 三层浮层的 LVGL 骨架
 *
 * 契约来源: abbot/doc/03 §二 三区骨架 / §三 浮层优先级 / §五 页面线框,
 *           abbot/doc/07 电子书子页面。
 *
 * 设计约定:
 * - 本文件只负责**建页面**与**画内容**, 不做路由决策、不计时。
 * - 路由决策在 ui_router.cpp; 手势的短按/长按判定由 HAL 裁定后传入。
 * - 严禁在本文件里出现任何阻塞式网络 / TF 卡 IO —— 那是 task_net_worker / task_storage 的活。
 * - 严禁出现 AES / HTTP / signature / Token / Python / Traceback 等技术术语字样。
 */
#include "pomo_state.h"
#include "ui_pages.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lvgl.h"
#include "ui_font.h"
#include "ui_markdown.h"
#include "ui_voice_chat.h"
#include "preview_pool.h"
#include "card_progress.h"
#include "ui_error.h"
#include "esp_heap_caps.h"

#include "hal_interfaces.h"
#include "keypad_editor.h"
#include "net_api.h"
#include "ui_book_guard.h"
#include "ui_data.h"
#include "ui_storage_state.h"
#include "ui_storage_space.h"
#include "storage_reclaim.h"
#include "ui_ota_page.h"
#include "epub_reader.h"
#include "ui_weather.h"
#include "city_db.h"
#include "ui_wifi_bg.h"
#include "ui_unibg.h"
#include "ui_home_icons.h"
#include "wifi_model.h"

/* ===================== 颜色 ===================== */
#define UI_C_BG       lv_color_hex(0xFFFFFF)
#define UI_C_CARD     lv_color_hex(0xF2F4F7)
#define UI_C_LINE     lv_color_hex(0xD7DCE3)
#define UI_C_TEXT     lv_color_hex(0x1F2430)
#define UI_C_SUBTEXT  lv_color_hex(0x6B7280)
#define UI_C_ACCENT   lv_color_hex(0x166534)
#define UI_C_WARN     lv_color_hex(0xB42318)
#define UI_C_SELECT   lv_color_hex(0xE8F1EA)
#define UI_C_ON_DARK  lv_color_hex(0xF5F7FA)

/* ===================== 三区几何（doc/03 §二） ===================== */
#define UI_STATUS_H   24
#define UI_HINT_H     24   /* 底部提示条（用16px字改为 12px字的 24px 单行） */
#define UI_CONTENT_Y  UI_STATUS_H
#define UI_CONTENT_H  (480 - UI_STATUS_H - UI_HINT_H) /* 432 */
#define UI_PAD        8

static lv_style_t s_style_root;
static lv_style_t s_style_card;
static lv_style_t s_style_title;
static lv_font_t s_font_title;
static lv_font_t s_font_read12;
static lv_font_t s_font_read16;
static lv_font_t s_font_h1;
static lv_font_t s_font_body;
static lv_font_t s_font_hint;
static lv_font_t s_font_status;
static lv_style_t s_style_body;
static lv_style_t s_style_on_dark;
static lv_style_t s_style_hint;
static lv_style_t s_style_hint_bar;   /* 底部提示条（12px 字） */
static lv_style_t s_style_status;
static bool s_styles_ready = false;

typedef struct {
    lv_obj_t *root;
    lv_obj_t *status;
    lv_obj_t *status_label;
    lv_obj_t *status_mid_label;
    lv_obj_t *status_right_label;
    lv_obj_t *content;
    lv_obj_t *hint;
} ui_page_widgets_t;

static ui_page_widgets_t s_pages[PAGE_COUNT];
static ui_page_widgets_t s_book_pages[PAGE_BOOK_COUNT - PAGE_BOOKSHELF];

/* ===================== 列表光标（doc/03 §三） ===================== */

#define UI_MAX_ITEMS      12
#define UI_ITEM_TEXT_MAX  72
#define UI_SOLVE_TEXT_MAX 2048
#define UI_SOLVE_LINES    13
#define UI_SOLVE_LINE_H   14
#define UI_SOLVE_BODY_W   296
#define UI_SOLVE_INDENT   14
#define UI_SOLVE_GAP      7
#define UI_SOLVE_VIEW_H   (UI_SOLVE_LINES * UI_SOLVE_LINE_H)

typedef struct {
    lv_obj_t *row;
    lv_obj_t *label;
    char text[UI_ITEM_TEXT_MAX];
} ui_item_t;

static ui_item_t s_items[PAGE_COUNT][UI_MAX_ITEMS];
static uint8_t s_item_count[PAGE_COUNT];
static uint8_t s_cursor[PAGE_COUNT];
static int s_build_page = -1;

static void ui_cursor_render(ui_page_t page);

/* 解析结果页的动态内容 */
static lv_obj_t *s_solve_title = NULL;   /* 题目/结果标题（解题步骤 / 识别结果） */
static bool s_solve_identify = false;    /* true = 当前结果来自拍照识物 */
static int s_voice_state = UI_VOICE_STATE_NONE;
static lv_obj_t *s_solve_view = NULL;    /* 可滚动正文视口（与语音对话页同一种滚动方式） */
static char s_solve_text[UI_SOLVE_TEXT_MAX];
static char s_solve_md[UI_SOLVE_TEXT_MAX];
static char s_solve_question[256];       /* 追问引导句（追加在正文末尾） */
static md_doc_t s_solve_doc;
static char s_solve_line[UI_SOLVE_TEXT_MAX];

static void ui_solve_hint_apply(void);
static void ui_solve_render(void);
static void ui_solve_set_body(const char *markdown, const char *question);
static void ui_use_reading_font(lv_obj_t *label);

/* ===================== 格子选择器（3 列网格） ===================== */
#define UI_GRID_MAX_CELLS 40
#define UI_GRID_CELL_W    96
#define UI_GRID_CELL_H    54
#define UI_GRID_GAP       6

static lv_obj_t *s_grid_parent[PAGE_COUNT];
static lv_obj_t *s_grid_cell[PAGE_COUNT][UI_GRID_MAX_CELLS];
static lv_obj_t *s_grid_label[PAGE_COUNT][UI_GRID_MAX_CELLS];
static lv_obj_t *s_grid_value[PAGE_COUNT][UI_GRID_MAX_CELLS];
/* 网格文案表（PAGE_COUNT×40×72 ≈ 43KB）放 PSRAM：放 .bss 太吃内部 RAM，
 * 1.0.50/51 就是因为内部 RAM 不足导致 WiFi / TF 卡读写失败。 */
static char *s_grid_text = NULL;

static char *ui_grid_text_at(ui_page_t page, int i)
{
    if (s_grid_text == NULL) {
        s_grid_text = (char *)heap_caps_malloc((size_t)PAGE_COUNT * UI_GRID_MAX_CELLS * UI_ITEM_TEXT_MAX,
                                               MALLOC_CAP_SPIRAM);
        if (s_grid_text == NULL) {
            return NULL;
        }
    }
    return s_grid_text + ((size_t)page * UI_GRID_MAX_CELLS + (size_t)i) * UI_ITEM_TEXT_MAX;
}
static int s_grid_cols[PAGE_COUNT];
static int s_grid_rows[PAGE_COUNT];
static int s_grid_scroll[PAGE_COUNT];
static int s_grid_created[PAGE_COUNT];
static int s_grid_x[PAGE_COUNT];
static int s_grid_y[PAGE_COUNT];
static int s_grid_cell_w[PAGE_COUNT];
static int s_grid_cell_h[PAGE_COUNT];
static uint8_t s_grid_row_mode[PAGE_COUNT];
static const lv_font_t *s_grid_font[PAGE_COUNT];

static int ui_grid_cell_w(ui_page_t page)
{
    return (s_grid_cell_w[page] > 0) ? s_grid_cell_w[page] : UI_GRID_CELL_W;
}

static int ui_grid_cell_h(ui_page_t page)
{
    return (s_grid_cell_h[page] > 0) ? s_grid_cell_h[page] : UI_GRID_CELL_H;
}

void ui_pages_grid_begin(ui_page_t page, lv_obj_t *parent, int cols, int rows_visible)
{
    if (s_grid_cols[page] > 0) {
        ui_pages_grid_render(page);
        return;
    }
    if (page < 0 || page >= (int)PAGE_COUNT) {
        return;
    }
    s_grid_parent[page] = parent;
    s_grid_cols[page] = cols;
    s_grid_rows[page] = rows_visible;
    s_grid_scroll[page] = 0;
    s_grid_x[page] = 0;
    s_grid_y[page] = 0;
    s_grid_created[page] = 0;
    s_item_count[page] = 0;
    s_cursor[page] = 0;
    int i;
    for (i = 0; i < UI_GRID_MAX_CELLS; i++) {
        s_grid_cell[page][i] = NULL;
        s_grid_label[page][i] = NULL;
        s_grid_value[page][i] = NULL;
        char *gt = ui_grid_text_at(page, i);
        if (gt != NULL) {
            gt[0] = '\0';
        }
    }
}

int ui_pages_grid_add(ui_page_t page, const char *text, lv_obj_t **out_value)
{
    if (page < 0 || page >= (int)PAGE_COUNT || s_grid_parent[page] == NULL) {
        return -1;
    }
    int n = s_item_count[page];
    if (n >= UI_GRID_MAX_CELLS) {
        return -1;
    }
    int cols = s_grid_cols[page];
    int cw = ui_grid_cell_w(page);
    int ch = ui_grid_cell_h(page);
    int row_mode = (s_grid_row_mode[page] != 0);
    lv_obj_t *cell = lv_obj_create(s_grid_parent[page]);
    lv_obj_set_size(cell, cw, ch);
    lv_obj_set_style_bg_color(cell, UI_C_CARD, 0);
    lv_obj_set_style_bg_opa(cell, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(cell, 0, 0);
    lv_obj_set_style_radius(cell, 10, 0);
    lv_obj_set_style_pad_all(cell, 4, 0);
    lv_obj_clear_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(cell, LV_ALIGN_TOP_LEFT,
                 (n % cols) * (cw + UI_GRID_GAP),
                 (n / cols) * (ch + UI_GRID_GAP));

    lv_obj_t *label = lv_label_create(cell);
    lv_obj_add_style(label, &s_style_body, 0);
    if (s_grid_font[page] != NULL) {
        lv_obj_set_style_text_font(label, s_grid_font[page], 0);
    }
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_label_set_text(label, (text != NULL) ? text : "");
    if (row_mode) {
        lv_obj_set_width(label, cw - 92);
        lv_obj_align(label, LV_ALIGN_LEFT_MID, 0, 0);
    } else {
        lv_obj_align(label, LV_ALIGN_TOP_MID, 0, 4);
    }

    lv_obj_t *value = NULL;
    if (out_value != NULL) {
        value = lv_label_create(cell);
        lv_obj_add_style(value, &s_style_hint, 0);
        lv_label_set_text(value, "");
        if (row_mode) {
            lv_obj_set_width(value, 84);
            lv_obj_set_style_text_align(value, LV_TEXT_ALIGN_RIGHT, 0);
            lv_obj_align(value, LV_ALIGN_RIGHT_MID, 0, 0);
        } else {
            lv_obj_align(value, LV_ALIGN_BOTTOM_MID, 0, -4);
        }
        *out_value = value;
    }

    s_grid_cell[page][n] = cell;
    s_grid_label[page][n] = label;
    s_grid_value[page][n] = value;
    s_grid_created[page] = n + 1;
    {
        char *gt = ui_grid_text_at(page, n);
        if (gt != NULL) {
            snprintf(gt, UI_ITEM_TEXT_MAX, "%s", (text != NULL) ? text : "");
        }
    }
    if (n < UI_MAX_ITEMS) {
        snprintf(s_items[page][n].text, UI_ITEM_TEXT_MAX, "%s", (text != NULL) ? text : "");
        s_items[page][n].row = cell;
        s_items[page][n].label = NULL;
    }
    s_item_count[page] = (uint8_t)(n + 1);
    return n;
}

void ui_pages_grid_set_value(ui_page_t page, int index, const char *text)
{
    if (page < 0 || page >= (int)PAGE_COUNT || index < 0 || index >= UI_GRID_MAX_CELLS) {
        return;
    }
    lv_obj_t *value = s_grid_value[page][index];
    if (value != NULL) {
        lv_label_set_text(value, (text != NULL) ? text : "");
    }
}

void ui_pages_grid_set_text(ui_page_t page, int index, const char *text)
{
    if (page < 0 || page >= (int)PAGE_COUNT || index < 0 || index >= UI_GRID_MAX_CELLS) {
        return;
    }
    char *gt = ui_grid_text_at(page, index);
    if (gt != NULL) {
        snprintf(gt, UI_ITEM_TEXT_MAX, "%s", (text != NULL) ? text : "");
    }
}

void ui_pages_grid_render(ui_page_t page)
{
    if (page < 0 || page >= (int)PAGE_COUNT) {
        return;
    }
    int cols = s_grid_cols[page];
    if (cols <= 0) {
        return;
    }
    int n = s_item_count[page];
    int rows = s_grid_rows[page];
    int scroll = s_grid_scroll[page];
    int sel = (int)s_cursor[page];
    int idx;
    int created = s_grid_created[page];
    for (idx = 0; idx < created && idx < UI_GRID_MAX_CELLS; idx++) {
        lv_obj_t *cell = s_grid_cell[page][idx];
        if (cell == NULL) {
            continue;
        }
        if (idx >= n) {
            lv_obj_add_flag(cell, LV_OBJ_FLAG_HIDDEN);
            if (s_grid_value[page][idx] != NULL) {
                lv_label_set_text(s_grid_value[page][idx], "");
            }
            continue;
        }
        int r = idx / cols;
        int c = idx % cols;
        int vr = r - scroll;
        if (vr < 0 || vr >= rows) {
            lv_obj_add_flag(cell, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_clear_flag(cell, LV_OBJ_FLAG_HIDDEN);
        lv_obj_align(cell, LV_ALIGN_TOP_LEFT,
                     s_grid_x[page] + c * (ui_grid_cell_w(page) + UI_GRID_GAP),
                     s_grid_y[page] + vr * (ui_grid_cell_h(page) + UI_GRID_GAP));
        lv_obj_t *label = s_grid_label[page][idx];
        if (label != NULL) {
            char *gt = ui_grid_text_at(page, idx);
            lv_label_set_text(label, (gt != NULL) ? gt : "");
            lv_obj_set_style_text_color(label,
                                        (idx == sel) ? UI_C_ACCENT : UI_C_TEXT, 0);
        }
        lv_obj_set_style_bg_color(cell, (idx == sel) ? UI_C_SELECT : UI_C_CARD, 0);
    }
}

int ui_pages_grid_move(ui_page_t page, int dcol, int drow)
{
    if (page < 0 || page >= (int)PAGE_COUNT) {
        return -1;
    }
    int cols = s_grid_cols[page];
    int n = s_item_count[page];
    if (cols <= 0 || n <= 0) {
        return -1;
    }
    int c = (int)s_cursor[page];
    int row = c / cols;
    int col = c % cols;
    col += dcol;
    row += drow;
    if (col < 0) { col = 0; }
    if (col >= cols) { col = cols - 1; }
    if (row < 0) { row = 0; }
    int maxrow = (n - 1) / cols;
    if (row > maxrow) { row = maxrow; }
    c = row * cols + col;
    if (c >= n) { c = n - 1; }
    s_cursor[page] = (uint8_t)c;

    int rows = s_grid_rows[page];
    if (rows > 0) {
        if (row < s_grid_scroll[page]) {
            s_grid_scroll[page] = row;
        }
        if (row >= s_grid_scroll[page] + rows) {
            s_grid_scroll[page] = row - rows + 1;
        }
        int maxscroll = maxrow - rows + 1;
        if (maxscroll < 0) { maxscroll = 0; }
        if (s_grid_scroll[page] > maxscroll) { s_grid_scroll[page] = maxscroll; }
    }
    ui_pages_grid_render(page);
    return c;
}

lv_obj_t *ui_pages_grid_cell(ui_page_t page, int index)
{
    if (page < 0 || page >= (int)PAGE_COUNT || index < 0 || index >= UI_GRID_MAX_CELLS) {
        return NULL;
    }
    return s_grid_cell[page][index];
}

void ui_pages_grid_set_origin(ui_page_t page, int x, int y)
{
    if (page < 0 || page >= (int)PAGE_COUNT) {
        return;
    }
    s_grid_x[page] = x;
    s_grid_y[page] = y;
    ui_pages_grid_render(page);
}

void ui_pages_grid_set_layout(ui_page_t page, int cell_w, int cell_h,
                              const lv_font_t *font, int row_mode)
{
    if (page < 0 || page >= (int)PAGE_COUNT) {
        return;
    }
    s_grid_cell_w[page] = (cell_w > 0) ? cell_w : 0;
    s_grid_cell_h[page] = (cell_h > 0) ? cell_h : 0;
    s_grid_font[page] = font;
    s_grid_row_mode[page] = (row_mode != 0) ? 1 : 0;
}

void ui_pages_grid_set_count(ui_page_t page, int count)
{
    if (page < 0 || page >= (int)PAGE_COUNT) {
        return;
    }
    if (count < 0) { count = 0; }
    if (count > UI_GRID_MAX_CELLS) { count = UI_GRID_MAX_CELLS; }
    s_item_count[page] = (uint8_t)count;
    if (count > 0 && (int)s_cursor[page] >= count) {
        s_cursor[page] = (uint8_t)(count - 1);
    }
    int maxrow = (count > 0) ? (count - 1) / (s_grid_cols[page] > 0 ? s_grid_cols[page] : 1) : 0;
    int maxscroll = maxrow - s_grid_rows[page] + 1;
    if (maxscroll < 0) { maxscroll = 0; }
    if (s_grid_scroll[page] > maxscroll) { s_grid_scroll[page] = maxscroll; }
}

int ui_pages_grid_cols(ui_page_t page)
{
    if (page < 0 || page >= (int)PAGE_COUNT) {
        return 0;
    }
    return s_grid_cols[page];
}

int ui_pages_grid_count(ui_page_t page)
{
    if (page < 0 || page >= (int)PAGE_COUNT) {
        return 0;
    }
    return (int)s_item_count[page];
}

/* ===================== 番茄钟（doc/03 §五 第 8 页） ===================== */

typedef pomo_st_t pomo_state_t;
#define POMO_IDLE    POMO_ST_IDLE
#define POMO_READY   POMO_ST_READY
#define POMO_RUNNING POMO_ST_RUNNING
#define POMO_PAUSED  POMO_ST_PAUSED
#define POMO_DONE    POMO_ST_DONE

#define POMO_ITEM_PRESET0 0
#define POMO_ITEM_PRESET1 1
#define POMO_ITEM_PRESET2 2
#define POMO_ITEM_CUSTOM  3
#define POMO_ITEM_START   4
#define POMO_ITEM_COUNT   5

static pomo_state_t s_pomo_state = POMO_IDLE;
static uint32_t s_pomo_total_ms = 0;
static uint32_t s_pomo_remain_ms = 0;
static uint32_t s_pomo_last_ms = 0;
static bool s_pomo_tick_ready = false;
static lv_obj_t *s_pomo_time_label = NULL;
static lv_obj_t *s_pomo_sub_label = NULL;
static bool s_pomo_timer_ui = false; /* false=选时长，true=计时页 */

static int s_focus_minutes = UI_DATA_FOCUS_DEFAULT;

static int s_volume_level = UI_DATA_VOLUME_DEFAULT;
static int s_brightness_level = UI_DATA_BRIGHTNESS_DEFAULT;
static bool s_levels_loaded = false;
static lv_obj_t *s_volume_value_label = NULL;
static lv_obj_t *s_brightness_value_label = NULL;

static lv_obj_t *s_camera_img = NULL;
static lv_obj_t *s_camera_tip = NULL;
static bool s_camera_identify = false;   /* true = 拍照识物（不是拍题导学） */
static lv_obj_t *s_camera_busy = NULL;
static int s_camera_busy_flag = 0;
static lv_obj_t *s_camera_mask = NULL;   /* 提交中遮罩（盖住冻结的取景画面） */
static lv_obj_t *s_camera_title = NULL;  /* 标题：拍题导学 / 拍照识物 */
static bool s_camera_frozen = false;     /* true = 提交中，不再接收新预览帧 */
static lv_img_dsc_t s_preview_dsc[2];
static uint8_t s_preview_desc = 0;
static uint8_t s_preview_shown = 0;
static bool s_preview_has = false;

static lv_obj_t *s_af_box = NULL;
static int s_af_poll_tick = 0;
static bool s_af_timeout_shown = false;
/* AF 是否已触发过（按需开合改造后，驱动可能要 2~3 秒才就绪）。 */
static bool s_af_started = false;

#define UI_AF_BOX_W_FOCUSING 180
#define UI_AF_BOX_H_FOCUSING 130
#define UI_AF_BOX_W_FOCUSED  120
#define UI_AF_BOX_H_FOCUSED  90
#define UI_AF_COLOR_FOCUSING lv_color_hex(0xEAB308)

#define UI_AF_PREVIEW_CX 160
/* 2026-12-16：取景框下移到标题下面（原来贴着顶，标题都没地方放，页面丑）。 */
#define UI_CAMERA_PREVIEW_Y 34
#define UI_AF_PREVIEW_CY (UI_CAMERA_PREVIEW_Y + PREVIEW_H / 2)

static lv_obj_t *s_home_label[UI_HOME_ICON_COUNT];
static lv_obj_t *s_home_sel_frame = NULL;
static lv_obj_t *s_home_sched_title = NULL;
static lv_obj_t *s_home_sched_body = NULL;
#define HOME_SCHED_CELLS 10   /* 两行 × 5 列 */
static lv_obj_t *s_home_sched_cells[HOME_SCHED_CELLS];
static int s_home_sel = 0;
static lv_obj_t *s_city_value_label = NULL;
static lv_obj_t *s_sleep_value_label = NULL;
static lv_obj_t *s_storage_value_label = NULL;  /* 设置页「存储卡」那一格的值标签 */
static lv_obj_t *s_battery_value_label = NULL;
static int s_battery_pct = -1;

/* ===================== 学科卡片（doc/04 §四） ===================== */

#define UI_MAX_PACKS   24
#define UI_PACK_ID_MAX 32

static const card_pack_t *s_cards = NULL;
static int s_card_index = 0;
static bool s_card_show_answer = false;
static lv_obj_t *s_card_label = NULL;
static lv_obj_t *s_card_pos_label = NULL;
static lv_obj_t *s_card_menu_rows[2] = { NULL, NULL };
static lv_obj_t *s_card_menu_labels[2] = { NULL, NULL };
static lv_obj_t *s_card_status_label = NULL;
static lv_obj_t *s_card_empty_label = NULL;

static void ui_pages_refresh_card_study(void);
static void ui_card_render_buttons(void);

static char s_pack_ids[UI_MAX_PACKS][UI_PACK_ID_MAX];
static int s_pack_count = 0;
#define SUBJECT_GRID_COLS 1
#define SUBJECT_GRID_ROWS 8
#define SUBJECT_CELL_W    296
#define SUBJECT_CELL_H    40
static lv_obj_t *s_subject_value_labels[UI_MAX_PACKS];
static lv_obj_t *s_subject_empty_label = NULL;

static lv_obj_t *s_oobe_state_label = NULL;

/* ===================== 书架与阅读页（doc/07） ===================== */

#define UI_MAX_BOOKS            24
#define UI_BOOKSHELF_PAGE_ROWS  7
#define UI_BOOK_ROW_W           296
#define UI_BOOK_ROW_H           44
#define UI_BOOK_ROW_GAP         6
#define UI_BOOK_LIST_TOP_Y      52
#define UI_MAX_CHAPTERS         128
#define UI_READER_HISTORY       16

static char s_book_names[UI_MAX_BOOKS][UI_DATA_MAX_NAME];
static uint32_t s_book_sizes[UI_MAX_BOOKS];
static int s_book_count = 0;
static int s_book_cursor = 0;
static int s_book_scroll = 0;
static lv_obj_t *s_book_rows[UI_BOOKSHELF_PAGE_ROWS];
static lv_obj_t *s_book_labels[UI_BOOKSHELF_PAGE_ROWS];
static lv_obj_t *s_book_subs[UI_BOOKSHELF_PAGE_ROWS];

static char s_reader_path[UI_DATA_MAX_PATH];
static uint32_t s_reader_offset = 0;
static uint32_t s_reader_consumed = 0;
static uint32_t s_reader_size = 0;

/* ===================== 阅读子页状态（菜单 / 目录 / 跳转） ===================== */
#define UI_TOC_PER_PAGE  8
#define UI_TOC_TITLE_MAX 32
#define UI_JUMP_BAR_W    256
#define UI_JUMP_BAR_H    12
#define UI_MENU_ROWS     4

static int s_book_menu_sel = 0;
static int s_book_toc_sel = 0;
static int s_book_toc_page = 0;
static int s_book_jump_pct = 0;

static int s_menu_actions[UI_MENU_ROWS];
static int s_menu_count = 0;

static uint32_t s_chapter_offsets[UI_MAX_CHAPTERS];
static uint32_t s_chapter_toc_pos[UI_MAX_CHAPTERS];
static int s_chapter_count = 0;
static char s_chapter_title[UI_TOC_TITLE_MAX];
static int s_chapter_title_idx = -1;
static char s_toc_path[UI_DATA_MAX_PATH];
static uint32_t s_toc_size = 0;

static uint8_t s_toc_chunk[256];
static char s_toc_line[96];
static uint8_t s_toc_readbuf[1024];

static char s_toc_titles[UI_TOC_PER_PAGE][UI_TOC_TITLE_MAX];
static int s_toc_page_cached = -1;
static uint32_t s_reader_history[UI_READER_HISTORY];
static int s_reader_history_count = 0;
static lv_obj_t *s_reader_body = NULL;
static lv_obj_t *s_bookshelf_quota_label = NULL;
static lv_obj_t *s_ota_btn_label = NULL;   /* 固件升级页底部按钮文字（开始升级 / 检查更新） */

/* ===================== 阅读护栏（doc/07 §2.3 / §2.4） ===================== */

static ui_bookmarks_t s_bookmarks;
static bool s_bookmarks_loaded = false;
static ui_book_guard_t s_book_guard;
static bool s_book_guard_loaded = false;
static uint32_t s_reader_tick_last_ms = 0;
static uint32_t s_reader_session_ms = 0;
static bool s_reader_counting = false;
static lv_obj_t *s_locked_title = NULL;
static lv_obj_t *s_locked_body = NULL;

static char s_bookmarks_buf[1024];
static char s_bookmarks_bak_buf[1024];
static char s_bookmarks_out[1400];

typedef struct {
    lv_obj_t *root;
    lv_obj_t *label;
} ui_overlay_widgets_t;

static ui_overlay_widgets_t s_overlays[OVERLAY_COUNT];

/* 录音浮层的话筒电平点阵：0~5 档电平映射成点亮的点数（见
 * ui_overlay_set_record_level）。用点阵而不是「5 格柱」是为了和设置页的
 * 扬声器音量柱区分 —— 同一种图形不该表示两种意思。 */
#define REC_METER_DOTS 9
static lv_obj_t *s_rec_meter[REC_METER_DOTS];

/* ===================== 样式 ===================== */
static void ui_styles_init(void)
{
    if (s_styles_ready) {
        return;
    }

    lv_style_init(&s_style_root);
    lv_style_set_bg_color(&s_style_root, UI_C_BG);
    lv_style_set_bg_opa(&s_style_root, LV_OPA_COVER);
    lv_style_set_pad_all(&s_style_root, 0);
    lv_style_set_border_width(&s_style_root, 0);

    lv_style_init(&s_style_card);
    lv_style_set_bg_color(&s_style_card, UI_C_CARD);
    lv_style_set_bg_opa(&s_style_card, LV_OPA_COVER);
    lv_style_set_radius(&s_style_card, 6);
    lv_style_set_border_width(&s_style_card, 1);
    lv_style_set_border_color(&s_style_card, UI_C_LINE);
    lv_style_set_pad_all(&s_style_card, UI_PAD);

    s_font_title = ui_font_cn_16;
    s_font_title.fallback = &ui_font_city_16;

    s_font_h1 = ui_font_cn_20;
    s_font_h1.fallback = &ui_font_city_16;

    s_font_read12 = ui_font_read_12;

    /* 正文/提示整体提到 16px（看字更省眼）；生僻字回落到 12px 全字库。 */
    s_font_body = ui_font_cn_16;
    s_font_body.fallback = &s_font_read12;
    s_font_hint = ui_font_cn_16;
    s_font_hint.fallback = &s_font_read12;
    s_font_status = ui_font_cn_16;
    s_font_status.fallback = &s_font_read12;

    s_font_read16 = ui_font_cn_16;
    s_font_read16.fallback = &s_font_read12;

    lv_style_init(&s_style_title);
    lv_style_set_text_color(&s_style_title, UI_C_TEXT);
    lv_style_set_text_font(&s_style_title, &s_font_title);

    lv_style_init(&s_style_body);
    lv_style_set_text_color(&s_style_body, UI_C_TEXT);
    lv_style_set_text_font(&s_style_body, &s_font_body);

    lv_style_init(&s_style_on_dark);
    lv_style_set_text_color(&s_style_on_dark, UI_C_ON_DARK);
    lv_style_set_text_font(&s_style_on_dark, &s_font_body);

    lv_style_init(&s_style_hint);
    lv_style_set_text_color(&s_style_hint, UI_C_SUBTEXT);
    lv_style_set_text_font(&s_style_hint, &s_font_hint);

    /* 底部提示条专用：12px 全字库、单行，配合 24px 条高。
     * （不能直接改 s_style_hint：它还用在设置值 / 列表副标题等 16px 地方。） */
    lv_style_init(&s_style_hint_bar);
    lv_style_set_text_color(&s_style_hint_bar, UI_C_SUBTEXT);
    lv_style_set_text_font(&s_style_hint_bar, &s_font_read12);

    lv_style_init(&s_style_status);
    lv_style_set_text_color(&s_style_status, UI_C_SUBTEXT);
    lv_style_set_text_font(&s_style_status, &s_font_status);

    s_styles_ready = true;
}

/* ===================== 通用构件 ===================== */

static lv_obj_t *ui_make_root(lv_obj_t *parent)
{
    lv_obj_t *root = lv_obj_create(parent);
    lv_obj_remove_style_all(root);
    lv_obj_add_style(root, &s_style_root, LV_PART_MAIN);
    lv_obj_set_size(root, 320, 480);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    return root;
}

static lv_obj_t *ui_make_status(lv_obj_t *root, ui_page_widgets_t *w)
{
    lv_obj_t *bar = lv_obj_create(root);
    lv_obj_set_size(bar, 320, UI_STATUS_H);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_style_bg_color(bar, UI_C_BG, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 4, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    w->status_label = lv_label_create(bar);
    lv_label_set_text(w->status_label, "");
    lv_obj_add_style(w->status_label, &s_style_status, 0);
    lv_obj_set_width(w->status_label, 144);
    lv_label_set_long_mode(w->status_label, LV_LABEL_LONG_DOT);
    lv_obj_align(w->status_label, LV_ALIGN_LEFT_MID, 4, 0);

    w->status_mid_label = lv_label_create(bar);
    lv_label_set_text(w->status_mid_label, "");
    lv_obj_add_style(w->status_mid_label, &s_style_status, 0);
    lv_obj_set_width(w->status_mid_label, 160);
    lv_label_set_long_mode(w->status_mid_label, LV_LABEL_LONG_DOT);
    lv_obj_align(w->status_mid_label, LV_ALIGN_LEFT_MID, 150, 0);

    w->status_right_label = lv_label_create(bar);
    lv_label_set_text(w->status_right_label, "");
    lv_obj_add_style(w->status_right_label, &s_style_status, 0);
    lv_obj_align(w->status_right_label, LV_ALIGN_RIGHT_MID, -4, 0);

    return bar;
}

static lv_obj_t *ui_make_content(lv_obj_t *root)
{
    lv_obj_t *content = lv_obj_create(root);
    lv_obj_set_size(content, 320, UI_CONTENT_H);
    lv_obj_set_pos(content, 0, UI_CONTENT_Y);
    lv_obj_set_style_bg_color(content, UI_C_BG, 0);
    lv_obj_set_style_bg_opa(content, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(content, 0, 0);
    lv_obj_set_style_pad_all(content, UI_PAD, 0);
    lv_obj_clear_flag(content, LV_OBJ_FLAG_SCROLLABLE);
    return content;
}

static void ui_set_hint_text(lv_obj_t *bar, const char *text)
{
    if (bar == NULL || text == NULL) {
        return;
    }
    lv_obj_t *label = lv_obj_get_child(bar, 0);
    if (label != NULL) {
        lv_label_set_text(label, text);
    }
}

static lv_obj_t *ui_make_hint(lv_obj_t *root, const char *text)
{
    lv_obj_t *bar = lv_obj_create(root);
    lv_obj_set_size(bar, 320, UI_HINT_H);
    lv_obj_set_pos(bar, 0, 480 - UI_HINT_H);
    lv_obj_set_style_bg_color(bar, UI_C_BG, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 2, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *label = lv_label_create(bar);
    lv_label_set_text(label, text);
    lv_obj_add_style(label, &s_style_hint_bar, 0);
    lv_obj_set_width(label, 312);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(label, LV_ALIGN_LEFT_MID, 0, 0);
    return bar;
}

/** 从外部（语音对话 / 解题结果）替换某页的底部提示文案（状态与操作提示共用这一条）。 */
void ui_pages_set_page_hint(ui_page_t page, const char *text)
{
    if (page < 0 || page >= PAGE_COUNT || text == NULL) {
        return;
    }
    ui_set_hint_text(s_pages[page].hint, text);
}

static lv_obj_t *ui_make_label(lv_obj_t *parent, const char *text, bool title)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_add_style(label, title ? &s_style_title : &s_style_body, 0);
    lv_obj_set_width(label, 280);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    return label;
}

static void ui_center_label(lv_obj_t *label)
{
    if (label == NULL) {
        return;
    }
    lv_obj_set_width(label, 304);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
}

static lv_obj_t *ui_make_title(lv_obj_t *parent, const char *text)
{
    lv_obj_t *label = ui_make_label(parent, text, true);
    lv_obj_set_width(label, 304);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    return label;
}

static lv_obj_t *ui_make_card(lv_obj_t *parent)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_size(card, 280, 96);
    lv_obj_remove_style_all(card);
    lv_obj_add_style(card, &s_style_card, LV_PART_MAIN);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    return card;
}

/* ===================== 公开接口：给别的 UI 模块建标签 ===================== */

const lv_font_t *ui_pages_read_font(void)
{
    return &s_font_read16;
}

lv_obj_t *ui_pages_make_label(lv_obj_t *parent, const char *text, bool title)
{
    return ui_make_label(parent, text, title);
}

static lv_obj_t *ui_make_list_item_ex2(lv_obj_t *parent, const char *text, const char *sub,
                                       lv_obj_t **out_main, lv_obj_t **out_sub)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, 280, 34);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 2, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *label = lv_label_create(row);
    lv_label_set_text(label, text);
    lv_obj_add_style(label, &s_style_body, 0);
    lv_obj_align(label, LV_ALIGN_LEFT_MID, 0, 0);

    if (s_build_page >= 0 && s_build_page < (int)PAGE_COUNT) {
        uint8_t n = s_item_count[s_build_page];
        if (n < UI_MAX_ITEMS) {
            const char *t = text;
            while (*t == ' ') {
                t++;
            }
            if (*t == '>') {
                t++;
                while (*t == ' ') {
                    t++;
                }
            }
            snprintf(s_items[s_build_page][n].text, UI_ITEM_TEXT_MAX, "%s", t);
            s_items[s_build_page][n].row = row;
            s_items[s_build_page][n].label = label;
            s_item_count[s_build_page] = n + 1;
        }
    }

    if (out_main != NULL) {
        *out_main = label;
    }
    if (sub != NULL) {
        lv_obj_t *right = lv_label_create(row);
        lv_label_set_text(right, sub);
        lv_obj_add_style(right, &s_style_hint, 0);
        lv_obj_align(right, LV_ALIGN_RIGHT_MID, 0, 0);
        if (out_sub != NULL) {
            *out_sub = right;
        }
    }
    return row;
}

static lv_obj_t *ui_make_list_item_ex(lv_obj_t *parent, const char *text, const char *sub,
                                      lv_obj_t **out_sub)
{
    return ui_make_list_item_ex2(parent, text, sub, NULL, out_sub);
}

static lv_obj_t *ui_make_list_item(lv_obj_t *parent, const char *text, const char *sub)
{
    return ui_make_list_item_ex(parent, text, sub, NULL);
}

/* ===================== 各页内容 ===================== */

static lv_img_dsc_t s_oobe_bg_dsc;

static void ui_oobe_bg_init(void)
{
    s_oobe_bg_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
    s_oobe_bg_dsc.header.w = UI_WIFI_BG_WIDTH;
    s_oobe_bg_dsc.header.h = UI_WIFI_BG_HEIGHT;
    s_oobe_bg_dsc.data_size = UI_WIFI_BG_PIXELS * 2;
    s_oobe_bg_dsc.data = (uint8_t *)(uintptr_t)ui_wifi_bg;
}

static lv_img_dsc_t s_unibg_dsc;

static void ui_unibg_bg_init(void)
{
    s_unibg_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
    s_unibg_dsc.header.w = UI_UNIBG_WIDTH;
    s_unibg_dsc.header.h = UI_UNIBG_HEIGHT;
    s_unibg_dsc.data_size = UI_UNIBG_PIXELS * 2;
    s_unibg_dsc.data = (uint8_t *)(uintptr_t)ui_unibg;
}

static void ui_apply_wallpaper(lv_obj_t *root, lv_obj_t *status, lv_obj_t *content,
                               lv_obj_t *hint)
{
    lv_obj_t *bg = lv_img_create(root);
    lv_img_set_src(bg, &s_unibg_dsc);
    lv_obj_set_pos(bg, 0, 0);
    lv_obj_move_to_index(bg, 0);

    lv_obj_set_style_bg_opa(status, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(hint, LV_OPA_TRANSP, 0);
}

static void ui_build_oobe(lv_obj_t *content)
{
    lv_obj_t *root = lv_obj_get_parent(content);

    lv_obj_t *bg = lv_img_create(root);
    lv_img_set_src(bg, &s_oobe_bg_dsc);
    lv_obj_set_pos(bg, 0, 0);
    lv_obj_move_to_index(bg, 0);

    lv_obj_set_style_bg_opa(s_pages[PAGE_OOBE].status, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(s_pages[PAGE_OOBE].hint, LV_OPA_TRANSP, 0);

    lv_obj_add_flag(s_pages[PAGE_OOBE].status, LV_OBJ_FLAG_HIDDEN);

    s_oobe_state_label = ui_make_label(content, "等待连接网络", false);
    lv_obj_set_width(s_oobe_state_label, 320);
    lv_obj_set_style_text_align(s_oobe_state_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_oobe_state_label, 0, 312);

    lv_obj_t *item1 = ui_make_list_item(content, "连接 Wi-Fi 网络", NULL);
    lv_obj_set_size(item1, 280, 44);
    lv_obj_set_pos(item1, 20, 348);
    lv_obj_set_style_bg_color(item1, UI_C_SELECT, 0);
    lv_obj_set_style_bg_opa(item1, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(item1, 12, 0);
    lv_obj_set_style_border_width(item1, 2, 0);
    lv_obj_set_style_border_color(item1, UI_C_ACCENT, 0);
    lv_obj_t *item1_label = lv_obj_get_child(item1, 0);
    if (item1_label) {
        lv_obj_set_width(item1_label, 268);
        lv_obj_set_style_text_align(item1_label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(item1_label, UI_C_ACCENT, 0);
    }
}

void ui_pages_set_pair_state(int state)
{
    if (s_oobe_state_label == NULL) {
        return;
    }
    const char *text;
    switch (state) {
    case UI_PAIR_STATE_PENDING:
        text = "· 连接中…";
        break;
    case UI_PAIR_STATE_READY:
        text = "· 已联网";
        break;
    case UI_PAIR_STATE_FAILED:
        text = "· 连接失败，正在自动重试";
        break;
    default:
        text = "等待连接网络";
        break;
    }
    lv_label_set_text(s_oobe_state_label, text);
}

/* 1. 主仪表盘 (PAGE_HOME) */
#define HOME_GRID_COLS UI_HOME_GRID_COLS
#define HOME_GRID_ROWS UI_HOME_GRID_ROWS

static const char *s_home_item_names[UI_HOME_ICON_COUNT] = {
    "拍题导学", "语音提问", "学科卡片", "电子书架", "专注番茄", "拍照识物", "系统设置"
};

static lv_img_dsc_t s_home_icon_dsc[UI_HOME_ICON_COUNT];

static void ui_home_icons_init(void)
{
    static const uint16_t *data[UI_HOME_ICON_COUNT] = {
        ui_home_icon_0, ui_home_icon_1, ui_home_icon_2, ui_home_icon_3,
        ui_home_icon_4, ui_home_icon_5, ui_home_icon_6
    };
    int i;
    for (i = 0; i < UI_HOME_ICON_COUNT; i++) {
        s_home_icon_dsc[i].header.cf = LV_IMG_CF_TRUE_COLOR;
        s_home_icon_dsc[i].header.w = UI_HOME_ICON_W;
        s_home_icon_dsc[i].header.h = UI_HOME_ICON_H;
        s_home_icon_dsc[i].data_size = UI_HOME_ICON_PIXELS * 2;
        s_home_icon_dsc[i].data = (uint8_t *)(uintptr_t)data[i];
    }
}

static void ui_home_grid_pos(int idx, lv_coord_t *x, lv_coord_t *y)
{
    static const lv_coord_t col_x[HOME_GRID_COLS] = {
        UI_HOME_COL_X0, UI_HOME_COL_X1, UI_HOME_COL_X2, UI_HOME_COL_X3
    };
    static const lv_coord_t row_y[HOME_GRID_ROWS] = {
        UI_HOME_ROW_Y0, UI_HOME_ROW_Y1
    };
    *x = col_x[idx % HOME_GRID_COLS];
    *y = row_y[idx / HOME_GRID_COLS];
}

static void ui_home_render(void)
{
    int i;
    for (i = 0; i < UI_HOME_ICON_COUNT; i++) {
        if (s_home_label[i] != NULL) {
            lv_obj_set_style_text_color(s_home_label[i],
                                        (i == s_home_sel) ? UI_C_ACCENT : UI_C_TEXT, 0);
        }
    }
    if (s_home_sel_frame != NULL) {
        lv_coord_t x, y;
        ui_home_grid_pos(s_home_sel, &x, &y);
        lv_obj_set_pos(s_home_sel_frame, x - 2, y - 2);
    }
}

int ui_pages_home_move(int dx, int dy)
{
    int col = s_home_sel % HOME_GRID_COLS;
    int row = s_home_sel / HOME_GRID_COLS;
    if (dx != 0) {
        col += dx;
        if (col < 0) {
            col = 0;
        }
        if (col >= HOME_GRID_COLS) {
            col = HOME_GRID_COLS - 1;
        }
    }
    if (dy != 0) {
        row += dy;
        if (row < 0) {
            row = 0;
        }
        if (row >= HOME_GRID_ROWS) {
            row = HOME_GRID_ROWS - 1;
        }
    }
    s_home_sel = row * HOME_GRID_COLS + col;
    /* 最后一格是空的（8 格只用 7 格）：光标不许停在空格上，
     * 否则用户选中一片空白、按下去什么都不会发生。 */
    if (s_home_sel >= UI_HOME_ICON_COUNT) {
        s_home_sel = UI_HOME_ICON_COUNT - 1;
    }
    ui_home_render();
    return s_home_sel;
}

int ui_pages_home_index(void)
{
    return s_home_sel;
}

void ui_pages_home_reset(void)
{
    s_home_sel = 0;
    ui_home_render();
}

static void ui_build_home(lv_obj_t *content)
{
    lv_obj_t *root = lv_obj_get_parent(content);

    lv_obj_t *layer = lv_obj_create(root);
    lv_obj_remove_style_all(layer);
    lv_obj_set_size(layer, 320, 480);
    lv_obj_set_pos(layer, 0, 0);
    lv_obj_set_style_bg_opa(layer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(layer, 0, 0);
    lv_obj_set_style_pad_all(layer, 0, 0);
    lv_obj_clear_flag(layer, LV_OBJ_FLAG_SCROLLABLE);

    s_home_sched_title = lv_label_create(layer);
    lv_label_set_text(s_home_sched_title, "");
    lv_obj_add_style(s_home_sched_title, &s_style_title, 0);
    lv_obj_set_width(s_home_sched_title, 304);
    lv_obj_set_pos(s_home_sched_title, 8, 32);

    s_home_sched_body = lv_label_create(layer);
    lv_label_set_text(s_home_sched_body, "");
    lv_obj_add_style(s_home_sched_body, &s_style_body, 0);
    lv_obj_set_width(s_home_sched_body, 304);
    lv_obj_set_pos(s_home_sched_body, 8, 56);
    lv_obj_add_flag(s_home_sched_title, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_home_sched_body, LV_OBJ_FLAG_HIDDEN);

    /* 今日课程改成横向网格：一行 5 节、最多两行 10 节。 */
    for (int c = 0; c < HOME_SCHED_CELLS; c++) {
        lv_obj_t *cell = lv_label_create(layer);
        lv_label_set_text(cell, "");
        lv_obj_set_width(cell, 60);
        lv_label_set_long_mode(cell, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_font(cell, ui_pages_read_font(), 0);
        lv_obj_set_style_text_color(cell, UI_C_TEXT, 0);
        lv_obj_set_style_text_align(cell, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(cell, 8 + (c % 5) * 60, 54 + (c / 5) * 22);
        lv_obj_add_flag(cell, LV_OBJ_FLAG_HIDDEN);
        s_home_sched_cells[c] = cell;
    }

    int i;
    for (i = 0; i < UI_HOME_ICON_COUNT; i++) {
        lv_coord_t x, y;
        ui_home_grid_pos(i, &x, &y);

        lv_obj_t *icon = lv_img_create(layer);
        lv_img_set_src(icon, &s_home_icon_dsc[i]);
        lv_obj_set_pos(icon, x, y);

        lv_obj_t *label = lv_label_create(layer);
        lv_label_set_text(label, s_home_item_names[i]);
        lv_obj_add_style(label, &s_style_body, 0);
        lv_obj_set_width(label, UI_HOME_ICON_W);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(label, x, y + UI_HOME_ICON_H + UI_HOME_LABEL_GAP);
        s_home_label[i] = label;
    }

    s_home_sel_frame = lv_obj_create(layer);
    lv_obj_remove_style_all(s_home_sel_frame);
    lv_obj_set_size(s_home_sel_frame, UI_HOME_ICON_W + 4, UI_HOME_ICON_H + 4);
    lv_obj_set_style_bg_opa(s_home_sel_frame, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_home_sel_frame, 2, 0);
    lv_obj_set_style_border_color(s_home_sel_frame, UI_C_SUBTEXT, 0);
    lv_obj_set_style_radius(s_home_sel_frame, 12, 0);
    lv_obj_set_style_pad_all(s_home_sel_frame, 0, 0);
    lv_obj_clear_flag(s_home_sel_frame, LV_OBJ_FLAG_SCROLLABLE);

    ui_home_render();
}

/* 2. 拍题取景 (PAGE_CAMERA) */
static void ui_build_camera(lv_obj_t *content)
{
    int i;
    for (i = 0; i < 2; i++) {
        memset(&s_preview_dsc[i], 0, sizeof(s_preview_dsc[i]));
        s_preview_dsc[i].header.cf = LV_IMG_CF_TRUE_COLOR;
        s_preview_dsc[i].header.w = PREVIEW_W;
        s_preview_dsc[i].header.h = PREVIEW_H;
        s_preview_dsc[i].data = NULL;
        s_preview_dsc[i].data_size = PREVIEW_BYTES;
    }

    /* 2026-12-16 界面重排：标题 + 圆角取景框 + 提示，替换原来贴顶的裸图。 */
    lv_obj_t *title = ui_make_title(content, "拍题导学");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);
    s_camera_title = title;

    lv_obj_t *img = lv_img_create(content);
    /* ⚠ 不要在这里用 data==NULL 的 dsc 调 lv_img_set_src：
       LVGL 的 lv_img_decoder_get_info 对 variable 源遇到 data==NULL 会直接
       返回 LV_RES_INV 且不填 header —— 对象拿到的是栈上垃圾 w/h/cf，
       这种对象可能再也画不出来。等第一帧真到了再 set_src。 */
    lv_obj_set_size(img, PREVIEW_W, PREVIEW_H);
    lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_radius(img, 14, 0);
    lv_obj_set_style_clip_corner(img, true, 0);
    lv_obj_set_style_border_width(img, 2, 0);
    lv_obj_set_style_border_color(img, UI_C_ACCENT, 0);
    lv_obj_set_style_border_opa(img, LV_OPA_40, 0);
    lv_obj_align(img, LV_ALIGN_TOP_MID, 0, UI_CAMERA_PREVIEW_Y);
    s_camera_img = img;

    lv_obj_t *box = lv_obj_create(content);
    lv_obj_set_size(box, UI_AF_BOX_W_FOCUSING, UI_AF_BOX_H_FOCUSING);
    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(box, 3, 0);
    lv_obj_set_style_border_color(box, UI_AF_COLOR_FOCUSING, 0);
    lv_obj_set_style_radius(box, 10, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_pos(box, UI_AF_PREVIEW_CX - UI_AF_BOX_W_FOCUSING / 2,
                   UI_AF_PREVIEW_CY - UI_AF_BOX_H_FOCUSING / 2);
    lv_obj_add_flag(box, LV_OBJ_FLAG_HIDDEN);
    s_af_box = box;

    /* 提交中遮罩：盖住取景画面（画面已冻结），中间转圈 + 文案 */
    lv_obj_t *mask = lv_obj_create(content);
    lv_obj_set_size(mask, PREVIEW_W, PREVIEW_H);
    lv_obj_set_style_radius(mask, 14, 0);
    lv_obj_set_style_clip_corner(mask, true, 0);
    lv_obj_set_style_bg_color(mask, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(mask, LV_OPA_60, 0);
    lv_obj_set_style_border_width(mask, 0, 0);
    lv_obj_set_style_pad_all(mask, 0, 0);
    lv_obj_align(mask, LV_ALIGN_TOP_MID, 0, UI_CAMERA_PREVIEW_Y);
    lv_obj_add_flag(mask, LV_OBJ_FLAG_HIDDEN);
    s_camera_mask = mask;

    lv_obj_t *spin = lv_spinner_create(mask, 1000, 60);
    lv_obj_set_size(spin, 40, 40);
    lv_obj_align(spin, LV_ALIGN_CENTER, 0, -18);
    lv_obj_set_style_arc_width(spin, 4, LV_PART_MAIN);
    lv_obj_set_style_arc_width(spin, 4, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(spin, lv_color_hex(0xFFFFFF), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(spin, LV_OPA_40, LV_PART_MAIN);

    lv_obj_t *busy = lv_label_create(mask);
    lv_label_set_text(busy, "正在识别题目…");
    lv_obj_set_style_text_color(busy, UI_C_ON_DARK, 0);
    lv_obj_set_style_text_font(busy, &s_font_title, 0);
    lv_obj_align(busy, LV_ALIGN_CENTER, 0, 30);
    s_camera_busy = busy;

    lv_obj_t *tip = ui_make_label(content, "把题目放进取景框，保持平稳", false);
    ui_center_label(tip);
    lv_obj_align(tip, LV_ALIGN_TOP_MID, 0, UI_CAMERA_PREVIEW_Y + PREVIEW_H + 12);
    lv_obj_set_style_text_color(tip, UI_C_SUBTEXT, 0);
    s_camera_tip = tip;
}

/** 这次进拍照页是「识物」还是「拍题」—— 标题/提示/忙碌文案跟着换。 */
void ui_pages_camera_set_identify(bool on)
{
    s_camera_identify = on;
    if (s_camera_title != NULL) {
        lv_label_set_text(s_camera_title, on ? "拍照识物" : "拍题导学");
    }
    if (s_camera_tip != NULL) {
        lv_label_set_text(s_camera_tip, on ? "把要认的东西放进取景框" : "把题目放进取景框，保持平稳");
    }
    if (s_camera_busy != NULL) {
        lv_label_set_text(s_camera_busy, on ? "正在识别…" : "正在识别题目…");
    }
}

void ui_pages_camera_set_busy(int busy)
{
    /* 提交中：冻结取景（不再接收新预览帧，画面停在拍摄那一刻），
     * 在冻结画面上盖半透明遮罩 + 转圈 + 「正在识别…」。 */
    if (s_camera_mask != NULL) {
        if (busy) {
            lv_obj_clear_flag(s_camera_mask, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(s_camera_mask);
        } else {
            lv_obj_add_flag(s_camera_mask, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_camera_tip != NULL) {
        if (busy) {
            lv_obj_add_flag(s_camera_tip, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_clear_flag(s_camera_tip, LV_OBJ_FLAG_HIDDEN);
        }
    }
    s_camera_frozen = (busy != 0);
    s_camera_busy_flag = (busy != 0);
}

int ui_pages_camera_is_busy(void)
{
    return s_camera_busy_flag;
}

static void ui_af_apply_state(af_state_t st)
{
    if (s_af_box == NULL) {
        return;
    }
    int w = UI_AF_BOX_W_FOCUSING;
    int h = UI_AF_BOX_H_FOCUSING;
    switch (st) {
    case AF_STATE_FOCUSING:
        lv_obj_set_style_border_color(s_af_box, UI_AF_COLOR_FOCUSING, 0);
        break;
    case AF_STATE_FOCUSED:
        w = UI_AF_BOX_W_FOCUSED;
        h = UI_AF_BOX_H_FOCUSED;
        lv_obj_set_style_border_color(s_af_box, UI_C_ACCENT, 0);
        break;
    case AF_STATE_TIMEOUT:
        lv_obj_set_style_border_color(s_af_box, UI_C_WARN, 0);
        if (!s_af_timeout_shown) {
            s_af_timeout_shown = true;
            ui_show_friendly_error(ERR_CAM_AF_FAIL);
        }
        break;
    default:
        lv_obj_add_flag(s_af_box, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_set_size(s_af_box, w, h);
    lv_obj_set_pos(s_af_box, UI_AF_PREVIEW_CX - w / 2, UI_AF_PREVIEW_CY - h / 2);
    lv_obj_clear_flag(s_af_box, LV_OBJ_FLAG_HIDDEN);
}

void ui_pages_camera_enter(void)
{
    /* 诊断：确认取景器页面确实被进入（日志里应出现这一行）。
     * 若无此行而屏幕停在首页，说明是导航没切页，不是摄像头问题。 */
    Serial.printf("[ui] camera page ENTER\n");
    ui_pages_camera_set_busy(0);
    s_preview_has = false;
    s_af_poll_tick = 0;
    s_af_timeout_shown = false;
    s_af_started = false; /* AF 等相机任务把驱动拉起来后再触发 */
    s_camera_frozen = false;
    preview_pool_set_active(true);
}

void ui_pages_camera_leave(void)
{
    /* 离开拍照页必须复位提交态：否则请求失败/中途离开后 s_camera_busy_flag
     * 与 s_camera_frozen 停在 1，再回拍照页按快门永远提示「正在识别，稍等一下」
     * 且预览被冻结。进页也会复位（enter），这里是离页兜底。 */
    ui_pages_camera_set_busy(0);
    preview_pool_set_active(false);
    if (s_preview_has) {
        preview_pool_release(s_preview_shown);
        s_preview_has = false;
    }
}

void ui_pages_camera_tick(void)
{
    uint8_t idx = 0;
    /* 提交中：画面冻结在拍摄那一刻，新帧不再上屏 */
    if (s_camera_frozen) {
        return;
    }
    if (!preview_pool_take(&idx)) {
        return;
    }
    static uint32_t shown_cnt = 0;
    uint8_t *px = preview_pool_pixels(idx);
    if (px == NULL) {
        preview_pool_release(idx);
        return;
    }
    s_preview_desc = (uint8_t)((s_preview_desc + 1) % 2);
    s_preview_dsc[s_preview_desc].data = px;
    if (s_camera_img != NULL) {
        lv_img_set_src(s_camera_img, &s_preview_dsc[s_preview_desc]);
        lv_obj_clear_flag(s_camera_img, LV_OBJ_FLAG_HIDDEN);
    }
    shown_cnt++;
    if (shown_cnt <= 3 || (shown_cnt % 60u) == 0u) {
        Serial.printf("[ui] preview frame #%u shown (dsc=%d, first=%02X%02X)\n",
                      (unsigned)shown_cnt, (int)s_preview_desc, (unsigned)px[0],
                      (unsigned)px[1]);
    }
    if (s_preview_has) {
        preview_pool_release(s_preview_shown);
    }
    s_preview_shown = idx;
    s_preview_has = true;
}

void ui_pages_camera_af_tick(void)
{
    /*
     * AF 触发时机（按需开合改造后）：驱动可能要 2~3 秒才就绪，所以不能
     * 在 ui_pages_camera_enter() 里立刻触发。这里每次 tick 试一下，
     * 成功了就置位不再重试。
     */
    if (!s_af_started) {
        if (hal_camera_af_start() == HAL_OK) {
            s_af_started = true;
            s_af_poll_tick = 0;
        } else {
            return; /* 驱动还没好，下次再试 */
        }
    }

    s_af_poll_tick++;
    if (s_af_poll_tick < 20) {
        if (s_af_poll_tick != 1) {
            return;
        }
    } else {
        s_af_poll_tick = 0;
    }
    ui_af_apply_state(hal_camera_af_state());
}

/* 3. 解析结果 (PAGE_SOLVE_RESULT) */
/* 识物结果是「答案」，不是「解题」：标题换「识别结果」，并隐藏追问那套 UI
 * （「还有哪里没想明白？」+「口述你的思路」）—— 它俩是从拍题页抄过来的，
 * 识物场景根本用不上（用户 2026-12-16 指出）。 */
static void ui_solve_apply_identify(void)
{
    if (s_solve_title != NULL) {
        lv_label_set_text(s_solve_title, s_solve_identify ? "识别结果" : "解题步骤");
    }
    /* 追问引导句在识物模式不显示 → 重绘正文；底栏提示跟着模式走。 */
    ui_solve_render();
    ui_solve_hint_apply();
}

void ui_pages_set_result_identify(bool on)
{
    s_solve_identify = on;
    ui_solve_apply_identify();
}

bool ui_pages_result_is_identify(void)
{
    return s_solve_identify;
}

static void ui_build_solve_result(lv_obj_t *content)
{
    lv_obj_t *title = ui_make_title(content, "解题步骤");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);
    s_solve_title = title;
    /* 标题下加一条强调色短横线，比光秃秃一行字精神一点 */
    lv_obj_t *bar = lv_obj_create(content);
    lv_obj_set_size(bar, 48, 3);
    lv_obj_set_style_bg_color(bar, UI_C_ACCENT, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_radius(bar, 2, 0);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 26);

    /* 正文视口：标题下直到内容区底（不再留底部按钮/状态行），自己滚动。 */
    s_solve_view = lv_obj_create(content);
    lv_obj_set_size(s_solve_view, 304, UI_CONTENT_H - 2 * UI_PAD - 36);
    lv_obj_align(s_solve_view, LV_ALIGN_TOP_MID, 0, 36);
    lv_obj_set_style_bg_opa(s_solve_view, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_solve_view, 0, 0);
    lv_obj_set_style_pad_all(s_solve_view, 0, 0);
    lv_obj_add_flag(s_solve_view, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_solve_view, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_solve_view, LV_SCROLLBAR_MODE_ON);
    lv_obj_set_style_width(s_solve_view, 2, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(s_solve_view, LV_OPA_COVER, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(s_solve_view, lv_color_hex(0xc7ced8), LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(s_solve_view, 1, LV_PART_SCROLLBAR);

    ui_solve_set_body("1. 先圈出已知条件\n2. 找出它们之间的联系\n3. 一步一步往下推\n4. 回头检查每一步", "");
    ui_solve_apply_identify();   /* 当前是识物结果就把追问 UI 藏掉 */
}

/* 4. 学科卡片包列表 (PAGE_SUBJECT_LIST) */
static void ui_build_subject_list(lv_obj_t *content)
{
    lv_obj_t *title = ui_make_title(content, "学科包");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

    ui_pages_grid_begin(PAGE_SUBJECT_LIST, content, SUBJECT_GRID_COLS, SUBJECT_GRID_ROWS);
    ui_pages_grid_set_layout(PAGE_SUBJECT_LIST, SUBJECT_CELL_W, SUBJECT_CELL_H,
                             &s_font_read16, 1);
    int i;
    for (i = 0; i < UI_MAX_PACKS; i++) {
        lv_obj_t *val = NULL;
        ui_pages_grid_add(PAGE_SUBJECT_LIST, "", &val);
        s_subject_value_labels[i] = val;
    }
    ui_pages_grid_set_origin(PAGE_SUBJECT_LIST, 0, 44);

    s_subject_empty_label = ui_make_label(content, "还没有下载学科包", false);
    ui_center_label(s_subject_empty_label);
    lv_obj_align(s_subject_empty_label, LV_ALIGN_CENTER, 0, 0);
}

/* 5. 翻卡学习 (PAGE_CARD_STUDY) */
#define CARD_BTN_W   136
#define CARD_BTN_H   40
#define CARD_BTN_GAP 8
#define CARD_BTN_X0  12
#define CARD_BTN_Y   304

static void ui_card_render_buttons(void)
{
    uint8_t sel = s_cursor[PAGE_CARD_STUDY];
    for (int i = 0; i < 2; i++) {
        lv_obj_t *btn = s_card_menu_rows[i];
        lv_obj_t *lbl = s_card_menu_labels[i];
        if (btn == NULL || lbl == NULL) {
            continue;
        }
        bool active = (sel == (uint8_t)i);
        lv_obj_set_style_bg_color(btn, active ? UI_C_SELECT : UI_C_CARD, 0);
        lv_obj_set_style_border_color(btn, active ? UI_C_ACCENT : UI_C_LINE, 0);
        lv_obj_set_style_text_color(lbl, active ? UI_C_ACCENT : UI_C_TEXT, 0);
    }
}

extern "C" void ui_pages_card_set_status(const char *text)
{
    if (s_card_status_label != NULL) {
        lv_label_set_text(s_card_status_label, (text != NULL) ? text : "");
    }
}

static void ui_build_card_study(lv_obj_t *content)
{
    lv_obj_t *card = ui_make_card(content);
    lv_obj_set_size(card, 280, 260);
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *label = ui_make_label(card, "", false);
    lv_obj_set_width(label, 272);
    lv_obj_align(label, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_text_font(label, &s_font_read16, 0);
    s_card_label = label;

    lv_obj_t *empty = ui_make_label(card, "还没有打开学科包", false);
    lv_obj_set_width(empty, 240);
    lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(empty, LV_ALIGN_CENTER, 0, 0);
    s_card_empty_label = empty;

    lv_obj_t *pos = ui_make_label(content, "", false);
    lv_obj_set_width(pos, 120);
    lv_obj_set_style_text_align(pos, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align_to(pos, card, LV_ALIGN_BOTTOM_RIGHT, -6, -6);
    s_card_pos_label = pos;

    static const char *btn_titles[2] = { "翻面", "语音追问" };
    for (int i = 0; i < 2; i++) {
        lv_obj_t *btn = lv_obj_create(content);
        lv_obj_remove_style_all(btn);
        lv_obj_set_size(btn, CARD_BTN_W, CARD_BTN_H);
        lv_obj_set_pos(btn, CARD_BTN_X0 + i * (CARD_BTN_W + CARD_BTN_GAP), CARD_BTN_Y);
        lv_obj_set_style_bg_color(btn, UI_C_CARD, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(btn, 10, 0);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_border_color(btn, UI_C_LINE, 0);
        lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *lbl = lv_label_create(btn);
        lv_label_set_text(lbl, btn_titles[i]);
        lv_obj_add_style(lbl, &s_style_body, 0);
        lv_obj_set_width(lbl, CARD_BTN_W - 8);
        lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);

        s_card_menu_rows[i] = btn;
        s_card_menu_labels[i] = lbl;

        snprintf(s_items[PAGE_CARD_STUDY][i].text, UI_ITEM_TEXT_MAX, "%s", btn_titles[i]);
        s_items[PAGE_CARD_STUDY][i].row = btn;
        s_items[PAGE_CARD_STUDY][i].label = lbl;
    }
    s_item_count[PAGE_CARD_STUDY] = 2;

    lv_obj_t *status = ui_make_label(content, "", false);
    ui_center_label(status);
    lv_obj_set_style_text_color(status, UI_C_ACCENT, 0);
    lv_obj_set_pos(status, 0, CARD_BTN_Y + CARD_BTN_H + 14);
    s_card_status_label = status;

    ui_pages_refresh_card_study();
}

/* 6. 番茄专注时钟 (PAGE_POMODORO) */
static void ui_pomodoro_sync_grid(void);

static void ui_build_pomodoro(lv_obj_t *content)
{
    lv_obj_t *time = ui_make_title(content, "25:00");
    lv_obj_set_style_text_font(time, &ui_font_cn_20, 0);
    lv_obj_align(time, LV_ALIGN_TOP_MID, 0, 24);
    s_pomo_time_label = time;

    lv_obj_t *sub = ui_make_label(content, "准备开始", false);
    ui_center_label(sub);
    lv_obj_align(sub, LV_ALIGN_TOP_MID, 0, 62);
    s_pomo_sub_label = sub;

    static const char *items[] = {
        "15 分钟",
        "25 分钟",
        "45 分钟",
        "自定义",
        "开始",
    };
    ui_pages_grid_begin(PAGE_POMODORO, content, 3, 2);
    int i;
    for (i = 0; i < POMO_ITEM_COUNT; i++) {
        if (i == POMO_ITEM_CUSTOM) {
            lv_obj_t *range = NULL;
            ui_pages_grid_add(PAGE_POMODORO, items[i], &range);
            if (range != NULL) {
                lv_label_set_text(range, "5~60");
            }
        } else {
            ui_pages_grid_add(PAGE_POMODORO, items[i], NULL);
        }
    }
    ui_pages_grid_set_origin(PAGE_POMODORO, 0, 110);
    ui_pomodoro_sync_grid();

    lv_obj_t *note = ui_make_label(content, "到点会响一声提示音", false);
    ui_center_label(note);
    lv_obj_align(note, LV_ALIGN_BOTTOM_MID, 0, 0);
}

static void ui_levels_load(void);
static void ui_levels_refresh_labels(void);

/* 8. 系统设置 (PAGE_SETTINGS) */
static void ui_build_settings(lv_obj_t *content)
{
    ui_pages_grid_begin(PAGE_SETTINGS, content, 3, 3);
    lv_obj_t *val = NULL;
    ui_pages_grid_add(PAGE_SETTINGS, "无线网络", NULL);
    ui_pages_grid_add(PAGE_SETTINGS, "音量", &val);
    s_volume_value_label = val;
    ui_pages_grid_add(PAGE_SETTINGS, "屏幕亮度", &val);
    s_brightness_value_label = val;
    ui_pages_grid_add(PAGE_SETTINGS, "固件升级", NULL);
    ui_pages_grid_add(PAGE_SETTINGS, "所在城市", &val);
    s_city_value_label = val;
    ui_pages_grid_add(PAGE_SETTINGS, "存储卡", &val);
    s_storage_value_label = val;
    ui_pages_grid_add(PAGE_SETTINGS, "休眠时间", &val);
    s_sleep_value_label = val;

    ui_levels_load();
    if (s_city_value_label != NULL) {
        lv_label_set_text(s_city_value_label, "未设置");
    }
    if (s_storage_value_label != NULL) {
        lv_label_set_text(s_storage_value_label, "管理");
    }
}

/* ===================== 13. 选择城市 (PAGE_CITY) ===================== */
#define CITY_GRID_COLS    3
#define CITY_VISIBLE_ROWS 6
#define CITY_GRID_CELLS   40

static lv_obj_t *s_city_title = NULL;
static int s_city_level = 0;
static int s_city_prov = 0;

static int ui_city_total(void)
{
    if (s_city_level == 1) {
        return city_db_province_city_count(s_city_prov);
    }
    return city_db_province_count();
}

static const char *ui_city_name_at(int index)
{
    if (s_city_level == 1) {
        const city_db_city_t *c = city_db_city(s_city_prov, index);
        return (c != NULL) ? city_db_city_name(c) : "";
    }
    const city_db_province_t *pv = city_db_province(index);
    return (pv != NULL) ? city_db_province_name(pv) : "";
}

static void ui_city_set_title(const char *text)
{
    if (s_city_title != NULL) {
        lv_label_set_text(s_city_title, (text != NULL) ? text : "");
    }
}

static void ui_city_render(void)
{
    int total = ui_city_total();
    int i;
    for (i = 0; i < total && i < CITY_GRID_CELLS; i++) {
        ui_pages_grid_set_text(PAGE_CITY, i, ui_city_name_at(i));
    }
    ui_pages_grid_set_count(PAGE_CITY, total);
    ui_pages_grid_render(PAGE_CITY);
}

void ui_pages_city_enter(void)
{
    s_city_level = 0;
    s_city_prov = 0;
    ui_pages_cursor_reset(PAGE_CITY);
    ui_city_set_title("选择所在城市");
    ui_city_render();
}

int ui_pages_city_move(int delta)
{
    return ui_pages_grid_move(PAGE_CITY, 0, delta);
}

int ui_pages_city_move_col(int delta)
{
    return ui_pages_grid_move(PAGE_CITY, delta, 0);
}

int ui_pages_city_select(void)
{
    int idx = ui_pages_cursor_index(PAGE_CITY);
    if (idx < 0) {
        return 1;
    }
    if (s_city_level == 0) {
        const city_db_province_t *pv = city_db_province(idx);
        if (pv == NULL) {
            return 1;
        }
        s_city_prov = idx;
        s_city_level = 1;
        ui_pages_cursor_reset(PAGE_CITY);
        ui_city_set_title(city_db_province_name(pv));
        ui_city_render();
        return 0;
    }
    return 1;
}

int ui_pages_city_back(void)
{
    if (s_city_level == 1) {
        s_city_level = 0;
        ui_pages_cursor_reset(PAGE_CITY);
        s_cursor[PAGE_CITY] = (uint8_t)s_city_prov;
        ui_pages_grid_move(PAGE_CITY, 0, 0);
        ui_city_set_title("选择所在城市");
        ui_city_render();
        return 0;
    }
    return 1;
}

const char *ui_pages_city_selected_name(void)
{
    if (s_city_level != 1) {
        return NULL;
    }
    int idx = ui_pages_cursor_index(PAGE_CITY);
    const city_db_city_t *c = city_db_city(s_city_prov, idx);
    return (c != NULL) ? city_db_city_name(c) : NULL;
}

const char *ui_pages_city_selected_code(void)
{
    if (s_city_level != 1) {
        return NULL;
    }
    int idx = ui_pages_cursor_index(PAGE_CITY);
    const city_db_city_t *c = city_db_city(s_city_prov, idx);
    return (c != NULL) ? city_db_city_code(c) : NULL;
}

static void ui_build_city(lv_obj_t *content)
{
    s_city_title = ui_make_title(content, "选择所在城市");
    lv_obj_align(s_city_title, LV_ALIGN_TOP_MID, 0, 0);

    ui_pages_grid_begin(PAGE_CITY, content, CITY_GRID_COLS, CITY_VISIBLE_ROWS);
    int i;
    for (i = 0; i < CITY_GRID_CELLS; i++) {
        ui_pages_grid_add(PAGE_CITY, "", NULL);
    }
    ui_pages_grid_set_origin(PAGE_CITY, 0, 32);
    ui_city_render();
}

/* ===================== 9. Wi-Fi 扫描列表 (PAGE_WIFI_SCAN) ===================== */

#define WIFI_RAW_MAX    16
#define WIFI_GRID_COLS  3
#define WIFI_GRID_ROWS  6
#define WIFI_GRID_CELLS (WIFI_MODEL_MAX_APS + 1)
#define WIFI_GRID_Y     62

static struct WifiApInfo s_wifi_raw[WIFI_RAW_MAX];
static struct WifiApInfo s_wifi_aps[WIFI_MODEL_MAX_APS];
static lv_obj_t *s_wifi_status_label = NULL;
static lv_obj_t *s_wifi_value_labels[WIFI_GRID_CELLS];
static int s_wifi_ap_count = 0;
static int s_wifi_cursor = 0;
static int s_wifi_scroll = 0;
static wifi_conn_state_t s_wifi_conn;
static uint32_t s_wifi_result_seq = 0;
static uint32_t s_wifi_seen_scan_seq = 0;
static char s_wifi_pending_ssid[33];
static bool s_wifi_keep_list = false;
static char s_wifi_connected_ssid[33];

static void ui_build_wifi_scan(lv_obj_t *content)
{
    lv_obj_t *title = ui_make_title(content, "选择无线网络");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

    s_wifi_status_label = ui_make_label(content, "正在搜索附近的无线网络…", false);
    lv_obj_align(s_wifi_status_label, LV_ALIGN_TOP_MID, 0, 28);
    lv_obj_set_style_text_align(s_wifi_status_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_wifi_status_label, UI_C_SUBTEXT, 0);

    lv_obj_t *sep = lv_obj_create(content);
    lv_obj_set_size(sep, 288, 1);
    lv_obj_set_pos(sep, 0, 52);
    lv_obj_set_style_bg_color(sep, UI_C_LINE, 0);
    lv_obj_set_style_bg_opa(sep, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_clear_flag(sep, LV_OBJ_FLAG_SCROLLABLE);

    ui_pages_grid_begin(PAGE_WIFI_SCAN, content, WIFI_GRID_COLS, WIFI_GRID_ROWS);
    int i;
    for (i = 0; i < WIFI_GRID_CELLS; i++) {
        lv_obj_t *val = NULL;
        ui_pages_grid_add(PAGE_WIFI_SCAN, "", &val);
        s_wifi_value_labels[i] = val;
    }
    ui_pages_grid_set_origin(PAGE_WIFI_SCAN, 0, WIFI_GRID_Y);
}

static void ui_wifi_render_rows(void)
{
    char buf[UI_ITEM_TEXT_MAX];
    char meta[16];
    int i;
    /* 扫描进行中：列表区留空，只在顶部显示「正在扫描…」，不要一上来就甩一个重新扫描按钮。 */
    if (s_wifi_conn.phase == WIFI_CONN_SCANNING) {
        ui_pages_grid_set_count(PAGE_WIFI_SCAN, 0);
        ui_pages_grid_render(PAGE_WIFI_SCAN);
        return;
    }
    for (i = 0; i < s_wifi_ap_count && i < WIFI_MODEL_MAX_APS; i++) {
        int connected = (s_wifi_connected_ssid[0] != '\0' &&
                         strcmp(s_wifi_aps[i].ssid, s_wifi_connected_ssid) == 0);
        wifi_model_format_row(buf, sizeof(buf), &s_wifi_aps[i], connected);
        const char *name = buf;
        const char *bars = strstr(buf, " ");
        if (bars != NULL) {
            name = bars + 1;
        }
        ui_pages_grid_set_text(PAGE_WIFI_SCAN, i, name);
        wifi_model_format_meta(meta, sizeof(meta), &s_wifi_aps[i], connected);
        if (meta[0] == '\0') {
            snprintf(meta, sizeof(meta), "%s",
                     wifi_model_level_text(wifi_model_signal_level(s_wifi_aps[i].rssi)));
        }
        ui_pages_grid_set_value(PAGE_WIFI_SCAN, i, meta);
    }
    /* 有结果：列表 + 末尾「重新扫描」；没结果：只显示「重新扫描」。 */
    ui_pages_grid_set_text(PAGE_WIFI_SCAN, s_wifi_ap_count, "重新扫描");
    ui_pages_grid_set_value(PAGE_WIFI_SCAN, s_wifi_ap_count, "再扫一次");

    ui_pages_grid_set_count(PAGE_WIFI_SCAN, s_wifi_ap_count + 1);
    ui_pages_grid_render(PAGE_WIFI_SCAN);
}

static void ui_wifi_render_status(void)
{
    if (s_wifi_status_label == NULL) {
        return;
    }
    const char *text = wifi_conn_hint(&s_wifi_conn);
    if (s_wifi_conn.phase == WIFI_CONN_SCANNING) {
        text = "正在扫描附近的 WiFi…";
        lv_obj_set_style_text_color(s_wifi_status_label, UI_C_ACCENT, 0);
    } else if (s_wifi_conn.phase == WIFI_CONN_IDLE && s_wifi_ap_count == 0) {
        text = "附近没搜到 WiFi，请靠近路由器后重试";
        lv_obj_set_style_text_color(s_wifi_status_label, UI_C_SUBTEXT, 0);
    } else if (s_wifi_conn.phase == WIFI_CONN_IDLE) {
        text = "";
        lv_obj_set_style_text_color(s_wifi_status_label, UI_C_SUBTEXT, 0);
    }
    lv_label_set_text(s_wifi_status_label, text);
}

static void ui_wifi_take_scan_results(void)
{
    int n = net_wifi_get_cached_scan(s_wifi_raw, WIFI_RAW_MAX);
    if (n <= 0) {
        s_wifi_ap_count = 0;
        wifi_conn_scan_finish(&s_wifi_conn, 0);
        ui_wifi_render_rows();
        ui_wifi_render_status();
        return;
    }
    n = wifi_model_sort_aps(s_wifi_raw, n);
    char saved[33];
    if (!net_wifi_get_saved_ssid(saved, sizeof(saved))) {
        saved[0] = '\0';
    }
    wifi_model_mark_saved(s_wifi_raw, n, saved);
    if (n > WIFI_MODEL_MAX_APS) {
        n = WIFI_MODEL_MAX_APS;
    }
    memcpy(s_wifi_aps, s_wifi_raw, (size_t)n * sizeof(struct WifiApInfo));
    s_wifi_ap_count = n;
    s_wifi_scroll = 0;
    wifi_conn_scan_finish(&s_wifi_conn, n);
    ui_wifi_render_rows();
    s_wifi_cursor = ui_pages_cursor_index(PAGE_WIFI_SCAN);
    ui_wifi_render_status();
}

void ui_pages_wifi_scan_keep_list_on_return(void)
{
    s_wifi_keep_list = true;
}

void ui_pages_wifi_scan_enter(uint32_t now_ms)
{
    if (s_wifi_keep_list) {
        s_wifi_keep_list = false;
        ui_wifi_render_rows();
        ui_wifi_render_status();
        return;
    }
    if (s_wifi_conn.phase == WIFI_CONN_CONNECTING) {
        ui_wifi_render_rows();
        ui_wifi_render_status();
        return;
    }
    wifi_conn_state_init(&s_wifi_conn);
    s_wifi_ap_count = 0;
    s_wifi_cursor = 0;
    s_wifi_scroll = 0;
    ui_pages_cursor_reset(PAGE_WIFI_SCAN);
    s_wifi_result_seq = net_wifi_connect_result_seq();
    net_wifi_request_scan();
    wifi_conn_scan_start(&s_wifi_conn, now_ms);
    ui_wifi_render_rows();
    ui_wifi_render_status();
}

void ui_pages_wifi_scan_tick(uint32_t now_ms)
{
    if (s_wifi_conn.phase == WIFI_CONN_SCANNING) {
        uint32_t seq = net_wifi_scan_seq();
        if (seq != s_wifi_seen_scan_seq && net_wifi_scan_cache_ready()) {
            s_wifi_seen_scan_seq = seq;
            ui_wifi_take_scan_results();
        } else if (wifi_conn_scan_expired(&s_wifi_conn, now_ms)) {
            wifi_conn_scan_finish(&s_wifi_conn, 0);
            ui_wifi_render_rows();
            ui_wifi_render_status();
        }
    }

    if (s_wifi_conn.phase == WIFI_CONN_CONNECTING) {
        if (net_wifi_connect_result_seq() != s_wifi_result_seq) {
            s_wifi_result_seq = net_wifi_connect_result_seq();
            bool ok = (net_wifi_connect_result() == 1);
            wifi_conn_connect_finish(&s_wifi_conn, ok);
            if (ok) {
                snprintf(s_wifi_connected_ssid, sizeof(s_wifi_connected_ssid), "%s",
                         s_wifi_pending_ssid);
                char saved[33];
                if (net_wifi_get_saved_ssid(saved, sizeof(saved))) {
                    wifi_model_mark_saved(s_wifi_aps, s_wifi_ap_count, saved);
                    ui_wifi_render_rows();
                }
            }
            ui_wifi_render_status();
        } else if (wifi_conn_connect_expired(&s_wifi_conn, now_ms)) {
            wifi_conn_connect_finish(&s_wifi_conn, false);
            ui_wifi_render_status();
        }
    }
}

int ui_pages_wifi_scan_move(int delta)
{
    int c = ui_pages_grid_move(PAGE_WIFI_SCAN, 0, delta);
    s_wifi_cursor = c;
    ui_wifi_render_rows();
    return c;
}

int ui_pages_wifi_scan_move_col(int delta)
{
    int c = ui_pages_grid_move(PAGE_WIFI_SCAN, delta, 0);
    s_wifi_cursor = c;
    ui_wifi_render_rows();
    return c;
}

void ui_pages_wifi_scan_connect(const char *ssid, const char *password, uint32_t now_ms)
{
    if (ssid == NULL || ssid[0] == '\0') {
        return;
    }
    wifi_conn_connect_start(&s_wifi_conn, ssid, now_ms);
    snprintf(s_wifi_pending_ssid, sizeof(s_wifi_pending_ssid), "%s", ssid);
    s_wifi_result_seq = net_wifi_connect_result_seq();
    net_wifi_submit_connect(ssid, password ? password : "");
    ui_wifi_render_status();
}

void ui_pages_wifi_scan_action(uint32_t now_ms)
{
    if (s_wifi_conn.phase == WIFI_CONN_CONNECTING) {
        return;
    }
    s_wifi_cursor = ui_pages_cursor_index(PAGE_WIFI_SCAN);
    if (s_wifi_cursor < 0) {
        s_wifi_cursor = 0;
    }
    if (s_wifi_cursor >= s_wifi_ap_count) {
        s_wifi_ap_count = 0;
        s_wifi_cursor = 0;
        s_wifi_scroll = 0;
        ui_pages_cursor_reset(PAGE_WIFI_SCAN);
        net_wifi_request_scan();
        wifi_conn_scan_start(&s_wifi_conn, now_ms);
        ui_wifi_render_rows();
        ui_wifi_render_status();
        return;
    }
    const struct WifiApInfo *ap = &s_wifi_aps[s_wifi_cursor];
    if (ap->is_encrypted) {
        ui_pages_keyboard_enter(ap->ssid, true, now_ms);
        ui_router_go(PAGE_KEYBOARD);
        return;
    }
    ui_pages_wifi_scan_connect(ap->ssid, "", now_ms);
}

/* ===================== 10. 虚拟键盘 (PAGE_KEYBOARD) ===================== */

#define KEY_ROWS      6
#define KEY_COLS      10
#define KEY_ROW_H     38
#define KEY_TOP_Y     74
#define KEY_IDLE_MS   60000UL

#define NUM_KEY_ROWS  5
#define NUM_KEY_COLS  3
#define NUM_KEY_W     92
#define NUM_KEY_H     40
#define NUM_KEY_GAP   6
#define NUM_KEY_X0    4
#define NUM_KEY_TOP_Y 64
#define NUM_ACT_GAP_Y 12

typedef enum {
    K_CHAR = 0,
    K_SHIFT,
    K_SPACE,
    K_BACK,
    K_LEFT,
    K_RIGHT,
    K_MASK,
    K_CLEAR,
    K_OK,
    K_LAYER,
    K_NONE,
} keypad_key_act_t;

typedef struct {
    const char *label;
    char ch;
    keypad_key_act_t act;
} keypad_key_t;

static const keypad_key_t s_key_rows_alpha[KEY_ROWS][KEY_COLS] = {
    { { NULL, 'q', K_CHAR }, { NULL, 'w', K_CHAR }, { NULL, 'e', K_CHAR },
      { NULL, 'r', K_CHAR }, { NULL, 't', K_CHAR }, { NULL, 'y', K_CHAR },
      { NULL, 'u', K_CHAR }, { NULL, 'i', K_CHAR }, { NULL, 'o', K_CHAR },
      { NULL, 'p', K_CHAR } },
    { { NULL, 'a', K_CHAR }, { NULL, 's', K_CHAR }, { NULL, 'd', K_CHAR },
      { NULL, 'f', K_CHAR }, { NULL, 'g', K_CHAR }, { NULL, 'h', K_CHAR },
      { NULL, 'j', K_CHAR }, { NULL, 'k', K_CHAR }, { NULL, 'l', K_CHAR },
      { NULL, '-', K_CHAR } },
    { { NULL, 'z', K_CHAR }, { NULL, 'x', K_CHAR }, { NULL, 'c', K_CHAR },
      { NULL, 'v', K_CHAR }, { NULL, 'b', K_CHAR }, { NULL, 'n', K_CHAR },
      { NULL, 'm', K_CHAR }, { NULL, ',', K_CHAR }, { NULL, '.', K_CHAR },
      { NULL, '/', K_CHAR } },
    { { "123", 0, K_LAYER }, { "空格", 0, K_SPACE },
      { "大小写", 0, K_SHIFT }, { "退格", 0, K_BACK } },
    { { "左移", 0, K_LEFT }, { "右移", 0, K_RIGHT },
      { "显/隐", 0, K_MASK }, { "清除", 0, K_CLEAR } },
    { { "确认并连接", 0, K_OK } },
};

static const keypad_key_t s_key_rows_digit[KEY_ROWS][KEY_COLS] = {
    { { NULL, '1', K_CHAR }, { NULL, '2', K_CHAR }, { NULL, '3', K_CHAR } },
    { { NULL, '4', K_CHAR }, { NULL, '5', K_CHAR }, { NULL, '6', K_CHAR } },
    { { NULL, '7', K_CHAR }, { NULL, '8', K_CHAR }, { NULL, '9', K_CHAR } },
    { { NULL, 0, K_NONE },  { NULL, '0', K_CHAR }, { NULL, 0, K_NONE } },
    { { "退格", 0, K_BACK }, { "清除", 0, K_CLEAR }, { "确定", 0, K_OK } },
    { { NULL, 0, K_NONE } },
};

static const keypad_key_t s_key_rows_sym[KEY_ROWS][KEY_COLS] = {
    { { NULL, '1', K_CHAR }, { NULL, '2', K_CHAR }, { NULL, '3', K_CHAR },
      { NULL, '4', K_CHAR }, { NULL, '5', K_CHAR }, { NULL, '6', K_CHAR },
      { NULL, '7', K_CHAR }, { NULL, '8', K_CHAR }, { NULL, '9', K_CHAR },
      { NULL, '0', K_CHAR } },
    { { NULL, '!', K_CHAR }, { NULL, '@', K_CHAR }, { NULL, '#', K_CHAR },
      { NULL, '$', K_CHAR }, { NULL, '%', K_CHAR }, { NULL, '^', K_CHAR },
      { NULL, '&', K_CHAR }, { NULL, '*', K_CHAR }, { NULL, '(', K_CHAR },
      { NULL, ')', K_CHAR } },
    { { NULL, '-', K_CHAR }, { NULL, '_', K_CHAR }, { NULL, '+', K_CHAR },
      { NULL, '=', K_CHAR }, { NULL, '[', K_CHAR }, { NULL, ']', K_CHAR },
      { NULL, '{', K_CHAR }, { NULL, '}', K_CHAR }, { NULL, ';', K_CHAR },
      { NULL, ':', K_CHAR } },
    { { "ABC", 0, K_LAYER }, { "空格", 0, K_SPACE },
      { "大小写", 0, K_SHIFT }, { "退格", 0, K_BACK } },
    { { "左移", 0, K_LEFT }, { "右移", 0, K_RIGHT },
      { "显/隐", 0, K_MASK }, { "清除", 0, K_CLEAR } },
    { { "确认并连接", 0, K_OK } },
};

static const uint8_t s_key_count[KEY_ROWS] = { 10, 10, 10, 4, 4, 1 };
static const uint16_t s_key_w[KEY_ROWS] = { 30, 30, 30, 75, 75, 300 };

static const uint8_t s_key_count_digit[KEY_ROWS] = { 3, 3, 3, 3, 3, 0 };

static lv_obj_t *s_key_obj[KEY_ROWS][KEY_COLS];
static lv_obj_t *s_key_label[KEY_ROWS][KEY_COLS];
static lv_obj_t *s_key_title_label = NULL;
static lv_obj_t *s_key_input_label = NULL;
static lv_obj_t *s_key_range_label = NULL;
static keypad_editor_t s_keypad;
static int s_key_row = 0;
static int s_key_col = 0;
static int s_key_layer = 0;
static bool s_key_confirmed = false;
static uint32_t s_key_last_ms = 0;
static char s_key_input_line[KEYPAD_MAX_TEXT + 16];
static char s_key_title[64];
static char s_key_target[33];

static const keypad_key_t (*s_key_current_rows(void))[KEY_COLS]
{
    if (s_key_layer == 2) {
        return s_key_rows_digit;
    }
    return (s_key_layer == 0) ? s_key_rows_alpha : s_key_rows_sym;
}

static const uint8_t *s_key_current_counts(void)
{
    return (s_key_layer == 2) ? s_key_count_digit : s_key_count;
}

static bool ui_keyboard_digit_slot_valid(int r, int c)
{
    if (r < 0 || r >= NUM_KEY_ROWS || c < 0 || c >= NUM_KEY_COLS) {
        return false;
    }
    return s_key_rows_digit[r][c].act != K_NONE;
}

static lv_coord_t ui_keyboard_digit_y(int r)
{
    lv_coord_t y = NUM_KEY_TOP_Y + r * (NUM_KEY_H + NUM_KEY_GAP);
    if (r == 4) {
        y += NUM_ACT_GAP_Y;
    }
    return y;
}

static void ui_keyboard_render_input(void)
{
    char vis[KEYPAD_MAX_TEXT + 2];
    int n = keypad_editor_render(&s_keypad, vis, sizeof(vis));
    int c = s_keypad.cursor;
    if (c > n) {
        c = n;
    }
    memcpy(s_key_input_line, vis, (size_t)c);
    s_key_input_line[c] = '_';
    memcpy(s_key_input_line + c + 1, vis + c, (size_t)(n - c));
    s_key_input_line[n + 1] = '\0';
    if (s_key_input_label != NULL) {
        char buf[KEYPAD_MAX_TEXT + 48];
        snprintf(buf, sizeof(buf), "%s%s",
                 (s_key_layer == 2) ? "分钟：" : "密码：", s_key_input_line);
        lv_label_set_text(s_key_input_label, buf);
        lv_color_t col = UI_C_TEXT;
        if (s_key_layer == 2 && n > 0) {
            int val = atoi(vis);
            if (val < POMO_MIN_MINUTES || val > POMO_MAX_MINUTES) {
                col = UI_C_WARN;
            }
        }
        lv_obj_set_style_text_color(s_key_input_label, col, 0);
    }
    if (s_key_range_label != NULL) {
        if (s_key_layer == 2) {
            lv_label_set_text(s_key_range_label, "5~60分");
            lv_obj_clear_flag(s_key_range_label, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_key_range_label, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void ui_keyboard_render_keys(void)
{
    const keypad_key_t (*rows)[KEY_COLS] = s_key_current_rows();
    const uint8_t *counts = s_key_current_counts();
    int r, c;
    for (r = 0; r < KEY_ROWS; r++) {
        bool row_used = (counts[r] > 0);
        for (c = 0; c < KEY_COLS; c++) {
            if (s_key_obj[r][c] == NULL) {
                continue;
            }
            if (!row_used || c >= counts[r]) {
                lv_obj_add_flag(s_key_obj[r][c], LV_OBJ_FLAG_HIDDEN);
                if (s_key_label[r][c] != NULL) {
                    lv_label_set_text(s_key_label[r][c], "");
                }
                continue;
            }
            if (s_key_layer == 2 && rows[r][c].act == K_NONE) {
                lv_obj_add_flag(s_key_obj[r][c], LV_OBJ_FLAG_HIDDEN);
                continue;
            }
            lv_obj_clear_flag(s_key_obj[r][c], LV_OBJ_FLAG_HIDDEN);
            if (s_key_layer == 2) {
                lv_obj_set_size(s_key_obj[r][c], NUM_KEY_W, NUM_KEY_H);
                lv_obj_set_pos(s_key_obj[r][c],
                               NUM_KEY_X0 + c * (NUM_KEY_W + NUM_KEY_GAP),
                               ui_keyboard_digit_y(r));
            } else {
                uint16_t w = s_key_w[r];
                lv_obj_set_size(s_key_obj[r][c], w - 2, 32);
                lv_obj_set_pos(s_key_obj[r][c], c * w, KEY_TOP_Y + r * KEY_ROW_H);
            }
            if (s_key_label[r][c] == NULL) {
                continue;
            }
            const keypad_key_t *k = &rows[r][c];
            char buf[32];
            if (k->act == K_CHAR) {
                buf[0] = keypad_editor_key_char(&s_keypad, k->ch);
                buf[1] = '\0';
            } else if (k->act == K_LAYER) {
                snprintf(buf, sizeof(buf), "%s", (s_key_layer == 0) ? "123" : "ABC");
            } else if (k->act == K_SHIFT) {
                snprintf(buf, sizeof(buf), "%s", s_keypad.shift ? "大写" : "大小写");
            } else {
                snprintf(buf, sizeof(buf), "%s", k->label);
            }
            lv_label_set_text(s_key_label[r][c], buf);
            bool sel = (r == s_key_row && c == s_key_col);
            if (s_key_layer == 2) {
                lv_obj_set_style_bg_color(s_key_obj[r][c], sel ? UI_C_SELECT : UI_C_CARD, 0);
                lv_obj_set_style_bg_opa(s_key_obj[r][c], LV_OPA_COVER, 0);
                lv_obj_set_style_border_color(s_key_obj[r][c], sel ? UI_C_ACCENT : UI_C_LINE, 0);
                lv_obj_set_style_text_color(s_key_label[r][c], sel ? UI_C_ACCENT : UI_C_TEXT, 0);
            } else {
                lv_obj_set_style_text_color(s_key_label[r][c], sel ? UI_C_ACCENT : UI_C_TEXT, 0);
                lv_obj_set_style_bg_color(s_key_obj[r][c], sel ? UI_C_CARD : UI_C_BG, 0);
                lv_obj_set_style_bg_opa(s_key_obj[r][c], sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
                lv_obj_set_style_border_color(s_key_obj[r][c], UI_C_LINE, 0);
            }
        }
    }
}

static void ui_build_keyboard(lv_obj_t *content)
{
    s_key_title_label = ui_make_title(content, "输入密码");
    lv_obj_align(s_key_title_label, LV_ALIGN_TOP_MID, 0, 0);

    s_key_input_label = ui_make_label(content, "密码：", false);
    lv_obj_set_width(s_key_input_label, 210);
    lv_obj_align(s_key_input_label, LV_ALIGN_TOP_LEFT, 4, 30);

    s_key_range_label = ui_make_label(content, "5~60分", false);
    lv_obj_set_width(s_key_range_label, 80);
    lv_obj_set_style_text_align(s_key_range_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(s_key_range_label, UI_C_SUBTEXT, 0);
    lv_obj_align(s_key_range_label, LV_ALIGN_TOP_RIGHT, -4, 30);
    lv_obj_add_flag(s_key_range_label, LV_OBJ_FLAG_HIDDEN);

    int r, c;
    for (r = 0; r < KEY_ROWS; r++) {
        int max_cols = s_key_count[r];
        if (s_key_count_digit[r] > max_cols) {
            max_cols = s_key_count_digit[r];
        }
        for (c = 0; c < max_cols; c++) {
            lv_obj_t *obj = lv_obj_create(content);
            lv_obj_set_size(obj, s_key_w[r] - 2, 32);
            lv_obj_set_pos(obj, c * s_key_w[r], KEY_TOP_Y + r * KEY_ROW_H);
            lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(obj, 1, 0);
            lv_obj_set_style_border_color(obj, UI_C_LINE, 0);
            lv_obj_set_style_radius(obj, 4, 0);
            lv_obj_set_style_pad_all(obj, 0, 0);
            lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);

            lv_obj_t *label = lv_label_create(obj);
            lv_label_set_text(label, "");
            lv_obj_add_style(label, &s_style_body, 0);
            lv_obj_align(label, LV_ALIGN_CENTER, 0, 0);
            s_key_obj[r][c] = obj;
            s_key_label[r][c] = label;
        }
    }
}

void ui_pages_keyboard_enter(const char *title, bool masked, uint32_t now_ms)
{
    keypad_editor_init(&s_keypad);
    keypad_editor_set_mask(&s_keypad, masked);
    s_key_row = 0;
    s_key_col = 0;
    s_key_layer = 0;
    s_key_confirmed = false;
    s_key_last_ms = now_ms;
    snprintf(s_key_target, sizeof(s_key_target), "%s",
             (title != NULL) ? title : "");
    snprintf(s_key_title, sizeof(s_key_title), "输入密码：%s",
             (s_key_target[0] != '\0') ? s_key_target : "网络");
    if (s_key_title_label != NULL) {
        lv_label_set_text(s_key_title_label, s_key_title);
    }
    ui_keyboard_render_input();
    ui_keyboard_render_keys();
}

void ui_pages_keyboard_enter_digits(const char *title, uint32_t now_ms)
{
    keypad_editor_init(&s_keypad);
    keypad_editor_set_mask(&s_keypad, false);
    keypad_editor_set_max_len(&s_keypad, 2);
    s_key_row = 0;
    s_key_col = 0;
    s_key_layer = 2;
    s_key_confirmed = false;
    s_key_last_ms = now_ms;
    snprintf(s_key_target, sizeof(s_key_target), "%s",
             (title != NULL) ? title : "");
    snprintf(s_key_title, sizeof(s_key_title), "%s",
             (s_key_target[0] != '\0') ? s_key_target : "输入分钟数");
    if (s_key_title_label != NULL) {
        lv_label_set_text(s_key_title_label, s_key_title);
    }
    ui_keyboard_render_input();
    ui_keyboard_render_keys();
}

void ui_pages_keyboard_move(int dx, int dy, uint32_t now_ms)
{
    s_key_last_ms = now_ms;
    if (s_key_layer == 2) {
        int r = s_key_row + dy;
        if (r < 0) { r = 0; }
        if (r >= NUM_KEY_ROWS) { r = NUM_KEY_ROWS - 1; }
        int c = s_key_col + dx;
        if (c < 0) { c = 0; }
        if (c >= NUM_KEY_COLS) { c = NUM_KEY_COLS - 1; }
        if (!ui_keyboard_digit_slot_valid(r, c)) {
            if (r == 3) {
                c = 1;
            } else {
                c = (dx < 0) ? 1 : ((dx > 0) ? 1 : c);
                if (!ui_keyboard_digit_slot_valid(r, c)) {
                    c = 1;
                }
            }
        }
        s_key_row = r;
        s_key_col = c;
        ui_keyboard_render_keys();
        return;
    }
    const uint8_t *counts = s_key_current_counts();
    if (dy != 0) {
        int r = s_key_row + dy;
        if (r < 0) {
            r = 0;
        }
        if (r >= KEY_ROWS) {
            r = KEY_ROWS - 1;
        }
        s_key_row = r;
        if (s_key_col >= counts[s_key_row]) {
            s_key_col = counts[s_key_row] - 1;
        }
    }
    if (dx != 0) {
        int c = s_key_col + dx;
        if (c < 0) {
            c = 0;
        }
        if (c >= counts[s_key_row]) {
            c = counts[s_key_row] - 1;
        }
        s_key_col = c;
    }
    ui_keyboard_render_keys();
}

void ui_pages_keyboard_action(uint32_t now_ms)
{
    s_key_last_ms = now_ms;
    const keypad_key_t (*rows)[KEY_COLS] = s_key_current_rows();
    const keypad_key_t *k = &rows[s_key_row][s_key_col];
    switch (k->act) {
    case K_CHAR:
        if (s_key_layer == 0) {
            keypad_editor_type_key(&s_keypad, k->ch);
        } else {
            keypad_editor_insert(&s_keypad, k->ch);
        }
        break;
    case K_LAYER:
        if (s_key_layer != 2) {
            s_key_layer = (s_key_layer == 0) ? 1 : 0;
            keypad_editor_set_shift(&s_keypad, false);
        }
        break;
    case K_SHIFT:
        keypad_editor_toggle_shift(&s_keypad);
        break;
    case K_SPACE:
        keypad_editor_space(&s_keypad);
        break;
    case K_BACK:
        keypad_editor_backspace(&s_keypad);
        break;
    case K_LEFT:
        keypad_editor_move_left(&s_keypad);
        break;
    case K_RIGHT:
        keypad_editor_move_right(&s_keypad);
        break;
    case K_MASK:
        keypad_editor_toggle_mask(&s_keypad);
        break;
    case K_CLEAR:
        keypad_editor_clear(&s_keypad);
        break;
    case K_OK:
        s_key_confirmed = true;
        break;
    case K_NONE:
    default:
        break;
    }
    ui_keyboard_render_input();
    ui_keyboard_render_keys();
}

bool ui_pages_keyboard_confirmed(void)
{
    return s_key_confirmed;
}

const char *ui_pages_keyboard_text(void)
{
    return keypad_editor_text(&s_keypad);
}

const char *ui_pages_keyboard_target(void)
{
    return s_key_target;
}

bool ui_pages_keyboard_tick(uint32_t now_ms)
{
    if (s_key_last_ms == 0) {
        s_key_last_ms = now_ms;
        return false;
    }
    return (uint32_t)(now_ms - s_key_last_ms) > KEY_IDLE_MS;
}

void ui_pages_keyboard_leave(void)
{
    keypad_editor_clear(&s_keypad);
    s_key_confirmed = false;
}

/* 11. 固件升级 (PAGE_OTA) */
static void ui_build_ota(lv_obj_t *content)
{
    lv_obj_t *title = ui_make_title(content, "固件升级");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

    lv_obj_t *card = ui_make_card(content);
    lv_obj_set_size(card, 296, 168);
    lv_obj_set_style_radius(card, 10, 0);
    lv_obj_set_style_pad_all(card, 12, 0);
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 36);

    ui_ota_page_build(card);

    lv_obj_t *item = ui_make_list_item(content, "检查更新", NULL);
    s_ota_btn_label = lv_obj_get_child(item, 0);
    lv_obj_set_style_text_align(s_ota_btn_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(s_ota_btn_label, 232);
    lv_obj_set_size(item, 240, 44);
    lv_obj_align(item, LV_ALIGN_BOTTOM_MID, 0, -8);
    lv_obj_set_style_bg_color(item, UI_C_SELECT, 0);
    lv_obj_set_style_bg_opa(item, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(item, 12, 0);
    lv_obj_set_style_border_width(item, 2, 0);
    lv_obj_set_style_border_color(item, UI_C_ACCENT, 0);
    lv_obj_t *item_label = lv_obj_get_child(item, 0);
    if (item_label != NULL) {
        lv_obj_set_width(item_label, 228);
        lv_obj_set_style_text_align(item_label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(item_label, UI_C_ACCENT, 0);
    }
}

/* ===================== 学科卡片：公开接口 ===================== */

/* 进度文件读改写缓冲：4 个包 × 几十张卡也放得下（原来 1024 会截断 JSON）。 */
#define UI_PROGRESS_BUF 4096

/* 读某个学科包的 meta.json：取中文显示名和卡片总数（card_count）。 */
static bool ui_subject_meta_read(const char *pack_id, char *name_out, size_t name_cap, int *count_out)
{
    if (name_out != NULL && name_cap > 0) {
        name_out[0] = 0;
    }
    if (count_out != NULL) {
        *count_out = 0;
    }
    if (pack_id == NULL || pack_id[0] == 0) {
        return false;
    }
    char path[96];
    snprintf(path, sizeof(path), "/subjects/%s/meta.json", pack_id);
    static char meta[512];
    uint32_t len = 0;
    if (ui_data_read_text(path, meta, (uint32_t)sizeof(meta), &len) <= 0 || len == 0) {
        return false;
    }
    bool got_name = false;
    if (name_out != NULL && name_cap > 0) {
        const char *key = strstr(meta, "\"name\"");
        if (key != NULL) {
            const char *p = strchr(key + 6, ':');
            if (p != NULL) {
                p = strchr(p + 1, '"');
                if (p != NULL) {
                    const char *beg = p + 1;
                    const char *end = strchr(beg, '"');
                    if (end != NULL && end > beg) {
                        size_t n = (size_t)(end - beg);
                        if (n >= name_cap) {
                            n = name_cap - 1;
                        }
                        memcpy(name_out, beg, n);
                        name_out[n] = 0;
                        got_name = (name_out[0] != 0);
                    }
                }
            }
        }
    }
    if (count_out != NULL) {
        const char *kc = strstr(meta, "\"card_count\"");
        if (kc != NULL) {
            const char *p = strchr(kc + 12, ':');
            if (p != NULL) {
                *count_out = atoi(p + 1);
            }
        }
    }
    return got_name || (count_out != NULL && *count_out > 0);
}

const char *ui_subject_pack_display_name(const char *pack_id)
{
    static char s_name[96];
    if (!ui_subject_meta_read(pack_id, s_name, sizeof(s_name), NULL) || s_name[0] == 0) {
        snprintf(s_name, sizeof(s_name), "%s", (pack_id != NULL) ? pack_id : "");
    }
    return s_name;
}

void ui_pages_mark_card_learned(const char *card_id)
{
    if (card_id == NULL || card_id[0] == 0) {
        return;
    }
    /* 进度键 = 包ID/卡号：各包的卡号都从 c001 重新编，裸卡号会串包。 */
    const char *pack = ui_pages_current_pack_id();
    if (pack == NULL || pack[0] == 0) {
        return;
    }
    char key[96];
    snprintf(key, sizeof(key), "%s/%s", pack, card_id);
    /* 进度缓冲放 PSRAM：4KB 放静态 → .bss 占内部 RAM，
     * 1.0.50 曾因内部 RAM 不足导致 WiFi 初始化失败（esp_wifi_init 257）。 */
    static char *buf = NULL;
    if (buf == NULL) {
        buf = (char *)heap_caps_malloc(UI_PROGRESS_BUF, MALLOC_CAP_SPIRAM);
        if (buf == NULL) {
            return;
        }
    }
    uint32_t len = 0;
    if (ui_data_read_text(UI_DATA_PATH_PROGRESS, buf, UI_PROGRESS_BUF, &len) <= 0 || len == 0) {
        snprintf(buf, UI_PROGRESS_BUF, "{\n  \"cards\": {}\n}\n");
        len = (uint32_t)strlen(buf);
    }
    if (card_progress_mark_learned(buf, (uint32_t)UI_PROGRESS_BUF, &len, key) != 0) {
        return;
    }
    ui_data_write_text(UI_DATA_PATH_PROGRESS, buf, len);
    ui_pages_refresh_subject_list();
}

void ui_pages_refresh_subject_list(void)
{
    lv_obj_t *content = ui_page_content(PAGE_SUBJECT_LIST);
    if (content == NULL) {
        return;
    }
    s_pack_count = 0;

    ui_data_file_t files[UI_DATA_MAX_FILES];
    uint32_t count = 0;
    int rc = ui_data_list_files(UI_DATA_DIR_SUBJECTS, files, UI_DATA_MAX_FILES, &count);

    /* 进度文件只读一次：列表里每个包要求都单独读一遍 TF 卡会慢。 */
    static char *prog = NULL;
    if (prog == NULL) {
        prog = (char *)heap_caps_malloc(UI_PROGRESS_BUF, MALLOC_CAP_SPIRAM);
    }
    uint32_t prog_len = 0;
    bool have_prog = false;
    if (prog != NULL &&
        ui_data_read_text(UI_DATA_PATH_PROGRESS, prog, UI_PROGRESS_BUF, &prog_len) > 0 &&
        prog_len > 0) {
        have_prog = true;
    }

    uint32_t i;
    for (i = 0; rc == UI_DATA_OK && i < count && s_pack_count < UI_MAX_PACKS; i++) {
        const char *name = files[i].name;
        if (name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        if (strcmp(name, "manifest.json") == 0) {
            continue;
        }
        size_t n = strlen(name);
        if (n >= UI_PACK_ID_MAX) {
            continue;
        }
        snprintf(s_pack_ids[s_pack_count], UI_PACK_ID_MAX, "%s", name);
        int card_total = 0;
        char disp[96];
        if (!ui_subject_meta_read(name, disp, sizeof(disp), &card_total) || disp[0] == 0) {
            snprintf(disp, sizeof(disp), "%s", name);
        }
        char right_text[24];
        right_text[0] = '\0';
        if (card_total > 0) {
            int learned = have_prog ? card_progress_count_pack_learned(prog, prog_len, name) : 0;
            if (learned > card_total) {
                learned = card_total;
            }
            snprintf(right_text, sizeof(right_text), "[%d/%d 已学]", learned, card_total);
        }
        ui_pages_grid_set_text(PAGE_SUBJECT_LIST, s_pack_count, disp);
        ui_pages_grid_set_value(PAGE_SUBJECT_LIST, s_pack_count, right_text);
        s_pack_count++;
    }

    ui_pages_grid_set_count(PAGE_SUBJECT_LIST, s_pack_count);
    ui_pages_grid_render(PAGE_SUBJECT_LIST);

    if (s_subject_empty_label != NULL) {
        if (rc != UI_DATA_OK) {
            lv_label_set_text(s_subject_empty_label, "暂时读不到学科包");
            lv_obj_clear_flag(s_subject_empty_label, LV_OBJ_FLAG_HIDDEN);
        } else if (s_pack_count == 0) {
            lv_label_set_text(s_subject_empty_label, "还没有下载学科包");
            lv_obj_clear_flag(s_subject_empty_label, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_subject_empty_label, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

const char *ui_pages_selected_pack_id(void)
{
    int idx = ui_pages_cursor_index(PAGE_SUBJECT_LIST);
    if (idx < 0 || idx >= s_pack_count) {
        return "";
    }
    return s_pack_ids[idx];
}

/* ---- 卡片位置持久化：/records/card_pos.json = {"pack":"m6_math_1","index":3} ----
 * 之前每次进学科卡都从第 1 张开始（s_card_index=0），看过哪里全丢了。
 * 这个小文件记住「哪个包看到第几张」，进页面时恢复；包不匹配就忽略。 */
static void ui_card_pos_save(void)
{
    if (s_cards == NULL || s_cards->pack_id[0] == 0) {
        return;
    }
    char buf[160];
    int n = snprintf(buf, sizeof(buf), "{\"pack\":\"%s\",\"index\":%d}\n",
                     s_cards->pack_id, s_card_index);
    if (n > 0) {
        ui_data_write_text(UI_DATA_PATH_CARD_POS, buf, (uint32_t)n);
    }
}

static int ui_card_pos_load(void)
{
    static char buf[176];
    uint32_t len = 0;
    if (s_cards == NULL || s_cards->pack_id[0] == 0) {
        return 0;
    }
    if (ui_data_read_text(UI_DATA_PATH_CARD_POS, buf, (uint32_t)sizeof(buf), &len) <= 0 || len == 0) {
        return 0;
    }
    if (len >= sizeof(buf)) {
        len = (uint32_t)sizeof(buf) - 1;
    }
    buf[len] = 0;
    const char *p = strstr(buf, "\"pack\"");
    if (p == NULL) {
        return 0;
    }
    p = strchr(p, ':');
    if (p == NULL) {
        return 0;
    }
    p = strchr(p, '\"');
    if (p == NULL) {
        return 0;
    }
    p++;
    const char *e = strchr(p, '\"');
    if (e == NULL) {
        return 0;
    }
    size_t plen = (size_t)(e - p);
    if (plen != strlen(s_cards->pack_id) || strncmp(p, s_cards->pack_id, plen) != 0) {
        return 0;
    }
    const char *ip = strstr(buf, "\"index\"");
    if (ip == NULL) {
        return 0;
    }
    ip = strchr(ip, ':');
    if (ip == NULL) {
        return 0;
    }
    ip++;
    while (*ip == ' ' || *ip == '\t') {
        ip++;
    }
    int idx = atoi(ip);
    if (idx < 0 || idx >= s_cards->count) {
        return 0;
    }
    return idx;
}

void ui_pages_set_cards(const card_pack_t *pack)
{
    s_cards = pack;
    s_card_index = 0;
    s_card_show_answer = false;
    ui_pages_card_set_status("");
    s_card_index = ui_card_pos_load();   /* 恢复上次看到的位置 */
    if (s_cards != NULL && s_cards->count > 0) {
        ui_pages_show_card(s_card_index, false);
    }
    ui_pages_refresh_card_study();
}

static void ui_pages_refresh_card_study(void)
{
    if (s_card_label == NULL) {
        return;
    }
    bool has_cards = (s_cards != NULL && s_cards->count > 0);
    for (int i = 0; i < 2; i++) {
        if (s_card_menu_rows[i] == NULL) {
            continue;
        }
        if (has_cards) {
            lv_obj_clear_flag(s_card_menu_rows[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_card_menu_rows[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_card_status_label != NULL) {
        if (has_cards) {
            lv_obj_clear_flag(s_card_status_label, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_card_status_label, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_card_empty_label != NULL) {
        if (has_cards) {
            lv_obj_add_flag(s_card_empty_label, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_clear_flag(s_card_empty_label, LV_OBJ_FLAG_HIDDEN);
        }
    }
    ui_set_hint_text(s_pages[PAGE_CARD_STUDY].hint,
                     has_cards ? "上下选择 | 左右翻卡 | 短按确定 | 长按退出"
                               : "长按退出");
    if (has_cards) {
        lv_obj_clear_flag(s_card_label, LV_OBJ_FLAG_HIDDEN);
        ui_card_render_buttons();
        ui_pages_show_card(s_card_index, s_card_show_answer);
    } else {
        lv_obj_add_flag(s_card_label, LV_OBJ_FLAG_HIDDEN);
        if (s_card_pos_label != NULL) {
            lv_label_set_text(s_card_pos_label, "");
        }
    }
}

int ui_pages_card_count(void)
{
    return (s_cards != NULL) ? s_cards->count : 0;
}

int ui_pages_card_index(void)
{
    return s_card_index;
}

bool ui_pages_card_answer_shown(void)
{
    return s_card_show_answer;
}

const char *ui_pages_current_pack_id(void)
{
    return (s_cards != NULL) ? s_cards->pack_id : "";
}

const char *ui_pages_current_card_id(void)
{
    if (s_cards == NULL || s_card_index < 0 || s_card_index >= s_cards->count) {
        return "";
    }
    return s_cards->items[s_card_index].id;
}

void ui_pages_show_card(int index, bool show_answer)
{
    if (s_cards == NULL || index < 0 || index >= s_cards->count) {
        return;
    }
    s_card_index = index;
    s_card_show_answer = show_answer;
    ui_card_pos_save();   /* 记住看到第几张 */
    const card_item_t *item = &s_cards->items[index];
    if (s_card_label != NULL) {
        lv_label_set_text(s_card_label, show_answer ? item->answer : item->question);
    }
    /* 翻看答案即记为已学（至少"看过"要算数；语音追问答对同样算）。 */
    if (show_answer) {
        ui_pages_mark_card_learned(item->id);
    }
    if (s_card_pos_label != NULL) {
        char buf[48];
        snprintf(buf, sizeof(buf), "第 %d / %d 张", index + 1, s_cards->count);
        lv_label_set_text(s_card_pos_label, buf);
    }
}

/* ===================== 电子书子页面 (doc/07) ===================== */

static void ui_build_bookshelf(lv_obj_t *content)
{
    lv_obj_t *title = ui_make_title(content, "我的书架");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);
}

static void ui_use_reading_font(lv_obj_t *label)
{
    if (label == NULL) {
        return;
    }
    lv_obj_set_style_text_font(label, &s_font_read16, 0);
}

static void ui_build_reader(lv_obj_t *content)
{
    lv_obj_t *body = ui_make_label(content, "还没有打开书籍", false);
    /* 正文列每行实际最宽 296px（33单位=264px + 首行缩进32px）：
     * 把标签收到 296 并水平居中，文字块就不会偏在左边。 */
    lv_obj_set_width(body, 296);
    lv_obj_align(body, LV_ALIGN_TOP_MID, 0, 0);
    ui_use_reading_font(body);
    s_reader_body = body;

}

static void ui_build_book_menu(lv_obj_t *content)
{
    lv_obj_t *title = ui_make_title(content, "阅 读 功 能 菜 单");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);
}

static void ui_build_book_toc(lv_obj_t *content)
{
    lv_obj_t *title = ui_make_title(content, "章节目录");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);
}

static void ui_build_book_jump(lv_obj_t *content)
{
    lv_obj_t *title = ui_make_title(content, "进度定位跳转");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);
}

static void ui_build_book_locked(lv_obj_t *content)
{
    lv_obj_t *title = ui_make_title(content, "该休息啦");
    lv_obj_align(title, LV_ALIGN_CENTER, 0, -20);
    s_locked_title = title;

    lv_obj_t *body = ui_make_label(content, "现在是阅读休息时段\n明早再来读书吧", false);
    lv_obj_align(body, LV_ALIGN_CENTER, 0, 12);
    s_locked_body = body;
}

/* ===================== 页面表 ===================== */

typedef void (*ui_page_builder_t)(lv_obj_t *content);

/* 音量 / 亮度调节二级页：定义在页面表之后，这里先声明 */
static void ui_build_levels(lv_obj_t *content);
static void ui_build_storage(lv_obj_t *content);

static void ui_build_voice(lv_obj_t *content)
{
    ui_voice_chat_build(content);
}

static const ui_page_builder_t s_page_builders[PAGE_COUNT] = {
    [PAGE_HOME]         = ui_build_home,
    [PAGE_OOBE]         = ui_build_oobe,
    [PAGE_WIFI_SCAN]    = ui_build_wifi_scan,
    [PAGE_SETTINGS]     = ui_build_settings,
    [PAGE_SUBJECT_LIST] = ui_build_subject_list,
    [PAGE_CARD_STUDY]   = ui_build_card_study,
    [PAGE_CAMERA]       = ui_build_camera,
    [PAGE_SOLVE_RESULT] = ui_build_solve_result,
    [PAGE_KEYBOARD]     = ui_build_keyboard,
    [PAGE_OTA]          = ui_build_ota,
    [PAGE_POMODORO]     = ui_build_pomodoro,
    [PAGE_CITY]         = ui_build_city,
    [PAGE_VOICE]        = ui_build_voice,
    [PAGE_LEVELS]       = ui_build_levels,
    [PAGE_STORAGE]      = ui_build_storage,
};

/* ===================== 漫画 EPUB 阅读（PAGE_EPUB_READER） ===================== */

static lv_obj_t *s_epub_img = NULL;
static lv_img_dsc_t s_epub_dsc;
static int s_epub_index = 0;
static int s_epub_pages = 0;

void ui_pages_epub_refresh(void)
{
    if (s_epub_img == NULL) {
        return;
    }
    const uint16_t *fb = epub_framebuffer();
    if (fb == NULL) {
        return;
    }
    memset(&s_epub_dsc, 0, sizeof s_epub_dsc);
    s_epub_dsc.header.always_zero = 0;
    s_epub_dsc.header.w = EPUB_PAGE_W;
    s_epub_dsc.header.h = EPUB_PAGE_H;
    s_epub_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
    s_epub_dsc.data_size = EPUB_PAGE_W * EPUB_PAGE_H * 2;
    s_epub_dsc.data = (const uint8_t *)fb;
    lv_img_set_src(s_epub_img, &s_epub_dsc);
    lv_obj_invalidate(s_epub_img);
}

static void ui_build_epub_reader(lv_obj_t *content)
{
    lv_obj_set_style_pad_all(content, 0, 0);
    s_epub_img = lv_img_create(content);
    lv_obj_align(s_epub_img, LV_ALIGN_CENTER, 0, 0);
    ui_pages_epub_refresh();
}

bool ui_pages_bookshelf_selected_is_epub(void)
{
    if (s_book_cursor < 0 || s_book_cursor >= s_book_count) {
        return false;
    }
    size_t n = strlen(s_book_names[s_book_cursor]);
    return n > 5 && strcmp(s_book_names[s_book_cursor] + n - 5, ".epub") == 0;
}

int ui_pages_epub_open_selected(void)
{
    if (s_book_cursor < 0 || s_book_cursor >= s_book_count) {
        return -1;
    }
    char path[UI_DATA_MAX_PATH];
    snprintf(path, sizeof path, "%s/%s", UI_DATA_DIR_BOOKS, s_book_names[s_book_cursor]);
    if (!epub_open(path)) {
        /* 打不开就删文件：很多时候是旧版本下载残缺的坏文件，
         * 删掉后下轮 bootstrap 会重新下发（否则 local_books 报本地有，永远不重下）。 */
        ui_data_delete_file(path);
        return -1;
    }
    s_epub_pages = epub_page_count();
    s_epub_index = 0;
    epub_render_page(s_epub_index);
    return 0;
}

void ui_pages_epub_next(void)
{
    if (s_epub_pages <= 0 || s_epub_index + 1 >= s_epub_pages) {
        return;
    }
    s_epub_index++;
    epub_render_page(s_epub_index);
    ui_pages_epub_refresh();
}

void ui_pages_epub_prev(void)
{
    if (s_epub_pages <= 0 || s_epub_index <= 0) {
        return;
    }
    s_epub_index--;
    epub_render_page(s_epub_index);
    ui_pages_epub_refresh();
}

bool ui_pages_epub_rtl(void)
{
    return epub_is_rtl();
}

void ui_pages_epub_leave(void)
{
    epub_close();
    s_epub_pages = 0;
    s_epub_index = 0;
}

static const ui_page_builder_t s_book_builders[PAGE_BOOK_COUNT - PAGE_BOOKSHELF] = {
    [PAGE_BOOKSHELF - PAGE_BOOKSHELF] = ui_build_bookshelf,
    [PAGE_READER    - PAGE_BOOKSHELF] = ui_build_reader,
    [PAGE_BOOK_MENU - PAGE_BOOKSHELF] = ui_build_book_menu,
    [PAGE_BOOK_TOC  - PAGE_BOOKSHELF] = ui_build_book_toc,
    [PAGE_BOOK_JUMP - PAGE_BOOKSHELF] = ui_build_book_jump,
    [PAGE_BOOK_LOCKED - PAGE_BOOKSHELF] = ui_build_book_locked,
    [PAGE_EPUB_READER - PAGE_BOOKSHELF] = ui_build_epub_reader,
};

static const char *s_page_hints[PAGE_COUNT] = {
    /* 16px 字一行只放得下 ~16 个汉字（312px 宽）—— 统一压到「动作词 | 动作词」。
     * 多了就折行，而底栏只有 32px 高。 */
    [PAGE_HOME]         = "方向键移动 | 短按确定",
    [PAGE_OOBE]         = "短按确定",
    [PAGE_WIFI_SCAN]    = "上下选择 | 短按连接 | 长按退出",
    [PAGE_SETTINGS]     = "方向键移动 | 短按确定 | 长按退出",
    [PAGE_SUBJECT_LIST] = "上下选择 | 短按进入 | 长按退出",
    [PAGE_CARD_STUDY]   = "左右翻卡 | 短按选择 | 长按退出",
    [PAGE_CAMERA]       = "短按拍照 | 长按退出",
    [PAGE_SOLVE_RESULT] = "上下滚动 | 短按追问 | 长按退出",
    [PAGE_KEYBOARD]     = "方向键选择 | 短按输入 | 长按退出",
    [PAGE_OTA]          = "短按检查或升级 | 长按退出",
    [PAGE_POMODORO]     = "方向键选择 | 短按确认 | 长按退出",
    [PAGE_CITY]         = "上下选择 | 短按确定 | 长按退出",
    [PAGE_VOICE]        = "短按说话 | 上下滚动 | 长按退出",
    // 音量 / 屏幕亮度二级页：上下调一档，左右不响应（方向混了只会误操作）。
    // 档位是**实时落盘**的，所以短按和长按都是「带着当前档位回设置页」。
    [PAGE_LEVELS]       = "上下调节 | 短按完成 | 长按退出",
    [PAGE_STORAGE]      = "方向键选择 | 短按执行 | 长按退出",
};

static const char *s_book_hints[PAGE_BOOK_COUNT - PAGE_BOOKSHELF] = {
    [PAGE_BOOKSHELF - PAGE_BOOKSHELF] = "上下选择 | 短按打开 | 长按退出",
    [PAGE_READER    - PAGE_BOOKSHELF] = "左右翻页 | 上下亮度 | 长按退出",
    [PAGE_BOOK_MENU - PAGE_BOOKSHELF] = "上下选择 | 左右亮度 | 长按退出",
    [PAGE_BOOK_TOC  - PAGE_BOOKSHELF] = "上下选择 | 短按跳转 | 长按退出",
    [PAGE_BOOK_JUMP - PAGE_BOOKSHELF] = "左右微调 | 短按跳转 | 长按退出",
    [PAGE_BOOK_LOCKED - PAGE_BOOKSHELF] = "长按退出",
    [PAGE_EPUB_READER - PAGE_BOOKSHELF] = "左右翻页 | 长按退出",
};

/* ===================== 浮层 ===================== */

/* 确认框（实现见文件末尾） */
static void ui_confirm_build(lv_obj_t *parent);

static void ui_build_overlays(lv_obj_t *parent)
{
    /* 确认框最先建（浮层优先级最高） */
    ui_confirm_build(parent);

    {
        lv_obj_t *root = lv_obj_create(parent);
        lv_obj_set_size(root, 320, 480);
        lv_obj_set_style_bg_color(root, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(root, LV_OPA_50, 0);
        lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(root, LV_OBJ_FLAG_HIDDEN);

        lv_obj_t *card = lv_obj_create(root);
        lv_obj_set_size(card, 280, 160);
        lv_obj_remove_style_all(card);
        lv_obj_add_style(card, &s_style_card, LV_PART_MAIN);
        lv_obj_align(card, LV_ALIGN_CENTER, 0, 0);

        lv_obj_t *label = lv_label_create(card);
        lv_label_set_text(label, "提示");
        lv_obj_add_style(label, &s_style_title, 0);
        lv_obj_align(label, LV_ALIGN_TOP_LEFT, 0, 0);

        s_overlays[OVERLAY_REMINDER].root = root;
        s_overlays[OVERLAY_REMINDER].label = label;
    }

    {
        /* 录音浮层：半透明黑遮罩 + 居中卡片，和提醒框/确认框同一套视觉语言。
         * 原来是顶部一条深色横条（320x120）+「音量 x/5」文字 + 绿条 —— 既和
         * 其它浮层不是一个样子，又和设置页的扬声器音量柱同形不同义。 */
        lv_obj_t *root = lv_obj_create(parent);
        lv_obj_set_size(root, 320, 480);
        lv_obj_set_pos(root, 0, 0);
        lv_obj_set_style_bg_color(root, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(root, LV_OPA_50, 0);
        lv_obj_set_style_border_width(root, 0, 0);
        lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(root, LV_OBJ_FLAG_HIDDEN);

        lv_obj_t *card = lv_obj_create(root);
        lv_obj_remove_style_all(card);
        lv_obj_add_style(card, &s_style_card, LV_PART_MAIN);
        lv_obj_set_size(card, 272, 208);
        lv_obj_align(card, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_pad_all(card, 0, 0);
        lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *title = lv_label_create(card);
        lv_label_set_text(title, "正在录音");
        lv_obj_add_style(title, &s_style_title, 0);
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 14);

        /* 倒计时（大号数字，每秒由 router 更新文字） */
        lv_obj_t *label = lv_label_create(card);
        lv_label_set_text(label, "剩余 30 秒"); /* 进录音时 router 会立刻改成真实倒计时 */
        lv_obj_set_style_text_color(label, UI_C_TEXT, 0);
        lv_obj_set_style_text_font(label, &s_font_h1, 0);
        lv_obj_align(label, LV_ALIGN_TOP_MID, 0, 48);

        /* 话筒电平点阵：亮起的点数 = 当前响度分档（0~5 → 0~9 点） */
        for (int i = 0; i < REC_METER_DOTS; i++) {
            lv_obj_t *dot = lv_obj_create(card);
            lv_obj_remove_style_all(dot);
            lv_obj_set_size(dot, 10, 10);
            lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(dot, UI_C_LINE, 0);
            lv_obj_clear_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_align(dot, LV_ALIGN_TOP_MID, (i - (REC_METER_DOTS - 1) / 2) * 18, 102);
            s_rec_meter[i] = dot;
        }

        lv_obj_t *hint = lv_label_create(card);
        lv_label_set_text(hint, "短按发送 · 上推取消");
        lv_obj_add_style(hint, &s_style_hint, 0);
        lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -14);

        s_overlays[OVERLAY_RECORDING].root = root;
        s_overlays[OVERLAY_RECORDING].label = label;
    }

    {
        lv_obj_t *root = lv_obj_create(parent);
        lv_obj_set_size(root, 320, 40);
        lv_obj_set_pos(root, 0, 404);
        lv_obj_set_style_bg_color(root, lv_color_hex(0x1F2430), 0);
        lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(root, 0, 0);
        lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(root, LV_OBJ_FLAG_HIDDEN);

        lv_obj_t *label = lv_label_create(root);
        lv_label_set_text(label, "");
        lv_obj_add_style(label, &s_style_on_dark, 0);
        lv_obj_set_width(label, 320);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(label, LV_ALIGN_CENTER, 0, 0);

        s_overlays[OVERLAY_TOAST].root = root;
        s_overlays[OVERLAY_TOAST].label = label;
    }
}

/* ===================== 对外接口 ===================== */

static void ui_clock_timer_cb(lv_timer_t *timer);

void ui_pages_init(lv_obj_t *parent)
{
    /* 顶栏时钟：LVGL 定时器每秒刷一次（内部只在分钟变化时重绘）。
     * 挂在 LVGL 上而不是任务循环里 —— 真机和 host 渲染器都会执行到。 */
    static lv_timer_t *clock_timer = NULL;
    if (clock_timer == NULL) {
        clock_timer = lv_timer_create(ui_clock_timer_cb, 1000, NULL);
    }
    ui_styles_init();
    ui_oobe_bg_init();
    ui_unibg_bg_init();
    ui_home_icons_init();

    int i;
    for (i = 0; i < PAGE_COUNT; i++) {
        lv_obj_t *root = ui_make_root(parent);
        s_pages[i].root = root;
        s_pages[i].status = ui_make_status(root, &s_pages[i]);
        s_pages[i].content = ui_make_content(root);
        s_pages[i].hint = ui_make_hint(root,
                                       (s_page_hints[i] != NULL) ? s_page_hints[i] : "");
        if (i != PAGE_OOBE && i != PAGE_KEYBOARD) {
            ui_apply_wallpaper(root, s_pages[i].status, s_pages[i].content, s_pages[i].hint);
        }
        s_build_page = i;
        s_item_count[i] = 0;
        s_cursor[i] = 0;
        if (s_page_builders[i] != NULL) {
            s_page_builders[i](s_pages[i].content);
        }
        s_build_page = -1;
        lv_obj_add_flag(root, LV_OBJ_FLAG_HIDDEN);
    }

    for (i = 0; i < PAGE_BOOK_COUNT - PAGE_BOOKSHELF; i++) {
        lv_obj_t *root = ui_make_root(parent);
        s_book_pages[i].root = root;
        s_book_pages[i].status = ui_make_status(root, &s_book_pages[i]);
        s_book_pages[i].content = ui_make_content(root);
        s_book_pages[i].hint = ui_make_hint(root, s_book_hints[i]);
        ui_apply_wallpaper(root, s_book_pages[i].status, s_book_pages[i].content,
                           s_book_pages[i].hint);
        if (s_book_builders[i] != NULL) {
            s_book_builders[i](s_book_pages[i].content);
        }
        lv_obj_add_flag(root, LV_OBJ_FLAG_HIDDEN);
    }

    ui_build_overlays(parent);

    /* 立刻画一次：LVGL 定时器 1 秒才跑第一轮，首屏若在 1 秒内出图会看不到时间。 */
    ui_pages_clock_refresh();
}

/* ===================== 列表光标 ===================== */

static void ui_cursor_render(ui_page_t page)
{
    if (page < 0 || page >= (int)PAGE_COUNT) {
        return;
    }
    if (s_grid_cols[page] > 0) {
        return;
    }
    if (page == PAGE_CARD_STUDY) {
        ui_card_render_buttons();
        return;
    }
    uint8_t n = s_item_count[page];
    if (n > UI_MAX_ITEMS) {
        n = UI_MAX_ITEMS;
    }
    for (uint8_t i = 0; i < n; i++) {
        if (s_items[page][i].label == NULL) {
            continue;
        }
        char buf[UI_ITEM_TEXT_MAX + 4];
        snprintf(buf, sizeof(buf), "%s%s", (i == s_cursor[page]) ? "> " : "  ",
                 s_items[page][i].text);
        lv_label_set_text(s_items[page][i].label, buf);
    }
}

/* 设置页「休眠时间」显示：0 显示「关闭」，其余显示「N 分钟」 */
void ui_pages_settings_sleep_text(int minutes)
{
    if (s_sleep_value_label == NULL) {
        return;
    }
    char buf[24];
    if (minutes <= 0) {
        lv_label_set_text(s_sleep_value_label, "关闭");
    } else {
        snprintf(buf, sizeof(buf), "%d 分钟", minutes);
        lv_label_set_text(s_sleep_value_label, buf);
    }
}

int ui_pages_cursor_move(ui_page_t page, int delta)
{
    if (page < 0 || page >= (int)PAGE_COUNT || s_item_count[page] == 0) {
        return -1;
    }
    int c = (int)s_cursor[page] + delta;
    if (c < 0) {
        c = 0;
    }
    if (c > (int)s_item_count[page] - 1) {
        c = (int)s_item_count[page] - 1;
    }
    s_cursor[page] = (uint8_t)c;
    ui_cursor_render(page);
    return c;
}

int ui_pages_cursor_index(ui_page_t page)
{
    if (page < 0 || page >= (int)PAGE_COUNT || s_item_count[page] == 0) {
        return -1;
    }
    return (int)s_cursor[page];
}

void ui_pages_cursor_reset(ui_page_t page)
{
    if (page < 0 || page >= (int)PAGE_COUNT) {
        return;
    }
    s_cursor[page] = 0;
    ui_cursor_render(page);
    if (page == PAGE_HOME) {
        ui_pages_home_reset();
    }
    if (s_grid_cols[page] > 0) {
        s_grid_scroll[page] = 0;
        ui_pages_grid_render(page);
    }
}

/* ===================== 番茄钟（doc/03 §五 第 8 页） ===================== */

static void ui_pomodoro_sync_grid(void)
{
    if (s_pomo_timer_ui) {
        const char *act = "开始";
        if (s_pomo_state == POMO_RUNNING) {
            act = "暂停";
        } else if (s_pomo_state == POMO_PAUSED) {
            act = "继续";
        } else if (s_pomo_state == POMO_DONE) {
            act = "再来一次";
        }
        ui_pages_grid_set_text(PAGE_POMODORO, 0, act);
        ui_pages_grid_set_text(PAGE_POMODORO, 1, "重新选择");
        ui_pages_grid_set_count(PAGE_POMODORO, 2);
    } else {
        ui_pages_grid_set_text(PAGE_POMODORO, 0, "15 分钟");
        ui_pages_grid_set_text(PAGE_POMODORO, 1, "25 分钟");
        ui_pages_grid_set_text(PAGE_POMODORO, 2, "45 分钟");
        ui_pages_grid_set_text(PAGE_POMODORO, 3, "自定义");
        ui_pages_grid_set_count(PAGE_POMODORO, 4);
    }
    ui_pages_grid_render(PAGE_POMODORO);
}

static void ui_pomodoro_render(void)
{
    if (s_pomo_time_label == NULL) {
        return;
    }
    uint32_t sec = (s_pomo_remain_ms + 999u) / 1000u;
    char buf[24];
    snprintf(buf, sizeof(buf), "%02lu:%02lu", (unsigned long)(sec / 60u),
             (unsigned long)(sec % 60u));
    lv_label_set_text(s_pomo_time_label, buf);

    if (s_pomo_sub_label == NULL) {
        return;
    }
    const char *sub = "专注中";
    if (!s_pomo_timer_ui || s_pomo_state == POMO_IDLE) {
        sub = "选择专注时长";
    } else if (s_pomo_state == POMO_PAUSED) {
        sub = "已暂停";
    } else if (s_pomo_state == POMO_DONE) {
        sub = "已完成，专注结束";
    } else if (s_pomo_state == POMO_READY) {
        sub = "准备开始";
    }
    lv_label_set_text(s_pomo_sub_label, sub);
}

void ui_pages_pomodoro_reset(void)
{
    if (s_pomo_state == POMO_IDLE) {
        s_pomo_timer_ui = false;
        s_focus_minutes = UI_DATA_FOCUS_DEFAULT;
        s_pomo_total_ms = (uint32_t)s_focus_minutes * 60000u;
        s_pomo_remain_ms = s_pomo_total_ms;
        s_pomo_tick_ready = false;
    } else {
        /* 正在跑 / 暂停 / 已完成：保留计时，只看计时页 */
        s_pomo_timer_ui = true;
    }
    ui_pages_cursor_reset(PAGE_POMODORO);
    ui_pomodoro_render();
    ui_pomodoro_sync_grid();
}

void ui_pages_pomodoro_tick(uint32_t now_ms)
{
    if (s_pomo_state != POMO_RUNNING) {
        return;
    }
    if (!s_pomo_tick_ready) {
        s_pomo_last_ms = now_ms;
        s_pomo_tick_ready = true;
        return;
    }
    uint32_t delta = now_ms - s_pomo_last_ms;
    s_pomo_last_ms = now_ms;
    if (delta == 0) {
        return;
    }
    if (delta >= s_pomo_remain_ms) {
        s_pomo_remain_ms = 0;
    } else {
        s_pomo_remain_ms -= delta;
    }
    if (s_pomo_remain_ms == 0) {
        s_pomo_state = POMO_DONE;
        s_pomo_tick_ready = false;
        hal_audio_request_ding();
    }
    ui_pomodoro_render();
}

void ui_pages_pomodoro_toggle(void)
{
    pomo_state_t next = pomo_st_after_start(s_pomo_state);
    if (next == s_pomo_state) {
        return;
    }
    if (s_pomo_state == POMO_DONE && next == POMO_RUNNING) {
        s_pomo_remain_ms = s_pomo_total_ms;
    }
    s_pomo_state = next;
    s_pomo_tick_ready = false;
    ui_pomodoro_render();
    ui_pomodoro_sync_grid();
}

bool ui_pages_pomodoro_set_preset(int minutes)
{
    if (!pomo_st_can_set_duration(s_pomo_state)) {
        return false;
    }
    minutes = pomo_st_clamp_minutes(minutes);
    s_focus_minutes = minutes;
    s_pomo_total_ms = (uint32_t)minutes * 60000u;
    s_pomo_remain_ms = s_pomo_total_ms;
    ui_pomodoro_render();
    return true;
}

int ui_pages_pomodoro_select_item(int idx)
{
    if (s_pomo_timer_ui) {
        if (idx == 0) {
            if (s_pomo_state == POMO_IDLE) {
                return 0;
            }
            if (s_pomo_state == POMO_DONE) {
                s_pomo_remain_ms = s_pomo_total_ms;
                s_pomo_state = POMO_READY;
                s_pomo_tick_ready = false;
                ui_pomodoro_render();
                ui_pomodoro_sync_grid();
                return 0;
            }
            ui_pages_pomodoro_toggle();
            return 0;
        }
        if (idx == 1) {
            ui_pages_pomodoro_stop();
            return 0;
        }
        return 0;
    }

    /* 选时长页：前三个是预设，第四个是自定义 */
    switch (idx) {
    case POMO_ITEM_PRESET0:
    case POMO_ITEM_PRESET1:
    case POMO_ITEM_PRESET2:
        ui_pages_pomodoro_set_preset(UI_DATA_FOCUS_PRESETS[idx]);
        s_pomo_state = POMO_READY;
        s_pomo_timer_ui = true;
        ui_pages_cursor_reset(PAGE_POMODORO);
        ui_pomodoro_render();
        ui_pomodoro_sync_grid();
        return 0;
    case POMO_ITEM_CUSTOM:
        return 1;
    default:
        break;
    }
    return 0;
}

bool ui_pages_pomodoro_set_custom(int minutes)
{
    if (minutes <= 0) {
        return false;
    }
    if (!ui_pages_pomodoro_set_preset(minutes)) {
        return false;
    }
    s_pomo_state = POMO_READY;
    s_pomo_timer_ui = true;
    ui_pages_cursor_reset(PAGE_POMODORO);
    ui_pomodoro_render();
    ui_pomodoro_sync_grid();
    return true;
}

int ui_pages_pomodoro_minutes(void)
{
    return s_focus_minutes;
}

int ui_pages_pomodoro_min_range(void)
{
    return POMO_MIN_MINUTES;
}

int ui_pages_pomodoro_max_range(void)
{
    return POMO_MAX_MINUTES;
}

bool ui_pages_pomodoro_duration_locked(void)
{
    return pomo_st_duration_locked(s_pomo_state);
}

void ui_pages_pomodoro_stop(void)
{
    s_pomo_state = POMO_IDLE;
    s_pomo_timer_ui = false;
    s_pomo_remain_ms = (uint32_t)s_focus_minutes * 60000u;
    s_pomo_tick_ready = false;
    ui_pages_cursor_reset(PAGE_POMODORO);
    ui_pomodoro_render();
    ui_pomodoro_sync_grid();
}

int ui_pages_focus_minutes(void)
{
    return s_focus_minutes;
}

/* ===================== 音量 / 屏幕亮度（PAGE_SETTINGS，F9-2） ===================== */

static void ui_levels_refresh_labels(void)
{
    char buf[16];
    if (s_volume_value_label != NULL) {
        snprintf(buf, sizeof(buf), "%d 档", s_volume_level);
        lv_label_set_text(s_volume_value_label, buf);
    }
    if (s_brightness_value_label != NULL) {
        snprintf(buf, sizeof(buf), "%d 档", s_brightness_level);
        lv_label_set_text(s_brightness_value_label, buf);
    }
}

static void ui_levels_load(void)
{
    if (s_levels_loaded) {
        return;
    }
    s_levels_loaded = true;
    int volume = UI_DATA_VOLUME_DEFAULT;
    int brightness = UI_DATA_BRIGHTNESS_DEFAULT;
    if (ui_data_device_levels_get(&volume, &brightness) == UI_DATA_OK) {
        s_volume_level = volume;
        s_brightness_level = brightness;
    }
    hal_audio_set_volume((uint8_t)s_volume_level);
    hal_display_set_backlight((uint8_t)s_brightness_level);
    ui_levels_refresh_labels();
}

void ui_pages_apply_saved_levels(void)
{
    int volume = UI_DATA_VOLUME_DEFAULT;
    int brightness = UI_DATA_BRIGHTNESS_DEFAULT;
    if (ui_data_device_levels_get(&volume, &brightness) != UI_DATA_OK) {
        return;
    }
    s_volume_level = volume;
    s_brightness_level = brightness;
    s_levels_loaded = true;
    hal_audio_set_volume((uint8_t)volume);
    hal_display_set_backlight((uint8_t)brightness);
}

void ui_pages_volume_adjust(int delta)
{
    ui_levels_load();
    int next = s_volume_level + delta;
    if (next < UI_DATA_VOLUME_MIN) {
        next = UI_DATA_VOLUME_MIN;
    }
    if (next > UI_DATA_VOLUME_MAX) {
        next = UI_DATA_VOLUME_MAX;
    }
    if (next == s_volume_level) {
        return;
    }
    s_volume_level = next;
    hal_audio_set_volume((uint8_t)s_volume_level);
    ui_data_device_levels_set(s_volume_level, s_brightness_level);
    ui_levels_refresh_labels();
}

void ui_pages_brightness_adjust(int delta)
{
    ui_levels_load();
    int next = s_brightness_level + delta;
    if (next < UI_DATA_BRIGHTNESS_MIN) {
        next = UI_DATA_BRIGHTNESS_MIN;
    }
    if (next > UI_DATA_BRIGHTNESS_MAX) {
        next = UI_DATA_BRIGHTNESS_MAX;
    }
    if (next == s_brightness_level) {
        return;
    }
    s_brightness_level = next;
    hal_display_set_backlight((uint8_t)s_brightness_level);
    ui_data_device_levels_set(s_volume_level, s_brightness_level);
    ui_levels_refresh_labels();
}

/* ===================== 音量 / 屏幕亮度调节页 (PAGE_LEVELS) ===================== */

/*
 * 为什么是二级页（2026-12-11）：
 *   原来「音量」「屏幕亮度」在设置页**原地调档** —— 短按那格进入调档模式，
 *   再按上下改数值，但画面还是那张九宫格，用户既不知道自己在调什么，
 *   也看不到调节的直观反馈。反人类。
 *
 * 现在：设置页短按 → 进这一页 → 页里用**仿真图形**展示当前档位，上下键调节。
 *   - 音量：声波柱（已达档位实心，未达空心）
 *   - 亮度：圆形光晕（半径随档位变大，亮度色随档位变亮）
 *
 * 亮度最低档锁在 UI_DATA_BRIGHTNESS_MIN(=1)：档位 0 会把背光全灭，
 * 用户在调亮度的页面上把自己调瞎了就回不来了。
 */

#define LEVELS_MAX_BARS  5   /* 刻度格子数 = 档位上限 */

static int s_levels_mode = 0;         /* 0=音量 1=屏幕亮度 */
static lv_obj_t *s_levels_title = NULL;
static lv_obj_t *s_levels_value = NULL;    /* 「3 档」 */
static lv_obj_t *s_levels_bars[LEVELS_MAX_BARS] = { NULL }; /* 刻度格 / 声波柱 */
static lv_obj_t *s_levels_wave[LEVELS_MAX_BARS] = { NULL };  /* 音量：声波柱 */
static lv_obj_t *s_levels_glow = NULL;     /* 亮度：光晕圆 */
static lv_obj_t *s_levels_icon = NULL;     /* 亮度：中心圆 */

void ui_pages_levels_enter(int mode)
{
    s_levels_mode = (mode == 1) ? 1 : 0;
    ui_levels_load();
    ui_levels_render();
}

int ui_pages_levels_active(void)
{
    return s_levels_mode;
}

/* 读当前档位（音量 0 号，亮度 1 号） */
static int ui_levels_current(void)
{
    return (s_levels_mode == 1) ? s_brightness_level : s_volume_level;
}

static int ui_levels_min(void)
{
    return (s_levels_mode == 1) ? UI_DATA_BRIGHTNESS_MIN : UI_DATA_VOLUME_MIN;
}

static int ui_levels_max(void)
{
    return (s_levels_mode == 1) ? UI_DATA_BRIGHTNESS_MAX : UI_DATA_VOLUME_MAX;
}

/* 刻度条：每一格代表一档，已达档位实心（强调色），未达空心（浅灰） */
static void ui_levels_render_bars(int level)
{
    int i;
    for (i = 0; i < LEVELS_MAX_BARS; i++) {
        if (s_levels_bars[i] == NULL) {
            continue;
        }
        bool on = (i < level);
        lv_obj_set_style_bg_color(s_levels_bars[i], on ? UI_C_ACCENT : UI_C_LINE, 0);
        lv_obj_set_style_bg_opa(s_levels_bars[i], LV_OPA_COVER, 0);
    }
}

void ui_levels_render(void)
{
    int level = ui_levels_current();
    int i;

    if (s_levels_title != NULL) {
        lv_label_set_text(s_levels_title, (s_levels_mode == 1) ? "屏幕亮度" : "音量");
    }
    if (s_levels_value != NULL) {
        char buf[24];
        snprintf(buf, sizeof(buf), "%d 档", level);
        lv_label_set_text(s_levels_value, buf);
    }

    /* 刻度条（两页共用） */
    ui_levels_render_bars(level);

    /* 音量：声波柱 —— 第 i 根柱子的高度按固定波形排，达标的柱子是实心深色，
       未达标的是浅灰 —— 一眼看出「现在到第几档」。 */
    if (s_levels_mode == 0) {
        static const int wave_h[LEVELS_MAX_BARS] = { 28, 46, 64, 46, 28 };
        for (i = 0; i < LEVELS_MAX_BARS; i++) {
            if (s_levels_wave[i] == NULL) {
                continue;
            }
            bool on = (i < level);
            lv_obj_set_size(s_levels_wave[i], 28, wave_h[i]);
            /* 高度变了要重新贴底，否则整排柱子的底边会跟着跳 */
            lv_obj_align(s_levels_wave[i], LV_ALIGN_TOP_MID, -84 + i * 42, 152 - wave_h[i]);
            lv_obj_set_style_bg_color(s_levels_wave[i], on ? UI_C_ACCENT : UI_C_LINE, 0);
            lv_obj_set_style_bg_opa(s_levels_wave[i], LV_OPA_COVER, 0);
        }
        if (s_levels_glow != NULL) {
            lv_obj_add_flag(s_levels_glow, LV_OBJ_FLAG_HIDDEN);
        }
        if (s_levels_icon != NULL) {
            lv_obj_add_flag(s_levels_icon, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    /* 亮度：光晕圆 —— 半径随档位变大，颜色从浅灰渐亮到暖黄。
       屏幕本身背光也在跟着变（hal_display_set_backlight），
       所以这一页的仿真图形 + 真实背光一起反馈。 */
    if (s_levels_glow != NULL) {
        int r = 34 + (level - ui_levels_min()) * 12;
        lv_obj_set_size(s_levels_glow, (lv_coord_t)(r * 2), (lv_coord_t)(r * 2));
        lv_obj_set_style_bg_color(s_levels_glow, UI_C_ACCENT, 0);
        lv_obj_set_style_bg_opa(s_levels_glow,
                                (LV_OPA_COVER - (level - ui_levels_min()) * 18), 0);
        lv_obj_align(s_levels_glow, LV_ALIGN_TOP_MID, 0, 152 - r);
    }
    if (s_levels_icon != NULL) {
        lv_obj_set_style_bg_color(s_levels_icon, UI_C_ACCENT, 0);
        lv_obj_set_style_bg_opa(s_levels_icon, LV_OPA_COVER, 0);
        lv_obj_align(s_levels_icon, LV_ALIGN_TOP_MID, 0, 152 - 26);
    }
    for (i = 0; i < LEVELS_MAX_BARS; i++) {
        if (s_levels_wave[i] != NULL) {
            lv_obj_add_flag(s_levels_wave[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/* 上下键调一档 —— 立刻生效、立刻落盘（长按退出时不需要再保存） */
void ui_pages_levels_adjust(int delta)
{
    if (s_levels_mode == 1) {
        ui_pages_brightness_adjust(delta);
    } else {
        ui_pages_volume_adjust(delta);
    }
    ui_levels_render();
}

static void ui_build_levels(lv_obj_t *content)
{
    s_levels_title = ui_make_title(content, "音量");
    lv_obj_align(s_levels_title, LV_ALIGN_TOP_MID, 0, 0);

    /* 音量：5 根声波柱（固定高度波形，高亮到当前档位） */
    int i;
    for (i = 0; i < LEVELS_MAX_BARS; i++) {
        lv_obj_t *wave = lv_obj_create(content);
        lv_obj_remove_style_all(wave);
        lv_obj_set_size(wave, 28, 28);
        lv_obj_set_style_bg_color(wave, UI_C_LINE, 0);
        lv_obj_set_style_bg_opa(wave, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(wave, 6, 0);
        /* 底边对齐：不同高度的柱子顶端自然错开，像声波 */
        lv_obj_align(wave, LV_ALIGN_TOP_MID, -84 + i * 42, 152 - 28);
        lv_obj_clear_flag(wave, LV_OBJ_FLAG_SCROLLABLE);
        s_levels_wave[i] = wave;
    }

    /* 亮度：外层光晕 + 中心实心圆（半径/透明度随档位变） */
    lv_obj_t *glow = lv_obj_create(content);
    lv_obj_remove_style_all(glow);
    lv_obj_set_size(glow, 68, 68);
    lv_obj_set_style_bg_color(glow, UI_C_ACCENT, 0);
    lv_obj_set_style_bg_opa(glow, LV_OPA_60, 0);
    lv_obj_set_style_radius(glow, 34, 0);
    lv_obj_align(glow, LV_ALIGN_TOP_MID, 0, 152 - 34);
    lv_obj_clear_flag(glow, LV_OBJ_FLAG_SCROLLABLE);
    s_levels_glow = glow;

    lv_obj_t *icon = lv_obj_create(content);
    lv_obj_remove_style_all(icon);
    lv_obj_set_size(icon, 52, 52);
    lv_obj_set_style_bg_color(icon, UI_C_ACCENT, 0);
    lv_obj_set_style_bg_opa(icon, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(icon, 26, 0);
    lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 152 - 26);
    lv_obj_clear_flag(icon, LV_OBJ_FLAG_SCROLLABLE);
    s_levels_icon = icon;

    /* 大号档位数字 */
    s_levels_value = ui_make_label(content, "3 档", false);
    lv_obj_set_style_text_font(s_levels_value, &ui_font_cn_20, 0);
    ui_center_label(s_levels_value);
    lv_obj_align(s_levels_value, LV_ALIGN_TOP_MID, 0, 214);

    /* 刻度条：5 格，实心到当前档位 */
    for (i = 0; i < LEVELS_MAX_BARS; i++) {
        lv_obj_t *bar = lv_obj_create(content);
        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, 44, 10);
        lv_obj_set_style_bg_color(bar, UI_C_LINE, 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(bar, 5, 0);
        /* 5 格 × 44px + 4 段 8px 间隔 = 252px，整体居中 */
        lv_obj_align(bar, LV_ALIGN_TOP_MID, -126 + i * 52, 300);
        lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
        s_levels_bars[i] = bar;
    }
}


/* ===================== 首页今日课程（读 /config/schedule.json） ===================== */

static const char *ui_weekday_cn(const ui_data_date_t *d)
{
    static const char *names[] = { "周日", "周一", "周二", "周三", "周四", "周五", "周六" };
    static const int t[] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    int y = d->year;
    int m = d->month;
    if (m < 1 || m > 12) {
        return "";
    }
    if (m < 3) {
        y -= 1;
    }
    int w = (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d->day) % 7;
    if (w < 0) {
        w += 7;
    }
    return names[w];
}

void ui_pages_refresh_home(void)
{
    if (s_home_sched_title == NULL || s_home_sched_body == NULL) {
        return;
    }
    static char buf[256];
    ui_data_date_t today;
    ui_data_lesson_t lessons[UI_DATA_MAX_LESSONS];
    uint32_t count = 0;

    int rc = UI_DATA_ERR_NOT_FOUND;
    if (ui_data_today(&today) == UI_DATA_OK) {
        rc = ui_data_read_schedule(&today, lessons, UI_DATA_MAX_LESSONS, &count);
    }
    /* 没有课表文件 → 什么都不显示（还没配课表，不该谎报「休息」） */
    if (rc != UI_DATA_OK) {
        lv_obj_add_flag(s_home_sched_title, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_home_sched_body, LV_OBJ_FLAG_HIDDEN);
        for (int c = 0; c < HOME_SCHED_CELLS; c++) {
            if (s_home_sched_cells[c] != NULL) {
                lv_obj_add_flag(s_home_sched_cells[c], LV_OBJ_FLAG_HIDDEN);
            }
        }
        return;
    }

    snprintf(buf, sizeof(buf), "今天 %s", ui_weekday_cn(&today));
    lv_label_set_text(s_home_sched_title, buf);

    if (count == 0) {
        lv_label_set_text(s_home_sched_body, "今日休息");
        lv_obj_clear_flag(s_home_sched_title, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_home_sched_body, LV_OBJ_FLAG_HIDDEN);
        for (int c = 0; c < HOME_SCHED_CELLS; c++) {
            if (s_home_sched_cells[c] != NULL) {
                lv_obj_add_flag(s_home_sched_cells[c], LV_OBJ_FLAG_HIDDEN);
            }
        }
        return;
    }

    lv_obj_add_flag(s_home_sched_body, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_home_sched_title, LV_OBJ_FLAG_HIDDEN);
    for (int c = 0; c < HOME_SCHED_CELLS; c++) {
        lv_obj_t *cell = s_home_sched_cells[c];
        if (cell == NULL) {
            continue;
        }
        if ((uint32_t)c < count) {
            unsigned per = (lessons[c].period > 0) ? lessons[c].period
                                                    : (unsigned)(c + 1);
            snprintf(buf, sizeof(buf), "%u %s", per, lessons[c].subject);
            lv_label_set_text(cell, buf);
            lv_obj_clear_flag(cell, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(cell, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/* ===================== 天气与城市（doc/05 §5.2） ===================== */

void ui_pages_set_city_label(const char *zh)
{
    if (s_city_value_label == NULL) {
        return;
    }
    lv_label_set_text(s_city_value_label, (zh != NULL && zh[0] != '\0') ? zh : "未设置");
}

/* ===================== 书架与阅读页（doc/07） ===================== */

static void ui_book_load_marks(void)
{
    uint32_t n1 = 0;
    uint32_t n2 = 0;

    s_bookmarks_buf[0] = '\0';
    s_bookmarks_bak_buf[0] = '\0';
    int r1 = ui_data_read_text(UI_DATA_PATH_BOOKMARKS, s_bookmarks_buf,
                               (uint32_t)sizeof(s_bookmarks_buf), &n1);
    int r2 = -1;
    if (r1 < 0) {
        /* 主文件读不到才试备份，避免每次读都探测 .bak 刷 VFS 错误日志 */
        r2 = ui_data_read_text(UI_DATA_PATH_BOOKMARKS_BAK, s_bookmarks_bak_buf,
                               (uint32_t)sizeof(s_bookmarks_bak_buf), &n2);
    }
    if (r1 < 0) {
        n1 = 0;
    }
    if (r2 < 0) {
        n2 = 0;
    }
    const char *json = s_bookmarks_buf;
    size_t len = (size_t)n1;
    if (ui_book_pick_source(s_bookmarks_buf, (size_t)n1, s_bookmarks_bak_buf, (size_t)n2,
                            &json, &len) < 0) {
        json = "";
        len = 0;
    }
    ui_bookmarks_parse(json, len, &s_bookmarks);
    if (s_bookmarks.schema_version == 0) {
        s_bookmarks.schema_version = 1;
    }
    s_bookmarks_loaded = true;
}

static void ui_book_load_guard(void)
{
    static char buf[1024];
    uint32_t n = 0;

    ui_book_guard_defaults(&s_book_guard);
    int rc = ui_data_read_text(UI_DATA_PATH_PROFILE, buf, (uint32_t)sizeof(buf), &n);
    if (rc >= 0 && n > 0) {
        ui_book_guard_parse(buf, (size_t)n, &s_book_guard);
    }
    s_book_guard_loaded = true;
}

static void ui_book_save_marks(void)
{
    int n = ui_bookmarks_format(&s_bookmarks, s_bookmarks_out, sizeof(s_bookmarks_out));
    if (n <= 0) {
        return;
    }
    ui_data_write_text(UI_DATA_PATH_BOOKMARKS, s_bookmarks_out, (uint32_t)n);
}

static void ui_book_save_progress(void)
{
    if (!s_bookmarks_loaded) {
        ui_book_load_marks();
    }
    if (s_reader_path[0] != '\0' && s_reader_size > 0) {
        const char *name = strrchr(s_reader_path, '/');
        name = (name != NULL) ? name + 1 : s_reader_path;
        ui_bookmarks_set(&s_bookmarks, name, s_reader_offset, s_reader_size);
    }
    ui_book_save_marks();
}

void ui_pages_save_session_state(void)
{
    if (!s_bookmarks_loaded) {
        ui_book_load_marks();
    }
    ui_book_save_progress();
}

static void ui_book_daily_rollover_check(void)
{
    char today[UI_DATA_MAX_DATE_STR];

    if (ui_data_today_str(today, sizeof(today)) != UI_DATA_OK) {
        return;
    }
    if (ui_book_daily_rollover(&s_bookmarks, today)) {
        ui_book_save_marks();
    }
}

static uint32_t ui_reader_align_offset(const char *path, uint32_t offset)
{
    uint8_t buf[8];
    uint32_t got = 0;
    uint32_t start;

    if (path == NULL || offset < 4u) {
        return offset;
    }
    start = offset - 4u;
    if (ui_data_read_range(path, start, buf, (uint32_t)sizeof(buf), &got) != UI_DATA_OK ||
        got == 0) {
        return offset;
    }
    uint32_t rel = ui_data_utf8_align_forward(buf, got, 4u);
    if (rel >= got) {
        return offset;
    }
    return start + rel;
}

void ui_pages_set_book_locked_text(const char *title, const char *body)
{
    if (s_locked_title != NULL) {
        lv_label_set_text(s_locked_title, (title != NULL) ? title : "");
    }
    if (s_locked_body != NULL) {
        lv_label_set_text(s_locked_body, (body != NULL) ? body : "");
    }
}

bool ui_pages_reader_guard_check(void)
{
    int now_min = 0;

    if (!s_bookmarks_loaded) {
        ui_book_load_marks();
    }
    /* 每次进书架都重读护栏配置：服务端改完阅读时段/上限，bootstrap 会合并写进 profile.json，
     * 不重读的话页面还用开机时那份旧值（要重启才生效）。 */
    ui_book_load_guard();
    ui_book_daily_rollover_check();

    if (ui_data_local_minutes(&now_min) == UI_DATA_OK &&
        ui_book_curfew_active(&s_book_guard.curfew, now_min)) {
        ui_pages_set_book_locked_text("该休息啦", "现在是阅读休息时段\n明早再来读书吧");
        return false;
    }

    if (ui_book_daily_limit_reached(&s_book_guard, s_bookmarks.daily_used_sec)) {
        ui_pages_set_book_locked_text("今天读得够多啦",
                                      "今天的课外阅读时间用完了\n明天再来读书吧");
        return false;
    }
    return true;
}

void ui_pages_reader_tick(uint32_t now_ms, bool active)
{
    if (!active || !s_reader_counting) {
        s_reader_tick_last_ms = now_ms;
        return;
    }
    uint32_t delta = now_ms - s_reader_tick_last_ms;
    s_reader_tick_last_ms = now_ms;
    if (delta > 2000u) {
        return;
    }
    s_reader_session_ms += delta;
    while (s_reader_session_ms >= 1000u) {
        s_reader_session_ms -= 1000u;
        s_bookmarks.daily_used_sec += 1u;
    }
}

void ui_pages_reader_leave(void)
{
    s_reader_counting = false;
    s_reader_session_ms = 0;
    ui_book_save_progress();
}

static void ui_bookshelf_render_rows(void)
{
    int row;
    for (row = 0; row < UI_BOOKSHELF_PAGE_ROWS; row++) {
        if (s_book_rows[row] == NULL) {
            continue;
        }
        int idx = s_book_scroll + row;
        if (idx >= s_book_count) {
            lv_obj_add_flag(s_book_rows[row], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_clear_flag(s_book_rows[row], LV_OBJ_FLAG_HIDDEN);
        bool active = (idx == s_book_cursor);

        lv_obj_set_style_bg_color(s_book_rows[row], active ? UI_C_SELECT : UI_C_CARD, 0);
        lv_obj_set_style_border_color(s_book_rows[row], active ? UI_C_ACCENT : UI_C_LINE, 0);

        char shown[UI_DATA_MAX_NAME + 1];
        size_t dn = strlen(s_book_names[idx]);
        if (dn > 4 && strcmp(s_book_names[idx] + dn - 4, ".txt") == 0) {
            dn -= 4;
        } else if (dn > 5 && strcmp(s_book_names[idx] + dn - 5, ".epub") == 0) {
            dn -= 5;
        }
        memcpy(shown, s_book_names[idx], dn);
        shown[dn] = '\0';
        if (s_book_labels[row] != NULL) {
            lv_label_set_text(s_book_labels[row], shown);
            lv_obj_set_style_text_color(s_book_labels[row], active ? UI_C_ACCENT : UI_C_TEXT, 0);
        }

        char sub[24];
        int pct = -1;
        int bidx = ui_bookmarks_find(&s_bookmarks, s_book_names[idx]);
        if (bidx >= 0) {
            uint32_t total = s_book_sizes[idx];
            if (total == 0) {
                total = s_bookmarks.items[bidx].total_bytes;
            }
            pct = ui_book_progress_percent(s_bookmarks.items[bidx].offset, total);
        }
        if (pct > 0) {
            snprintf(sub, sizeof(sub), "%d%%", pct);
        } else {
            snprintf(sub, sizeof(sub), "未读");
        }
        if (s_book_subs[row] != NULL) {
            lv_label_set_text(s_book_subs[row], sub);
            lv_obj_set_style_text_color(s_book_subs[row], active ? UI_C_ACCENT : UI_C_SUBTEXT, 0);
        }
    }
}

void ui_pages_refresh_bookshelf(void)
{
    lv_obj_t *content = ui_page_content_book(PAGE_BOOKSHELF);
    if (content == NULL) {
        return;
    }
    lv_obj_clean(content);
    s_book_count = 0;
    s_book_cursor = 0;
    s_book_scroll = 0;
    memset(s_book_rows, 0, sizeof(s_book_rows));
    memset(s_book_labels, 0, sizeof(s_book_labels));
    memset(s_book_subs, 0, sizeof(s_book_subs));

    lv_obj_t *title = ui_make_title(content, "我的书架");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

    lv_obj_t *quota = ui_make_label(content, "", false);
    lv_obj_set_width(quota, 160);
    lv_obj_set_style_text_align(quota, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align(quota, LV_ALIGN_TOP_RIGHT, 0, 26);
    s_bookshelf_quota_label = quota;

    ui_book_load_marks();
    if (!s_book_guard_loaded) {
        ui_book_load_guard();
    }

    ui_data_file_t files[UI_DATA_MAX_FILES];
    uint32_t count = 0;
    int rc = ui_data_list_files(UI_DATA_DIR_BOOKS, files, UI_DATA_MAX_FILES, &count);
    if (rc != UI_DATA_OK) {
        lv_obj_t *empty = ui_make_label(content, "暂时读不到内容", false);
        ui_center_label(empty);
        lv_obj_align(empty, LV_ALIGN_CENTER, 0, 0);
        return;
    }

    uint32_t i;
    for (i = 0; i < count && s_book_count < UI_MAX_BOOKS; i++) {
        const char *name = files[i].name;
        size_t n = strlen(name);
        bool is_txt = (n >= 5 && strcmp(name + n - 4, ".txt") == 0);
        bool is_epub = (n >= 6 && strcmp(name + n - 5, ".epub") == 0);
        if (!is_txt && !is_epub) {
            continue;
        }
        snprintf(s_book_names[s_book_count], UI_DATA_MAX_NAME, "%s", name);
        s_book_sizes[s_book_count] = files[i].size;
        s_book_count++;
    }

    int visible = (s_book_count < UI_BOOKSHELF_PAGE_ROWS) ? s_book_count : UI_BOOKSHELF_PAGE_ROWS;
    for (int r = 0; r < visible; r++) {
        lv_obj_t *row = lv_obj_create(content);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, UI_BOOK_ROW_W, UI_BOOK_ROW_H);
        lv_obj_set_pos(row, 4, UI_BOOK_LIST_TOP_Y + r * (UI_BOOK_ROW_H + UI_BOOK_ROW_GAP));
        lv_obj_set_style_bg_color(row, UI_C_CARD, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(row, 8, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, UI_C_LINE, 0);
        lv_obj_set_style_pad_hor(row, 10, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text(lbl, "");
        lv_obj_add_style(lbl, &s_style_body, 0);
        ui_use_reading_font(lbl);
        lv_obj_set_width(lbl, 204);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

        lv_obj_t *sub = lv_label_create(row);
        lv_label_set_text(sub, "未读");
        lv_obj_add_style(sub, &s_style_hint, 0);
        lv_obj_set_width(sub, 64);
        lv_obj_set_style_text_align(sub, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_align(sub, LV_ALIGN_RIGHT_MID, 0, 0);

        s_book_rows[r] = row;
        s_book_labels[r] = lbl;
        s_book_subs[r] = sub;
    }

    if (s_bookshelf_quota_label != NULL) {
        char sbuf[32];
        if (s_book_guard.daily_limit_min > 0) {
            int used_min = (int)(s_bookmarks.daily_used_sec / 60u);
            int left = s_book_guard.daily_limit_min - used_min;
            if (left < 0) {
                left = 0;
            }
            snprintf(sbuf, sizeof(sbuf), "今日剩 %d 分", left);
        } else {
            snprintf(sbuf, sizeof(sbuf), "今日不限");
        }
        lv_label_set_text(s_bookshelf_quota_label, sbuf);
    }
    if (s_book_count == 0) {
        lv_obj_t *empty = ui_make_label(content, "还没有下载内容", false);
        ui_center_label(empty);
        lv_obj_align(empty, LV_ALIGN_CENTER, 0, 0);
        return;
    }
    ui_bookshelf_render_rows();
}

int ui_pages_bookshelf_move(int delta)
{
    if (s_book_count <= 0) {
        return -1;
    }
    int c = s_book_cursor + delta;
    if (c < 0) {
        c = 0;
    }
    if (c > s_book_count - 1) {
        c = s_book_count - 1;
    }
    s_book_cursor = c;
    if (s_book_cursor < s_book_scroll) {
        s_book_scroll = s_book_cursor;
    }
    if (s_book_cursor >= s_book_scroll + UI_BOOKSHELF_PAGE_ROWS) {
        s_book_scroll = s_book_cursor - UI_BOOKSHELF_PAGE_ROWS + 1;
    }
    ui_bookshelf_render_rows();
    return c;
}

static void ui_reader_load_toc(void)
{
    s_chapter_count = 0;
    ui_data_set_no_indent_offsets(NULL, 0);
    s_chapter_title_idx = -1;
    s_chapter_title[0] = '\0';
    s_toc_page_cached = -1;
    memset(s_toc_titles, 0, sizeof(s_toc_titles));
    s_toc_path[0] = '\0';
    s_toc_size = 0;

    size_t n = strlen(s_reader_path);
    if (n < 4) {
        return;
    }
    snprintf(s_toc_path, sizeof(s_toc_path), "%s", s_reader_path);
    memcpy(s_toc_path + n - 4, ".toc", 5);

    if (ui_data_file_size(s_toc_path, &s_toc_size) != UI_DATA_OK || s_toc_size == 0) {
        return;
    }

    uint32_t pos = 0;
    uint32_t line_start = 0;
    uint32_t line_len = 0;
    bool line_over = false;

    while (pos < s_toc_size && s_chapter_count < UI_MAX_CHAPTERS) {
        uint32_t want = (uint32_t)sizeof(s_toc_chunk);
        if (s_toc_size - pos < want) {
            want = s_toc_size - pos;
        }
        uint32_t got = 0;
        int rc = ui_data_read_range(s_toc_path, pos, s_toc_chunk, want, &got);
        if (rc < 0 || got == 0) {
            break;
        }
        for (uint32_t k = 0; k < got; k++) {
            char c = (char)s_toc_chunk[k];
            if (c == '\n') {
                if (!line_over && line_len > 0) {
                    ui_data_toc_item_t item;
                    if (ui_data_parse_toc(s_toc_line, line_len, s_reader_size, &item) == 1) {
                        s_chapter_offsets[s_chapter_count] = item.offset;
                        s_chapter_toc_pos[s_chapter_count] = line_start;
                        s_chapter_count++;
                    }
                }
                line_len = 0;
                line_over = false;
                line_start = pos + k + 1;
            } else if (line_len < (uint32_t)sizeof(s_toc_line) - 1) {
                s_toc_line[line_len++] = c;
            } else {
                line_over = true;
            }
        }
        pos += got;
    }
    ui_data_set_no_indent_offsets(s_chapter_offsets, s_chapter_count);
}

static void ui_toc_title_at(int idx, char *out, uint32_t cap)
{
    if (out == NULL || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (idx < 0 || idx >= s_chapter_count || s_toc_path[0] == '\0') {
        return;
    }
    uint32_t got = 0;
    int rc = ui_data_read_range(s_toc_path, s_chapter_toc_pos[idx], s_toc_readbuf,
                                (uint32_t)sizeof(s_toc_readbuf) - 1, &got);
    if (rc < 0 || got == 0) {
        return;
    }
    s_toc_readbuf[got] = '\0';
    uint32_t len = 0;
    while (len < got && s_toc_readbuf[len] != '\n') {
        len++;
    }
    ui_data_toc_item_t item;
    if (ui_data_parse_toc((const char *)s_toc_readbuf, len, s_reader_size, &item) == 1) {
        snprintf(out, cap, "%s", item.title);
    }
}

static const char *ui_current_chapter_title(void)
{
    if (s_chapter_count <= 0) {
        return "";
    }
    int idx = -1;
    for (int i = 0; i < s_chapter_count; i++) {
        if (s_chapter_offsets[i] <= s_reader_offset) {
            idx = i;
        } else {
            break;
        }
    }
    if (idx < 0) {
        return "";
    }
    if (idx != s_chapter_title_idx) {
        ui_toc_title_at(idx, s_chapter_title, (uint32_t)sizeof(s_chapter_title));
        s_chapter_title_idx = idx;
    }
    return s_chapter_title;
}

static int ui_reader_render(void)
{
    if (s_reader_body == NULL) {
        return -1;
    }
    static char buf[UI_DATA_PAGE_BYTES + 256];
    uint32_t consumed = 0;
    int lines = 0;
    int rc = ui_data_load_page(s_reader_path, s_reader_offset, &consumed, &lines, buf,
                               (uint32_t)sizeof(buf));
    if (rc != UI_DATA_OK) {
        s_reader_consumed = 0;
        lv_label_set_text(s_reader_body, "暂时读不到内容");
        return -1;
    }
    if (consumed == 0) {
        s_reader_consumed = 0;
        lv_label_set_text(s_reader_body, "已是最后一页");
        return 0;
    }
    s_reader_consumed = consumed;

    lv_label_set_text(s_reader_body, buf);

    return 0;
}

int ui_pages_bookshelf_open_selected(void)
{
    if (s_book_cursor < 0 || s_book_cursor >= s_book_count) {
        return -1;
    }
    snprintf(s_reader_path, sizeof(s_reader_path), "%s/%s", UI_DATA_DIR_BOOKS,
             s_book_names[s_book_cursor]);
    ui_data_set_para_indent("         ");
    s_reader_offset = 0;
    s_reader_consumed = 0;
    s_reader_history_count = 0;
    s_reader_size = 0;
    ui_data_file_size(s_reader_path, &s_reader_size);
    ui_reader_load_toc();

    if (!s_bookmarks_loaded) {
        ui_book_load_marks();
    }
    int idx = ui_bookmarks_find(&s_bookmarks, s_book_names[s_book_cursor]);
    if (idx >= 0 && s_bookmarks.items[idx].offset > 0) {
        uint32_t off = s_bookmarks.items[idx].offset;
        if (s_reader_size == 0 || off < s_reader_size) {
            s_reader_offset = ui_reader_align_offset(s_reader_path, off);
        }
    }

    s_reader_counting = true;
    s_reader_session_ms = 0;
    return ui_reader_render();
}

void ui_pages_reader_next_page(void)
{
    if (s_reader_consumed == 0) {
        ui_toast("已是最后一页");
        return;
    }
    if (s_reader_history_count < UI_READER_HISTORY) {
        s_reader_history[s_reader_history_count++] = s_reader_offset;
    } else {
        memmove(&s_reader_history[0], &s_reader_history[1],
                sizeof(uint32_t) * (size_t)(UI_READER_HISTORY - 1));
        s_reader_history[UI_READER_HISTORY - 1] = s_reader_offset;
    }
    s_reader_offset += s_reader_consumed;
    ui_reader_render();
    ui_book_save_progress();
}

void ui_pages_reader_prev_page(void)
{
    uint32_t target = 0;
    if (s_reader_history_count > 0) {
        target = s_reader_history[--s_reader_history_count];
    } else if (ui_data_prev_page_offset(s_reader_path, s_reader_offset, &target) != UI_DATA_OK) {
        return;
    }
    if (target >= s_reader_offset) {
        return;
    }
    s_reader_offset = target;
    ui_reader_render();
    ui_book_save_progress();
}

/* ===================== 阅读子页：菜单 / 章节目录 / 百分比定位 ===================== */

static void ui_book_menu_render(void)
{
    lv_obj_t *content = ui_page_content_book(PAGE_BOOK_MENU);
    if (content == NULL) {
        return;
    }
    lv_obj_clean(content);

    lv_obj_t *title = ui_make_title(content, "阅 读 功 能 菜 单");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

    int i;
    for (i = 0; i < s_menu_count; i++) {
        char text[64];
        switch (s_menu_actions[i]) {
        case UI_BOOK_ACT_TOC:
            snprintf(text, sizeof(text), "章节目录跳转");
            break;
        case UI_BOOK_ACT_JUMP:
            snprintf(text, sizeof(text), "百分比进度定位");
            break;
        case UI_BOOK_ACT_BRIGHT:
            snprintf(text, sizeof(text), "屏幕亮度: %d / 5 档",
                     (int)hal_display_get_backlight());
            break;
        default:
            snprintf(text, sizeof(text), "返回书架");
            break;
        }
        lv_obj_t *row = ui_make_label(content, text, false);
        bool sel = (i == s_book_menu_sel);
        lv_obj_set_width(row, 300);
        lv_obj_set_pos(row, 6, 52 + i * 44);
        lv_obj_set_style_pad_all(row, 10, 0);
        lv_obj_set_style_radius(row, 10, 0);
        lv_obj_set_style_bg_opa(row, sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        lv_obj_set_style_bg_color(row, UI_C_SELECT, 0);
        lv_obj_set_style_text_color(row, sel ? UI_C_ACCENT : UI_C_TEXT, 0);
    }
}

static uint32_t ui_reader_seek_align(uint32_t offset)
{
    if (offset < 4u) {
        return offset;
    }
    uint8_t buf[8];
    uint32_t got = 0;
    if (ui_data_read_range(s_reader_path, offset - 4u, buf, (uint32_t)sizeof(buf), &got) < 0 ||
        got <= 4u) {
        return offset;
    }
    uint32_t rel = ui_data_utf8_align_backward(buf, got, 4u);
    return (offset - 4u) + rel;
}

static int ui_reader_seek(uint32_t offset)
{
    if (s_reader_size == 0) {
        return -1;
    }
    if (offset >= s_reader_size) {
        offset = s_reader_size - 1;
    }
    uint32_t aligned = ui_reader_seek_align(offset);
    if (aligned >= s_reader_size) {
        aligned = s_reader_size - 1;
    }
    s_reader_offset = aligned;
    s_reader_history_count = 0;
    s_reader_consumed = 0;
    ui_reader_render();
    ui_book_save_progress();
    return (int)aligned;
}

static void ui_book_toc_load_page_titles(int page)
{
    memset(s_toc_titles, 0, sizeof(s_toc_titles));
    int first = page * UI_TOC_PER_PAGE;
    if (first >= s_chapter_count) {
        s_toc_page_cached = page;
        return;
    }
    uint32_t start = s_chapter_toc_pos[first];
    uint32_t end = s_toc_size;
    if (first + UI_TOC_PER_PAGE < s_chapter_count) {
        end = s_chapter_toc_pos[first + UI_TOC_PER_PAGE];
    }
    uint32_t len = end - start;
    if (len > (uint32_t)sizeof(s_toc_readbuf) - 1u) {
        len = (uint32_t)sizeof(s_toc_readbuf) - 1u;
    }
    uint32_t got = 0;
    if (ui_data_read_range(s_toc_path, start, s_toc_readbuf, len, &got) < 0 || got == 0) {
        s_toc_page_cached = page;
        return;
    }
    s_toc_readbuf[got] = '\0';
    uint32_t i = 0;
    int n = 0;
    while (i < got && n < UI_TOC_PER_PAGE) {
        uint32_t j = i;
        while (j < got && s_toc_readbuf[j] != '\n') {
            j++;
        }
        if (j >= got) {
            break;
        }
        ui_data_toc_item_t item;
        if (ui_data_parse_toc((const char *)&s_toc_readbuf[i], j - i, s_reader_size, &item) == 1) {
            memcpy(s_toc_titles[n], item.title, sizeof(item.title));
            n++;
        }
        i = (j < got) ? (j + 1u) : got;
    }
    s_toc_page_cached = page;
}

static void ui_book_toc_render(void)
{
    lv_obj_t *content = ui_page_content_book(PAGE_BOOK_TOC);
    if (content == NULL) {
        return;
    }
    lv_obj_clean(content);

    int pages = (s_chapter_count + UI_TOC_PER_PAGE - 1) / UI_TOC_PER_PAGE;
    if (pages < 1) {
        pages = 1;
    }
    if (s_book_toc_page >= pages) {
        s_book_toc_page = pages - 1;
    }
    if (s_book_toc_page < 0) {
        s_book_toc_page = 0;
    }

    char head[64];
    snprintf(head, sizeof(head), "章节目录 (共 %d 章)", s_chapter_count);
    lv_obj_t *title = ui_make_title(content, head);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

    char pagetxt[40];
    snprintf(pagetxt, sizeof(pagetxt), "%d/%d 页", s_book_toc_page + 1, pages);
    lv_obj_t *pg = ui_make_label(content, pagetxt, false);
    lv_obj_align(pg, LV_ALIGN_TOP_RIGHT, 0, 0);

    if (s_chapter_count == 0) {
        lv_obj_t *empty = ui_make_label(content, "这本书没有章节", false);
        lv_obj_align(empty, LV_ALIGN_TOP_LEFT, 0, 56);
        return;
    }

    int first = s_book_toc_page * UI_TOC_PER_PAGE;
    for (int i = 0; i < UI_TOC_PER_PAGE; i++) {
        int idx = first + i;
        if (idx >= s_chapter_count) {
            break;
        }
        lv_obj_t *row = ui_make_label(content, s_toc_titles[i], false);
        bool sel = (idx == s_book_toc_sel);
        lv_obj_set_width(row, 300);
        lv_obj_set_pos(row, 6, 52 + i * 40);
        lv_obj_set_style_pad_all(row, 6, 0);
        lv_obj_set_style_radius(row, 8, 0);
        lv_obj_set_style_bg_opa(row, sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        lv_obj_set_style_bg_color(row, UI_C_SELECT, 0);
        lv_obj_set_style_text_color(row, sel ? UI_C_ACCENT : UI_C_TEXT, 0);
        ui_use_reading_font(row);
    }
}

static void ui_book_jump_render(void)
{
    lv_obj_t *content = ui_page_content_book(PAGE_BOOK_JUMP);
    if (content == NULL) {
        return;
    }
    lv_obj_clean(content);

    lv_obj_t *title = ui_make_title(content, "进度定位跳转");
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

    char pcttxt[40];
    snprintf(pcttxt, sizeof(pcttxt), "目标阅读进度: %d%%", s_book_jump_pct);
    lv_obj_t *pct = ui_make_label(content, pcttxt, false);
    lv_obj_align(pct, LV_ALIGN_TOP_MID, 0, 90);

    lv_obj_t *bar = lv_bar_create(content);
    lv_obj_set_size(bar, UI_JUMP_BAR_W, UI_JUMP_BAR_H);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 130);
    lv_bar_set_range(bar, 0, 100);
    lv_bar_set_value(bar, s_book_jump_pct, LV_ANIM_OFF);
    lv_obj_set_style_radius(bar, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, UI_C_LINE, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(bar, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(bar, 3, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(bar, UI_C_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_INDICATOR);

    lv_obj_t *hint = ui_make_label(content, "提示: 左右推微调1%，上下推10%", false);
    ui_center_label(hint);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 175);
    lv_obj_t *hint2 = ui_make_label(content, "短按确认跳转", false);
    ui_center_label(hint2);
    lv_obj_align(hint2, LV_ALIGN_TOP_MID, 0, 200);
}

void ui_pages_book_menu_enter(void)
{
    s_book_menu_sel = 0;
    s_menu_count = 0;
    if (s_chapter_count > 0) {
        s_menu_actions[s_menu_count++] = UI_BOOK_ACT_TOC;
    }
    s_menu_actions[s_menu_count++] = UI_BOOK_ACT_JUMP;
    s_menu_actions[s_menu_count++] = UI_BOOK_ACT_BRIGHT;
    s_menu_actions[s_menu_count++] = UI_BOOK_ACT_BACK;
    ui_book_menu_render();
}

int ui_pages_book_menu_move(int delta)
{
    if (s_menu_count <= 0) {
        return 0;
    }
    int next = s_book_menu_sel + delta;
    if (next < 0) {
        next = s_menu_count - 1;
    }
    if (next >= s_menu_count) {
        next = 0;
    }
    s_book_menu_sel = next;
    ui_book_menu_render();
    return next;
}

int ui_pages_book_menu_select(void)
{
    if (s_book_menu_sel < 0 || s_book_menu_sel >= s_menu_count) {
        return UI_BOOK_ACT_BACK;
    }
    return s_menu_actions[s_book_menu_sel];
}

void ui_pages_book_menu_refresh(void)
{
    ui_book_menu_render();
}

void ui_pages_book_toc_enter(void)
{
    s_book_toc_sel = 0;
    s_book_toc_page = 0;
    ui_book_toc_load_page_titles(0);
    ui_book_toc_render();
}

int ui_pages_book_toc_move(int delta)
{
    if (s_chapter_count <= 0) {
        return -1;
    }
    int sel = s_book_toc_sel + delta;
    if (sel < 0) {
        sel = 0;
    }
    if (sel > s_chapter_count - 1) {
        sel = s_chapter_count - 1;
    }
    s_book_toc_sel = sel;
    int page = sel / UI_TOC_PER_PAGE;
    if (page != s_book_toc_page) {
        s_book_toc_page = page;
        ui_book_toc_load_page_titles(page);
    }
    ui_book_toc_render();
    return sel;
}

int ui_pages_book_toc_page(int delta)
{
    int pages = (s_chapter_count + UI_TOC_PER_PAGE - 1) / UI_TOC_PER_PAGE;
    if (pages < 1) {
        pages = 1;
    }
    int page = s_book_toc_page + delta;
    if (page < 0) {
        page = 0;
    }
    if (page > pages - 1) {
        page = pages - 1;
    }
    s_book_toc_page = page;
    int first = page * UI_TOC_PER_PAGE;
    int last = first + UI_TOC_PER_PAGE - 1;
    if (last > s_chapter_count - 1) {
        last = s_chapter_count - 1;
    }
    if (s_book_toc_sel < first) {
        s_book_toc_sel = first;
    }
    if (s_book_toc_sel > last) {
        s_book_toc_sel = last;
    }
    if (page != s_toc_page_cached) {
        ui_book_toc_load_page_titles(page);
    }
    ui_book_toc_render();
    return page;
}

int ui_pages_book_toc_select(void)
{
    if (s_book_toc_sel < 0 || s_book_toc_sel >= s_chapter_count) {
        return -1;
    }
    return ui_reader_seek(s_chapter_offsets[s_book_toc_sel]);
}

void ui_pages_book_jump_enter(void)
{
    int pct = ui_book_progress_percent(s_reader_offset, s_reader_size);
    if (pct < 0) {
        pct = 0;
    }
    if (pct > 100) {
        pct = 100;
    }
    s_book_jump_pct = pct;
    ui_book_jump_render();
}

void ui_pages_book_jump_adjust(int delta)
{
    int pct = s_book_jump_pct + delta;
    if (pct < 0) {
        pct = 0;
    }
    if (pct > 100) {
        pct = 100;
    }
    s_book_jump_pct = pct;
    ui_book_jump_render();
}

int ui_pages_book_jump_select(void)
{
    if (s_reader_size == 0) {
        return -1;
    }
    uint32_t raw = ui_data_percent_to_offset(s_reader_size, (uint32_t)s_book_jump_pct);
    return ui_reader_seek(raw);
}

/* ===================== 状态栏（三格） ===================== */

static char s_status_weather[64];
static char s_status_wifi[48];
static char s_status_battery[16];
static bool s_status_battery_warn = false;
/* 顶栏时钟（24 小时制 HH:MM）。空串 = 未校时，不显示。 */
static char s_status_clock[8];

/* 右侧那一格 = 时钟 + 电量。两块都在才用空格分开，缺一个就只显示另一个。 */
static void ui_status_repaint_all(void);

static void ui_status_right_text(char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return;
    }
    if (s_status_clock[0] != '\0' && s_status_battery[0] != '\0') {
        snprintf(out, cap, "%s %s", s_status_clock, s_status_battery);
    } else if (s_status_clock[0] != '\0') {
        snprintf(out, cap, "%s", s_status_clock);
    } else {
        snprintf(out, cap, "%s", s_status_battery);
    }
}

static void ui_status_write(ui_page_widgets_t *w)
{
    if (w->status_label != NULL) {
        lv_label_set_text(w->status_label, s_status_weather);
        lv_obj_set_style_text_color(w->status_label, UI_C_TEXT, 0);
    }
    if (w->status_mid_label != NULL) {
        lv_label_set_text(w->status_mid_label, s_status_wifi);
        lv_obj_set_style_text_color(w->status_mid_label, UI_C_TEXT, 0);
    }
    if (w->status_right_label != NULL) {
        char right[32];
        ui_status_right_text(right, sizeof right);
        lv_label_set_text(w->status_right_label, right);
        lv_obj_set_style_text_color(w->status_right_label,
                                    s_status_battery_warn ? UI_C_WARN : UI_C_TEXT, 0);
    }
}

void ui_pages_set_status(const char *weather, const char *wifi, int battery_pct)
{
    char bat[16];
    const char *w = (weather != NULL) ? weather : "";
    const char *f = (wifi != NULL) ? wifi : "";
    bool warn;

    if (battery_pct >= 0) {
        snprintf(bat, sizeof(bat), "[%d%%]", battery_pct);
    } else {
        bat[0] = '\0';
    }
    warn = (battery_pct >= 0 && battery_pct < 15);

    if (strcmp(s_status_weather, w) == 0 && strcmp(s_status_wifi, f) == 0 &&
        strcmp(s_status_battery, bat) == 0 && warn == s_status_battery_warn) {
        return;
    }
    snprintf(s_status_weather, sizeof(s_status_weather), "%s", w);
    snprintf(s_status_wifi, sizeof(s_status_wifi), "%s", f);
    snprintf(s_status_battery, sizeof(s_status_battery), "%s", bat);
    s_status_battery_warn = warn;
    s_battery_pct = battery_pct;
    if (s_battery_value_label != NULL) {
        char b2[16];
        if (battery_pct >= 0) {
            snprintf(b2, sizeof(b2), "%d%%", battery_pct);
        } else {
            b2[0] = '\0';
        }
        lv_label_set_text(s_battery_value_label, b2);
    }

    ui_status_repaint_all();
}

static void ui_status_repaint_all(void)
{
    int i;
    for (i = 0; i < PAGE_COUNT; i++) {
        if (i == PAGE_OOBE) {
            continue;
        }
        ui_status_write(&s_pages[i]);
    }
    for (i = 0; i < PAGE_BOOK_COUNT - PAGE_BOOKSHELF; i++) {
        ui_status_write(&s_book_pages[i]);
    }
}

/*
 * 顶栏时钟：UI 任务每轮调一次，内部只在**分钟变化**时重绘。
 *
 * 只显示 HH:MM（没有秒），所以 1 秒一次调用不会造成任何可见重绘；
 * 未校时（ui_data_local_minutes 返回错误）时显示为空 —— 宁可空着，
 * 也不要显示一个 1970 年的假时间。
 */
/* 时钟由 LVGL 定时器驱动（每秒一次）：任何跑 lv_timer_handler 的环境都生效，
 * 包括真机和 host 渲染器，不依赖 FreeRTOS 任务循环。 */
static void ui_clock_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    ui_pages_clock_refresh();
}

void ui_pages_clock_refresh(void)
{
    char buf[8] = "";
    int minutes = 0;
    if (ui_data_local_minutes(&minutes) == UI_DATA_OK && minutes >= 0 && minutes < 1440) {
        snprintf(buf, sizeof buf, "%02d:%02d", minutes / 60, minutes % 60);
    }
    static bool painted_once = false;
    if (painted_once && strcmp(s_status_clock, buf) == 0) {
        return;
    }
    painted_once = true;
    snprintf(s_status_clock, sizeof s_status_clock, "%s", buf);
    ui_status_repaint_all();
}

/* ===================== 解析结果页 ===================== */

static const char *ui_solve_base_hint(void)
{
    return s_solve_identify ? "上下滚动 | 短按重拍 | 长按退出"
                            : "上下滚动 | 短按追问 | 长按退出";
}

/* 语音状态也并入底部提示条（与语音对话页同一口径） */
static void ui_solve_hint_apply(void)
{
    const char *text = ui_solve_base_hint();
    if (s_voice_state == UI_VOICE_STATE_FETCHING) {
        text = "正在获取语音…";
    } else if (s_voice_state == UI_VOICE_STATE_PLAYING) {
        text = "正在播报…";
    } else if (s_voice_state == UI_VOICE_STATE_FAILED) {
        text = "语音获取失败，请稍后重试";
    }
    ui_pages_set_page_hint(PAGE_SOLVE_RESULT, text);
}

void ui_pages_set_voice_status(int state)
{
    if (state < UI_VOICE_STATE_NONE || state > UI_VOICE_STATE_FAILED) {
        state = UI_VOICE_STATE_NONE;
    }
    s_voice_state = state;
    ui_solve_hint_apply();
}

/* 正文整段重画进滚动视口：一步一个 label，高度自己量。 */
static void ui_solve_render(void)
{
    if (s_solve_view == NULL) {
        return;
    }
    lv_obj_clean(s_solve_view);

    int y = 0;
    int count = (int)s_solve_doc.count;
    for (int b = 0; b < count; b++) {
        const md_line_t *ln = &s_solve_doc.lines[b];
        if (ln->style == MD_STYLE_BLANK) {
            y += UI_SOLVE_GAP;
            continue;
        }

        lv_font_t *font = &s_font_read16;
        lv_color_t color = UI_C_TEXT;
        int indent = 0;
        const char *prefix = "";
        char ord[8];
        switch (ln->style) {
        case MD_STYLE_H1:
            font = &s_font_h1;
            break;
        case MD_STYLE_H2:
        case MD_STYLE_H3:
            font = &s_font_title;
            break;
        case MD_STYLE_UL:
            indent = UI_SOLVE_INDENT;
            prefix = "· ";
            break;
        case MD_STYLE_OL:
            indent = UI_SOLVE_INDENT;
            snprintf(ord, sizeof(ord), "%u. ", (unsigned)ln->ordinal);
            prefix = ord;
            break;
        default:
            break;
        }
        if (ln->bold) {
            color = UI_C_ACCENT;
        }
        snprintf(s_solve_line, sizeof(s_solve_line), "%s%s",
                 prefix, s_solve_md + ln->text_off);

        lv_obj_t *lb = lv_label_create(s_solve_view);
        lv_label_set_text(lb, s_solve_line);
        lv_obj_set_style_text_font(lb, font, 0);
        lv_obj_set_style_text_color(lb, color, 0);
        lv_obj_set_width(lb, UI_SOLVE_BODY_W - indent);
        lv_label_set_long_mode(lb, LV_LABEL_LONG_WRAP);
        lv_obj_align(lb, LV_ALIGN_TOP_LEFT, indent, y);

        lv_obj_update_layout(lb);
        int h = lv_obj_get_height(lb);
        if (h < UI_SOLVE_LINE_H) {
            h = UI_SOLVE_LINE_H;
        }
        y += h;
    }

    /* 追问引导句放在正文末尾（识物结果没有追问，不显示）。 */
    if (!s_solve_identify && s_solve_question[0] != '\0') {
        y += UI_SOLVE_GAP;
        lv_obj_t *q = lv_label_create(s_solve_view);
        lv_label_set_text(q, s_solve_question);
        lv_obj_set_style_text_font(q, &s_font_read16, 0);
        lv_obj_set_style_text_color(q, UI_C_ACCENT, 0);
        lv_obj_set_width(q, UI_SOLVE_BODY_W);
        lv_label_set_long_mode(q, LV_LABEL_LONG_WRAP);
        lv_obj_align(q, LV_ALIGN_TOP_LEFT, 0, y);
    }
    lv_obj_update_layout(s_solve_view);
}

static void ui_solve_set_body(const char *markdown, const char *question)
{
    snprintf(s_solve_text, sizeof(s_solve_text), "%s", (markdown != NULL) ? markdown : "");
    snprintf(s_solve_question, sizeof(s_solve_question), "%s", (question != NULL) ? question : "");
    s_solve_doc.count = 0;
    (void)md_parse_str(s_solve_text, s_solve_md, sizeof(s_solve_md), &s_solve_doc);
    ui_solve_render();
    if (s_solve_view != NULL) {
        lv_obj_update_layout(s_solve_view);
        lv_obj_scroll_to_y(s_solve_view, 0, LV_ANIM_OFF);   /* 新内容从顶部开始看 */
    }
}

void ui_pages_set_solve_result(const char *markdown, const char *question)
{
    s_voice_state = UI_VOICE_STATE_NONE;
    ui_solve_set_body(markdown, question);
    ui_solve_hint_apply();
}

bool ui_pages_solve_scroll(int delta)
{
    if (s_solve_view == NULL) {
        return false;
    }
    /* 与语音对话页一致：半屏步进；delta=-1 往上（早一点的内容），+1 往下。 */
    lv_coord_t cur = lv_obj_get_scroll_top(s_solve_view);
    lv_coord_t max = cur + lv_obj_get_scroll_bottom(s_solve_view);
    if (max <= 0) {
        return false;
    }
    int step = (int)lv_obj_get_height(s_solve_view) / 2;
    if (step < 1) {
        step = 1;
    }
    lv_coord_t target = (lv_coord_t)((int)cur + delta * step);
    if (target < 0) {
        target = 0;
    }
    if (target > max) {
        target = max;
    }
    if (target == cur) {
        return false;
    }
    lv_obj_scroll_to_y(s_solve_view, target, LV_ANIM_OFF);
    return true;
}


lv_obj_t *ui_page_root(ui_page_t page)
{
    if (page >= PAGE_COUNT) {
        return NULL;
    }
    return s_pages[page].root;
}

lv_obj_t *ui_page_content(ui_page_t page)
{
    if (page >= PAGE_COUNT) {
        return NULL;
    }
    return s_pages[page].content;
}

lv_obj_t *ui_page_root_book(ui_book_page_t page)
{
    int idx = (int)page - (int)PAGE_BOOKSHELF;
    if (idx < 0 || idx >= PAGE_BOOK_COUNT - PAGE_BOOKSHELF) {
        return NULL;
    }
    return s_book_pages[idx].root;
}

lv_obj_t *ui_page_content_book(ui_book_page_t page)
{
    int idx = (int)page - (int)PAGE_BOOKSHELF;
    if (idx < 0 || idx >= PAGE_BOOK_COUNT - PAGE_BOOKSHELF) {
        return NULL;
    }
    return s_book_pages[idx].content;
}

void ui_pages_ota_set_button_text(const char *text)
{
    if (s_ota_btn_label == NULL || text == NULL) {
        return;
    }
    lv_label_set_text(s_ota_btn_label, text);
}

lv_obj_t *ui_overlay_root(ui_overlay_t overlay)
{
    if (overlay >= OVERLAY_COUNT) {
        return NULL;
    }
    return s_overlays[overlay].root;
}

void ui_overlay_set_text(ui_overlay_t overlay, const char *text)
{
    if (overlay >= OVERLAY_COUNT || s_overlays[overlay].label == NULL) {
        return;
    }
    lv_label_set_text(s_overlays[overlay].label, text);
}

/** 录音电平（0~5 档）—— 点亮 0~9 个点，看得见有没有录到声音。 */
void ui_overlay_set_record_level(uint8_t level)
{
    if (level > 5) {
        level = 5;
    }
    int lit = (int)level * REC_METER_DOTS / 5;
    for (int i = 0; i < REC_METER_DOTS; i++) {
        if (s_rec_meter[i] == NULL) {
            continue;
        }
        lv_obj_set_style_bg_color(s_rec_meter[i], (i < lit) ? UI_C_ACCENT : UI_C_LINE, 0);
    }
}

void ui_overlay_set_visible(ui_overlay_t overlay, bool visible)
{
    if (overlay >= OVERLAY_COUNT || s_overlays[overlay].root == NULL) {
        return;
    }
    if (visible) {
        lv_obj_clear_flag(s_overlays[overlay].root, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_overlays[overlay].root, LV_OBJ_FLAG_HIDDEN);
    }
}

/* ===================== 存储卡管理页 (PAGE_STORAGE) ===================== */

/*
 * 为什么是网格化选择（2026-12-11）：
 *   这一页只有 4 个格子（状态 + 3 个操作），文字列表 ("> 清空内容" 那种)
 *   既占地方又看不出每项做什么。改成 2×2 网格：
 *     格0 存储状态   —— 信息格，显示容量/已用，**不可执行**
 *     格1 清空内容   —— 温和：删书籍/学科包/记录，保留 /config
 *     格2 格式化卡   —— 危险：整卡重写文件系统
 *     格3 恢复出厂   —— 危险：清内容 + 重置档案
 *
 * 危险项必须**长按**才执行（短按只选中），沿用关机那套「长按确认」的手感。
 *
 * 格式化 / 清空都是长耗时（格式化 32GB 卡要几分钟），所以走**异步**：
 *   UI 投递不等待 -> 存储任务执行 -> 写 ui_storage_state -> UI 轮询显示进度。
 */

#define STORAGE_GRID_COLS 2
#define STORAGE_GRID_ROWS 2
#define STORAGE_CELL_W    146
#define STORAGE_CELL_H    92
#define STORAGE_GRID_Y    58

static lv_obj_t *s_storage_value_labels[UI_STORAGE_ITEM_COUNT];
static uint32_t s_storage_refresh_ms = 0;
/* 异步容量读的在飞标记：一次只允许一个（见 ui_pages_storage_tick） */
static bool s_space_pending = false;
static uint32_t s_space_seq_at_post = 0;

static void ui_storage_format_bytes(char *out, size_t cap, uint64_t bytes)
{
    if (out == NULL || cap == 0) {
        return;
    }
    if (bytes >= (1024ULL * 1024ULL * 1024ULL)) {
        snprintf(out, cap, "%llu.%llu GB",
                 (unsigned long long)(bytes / (1024ULL * 1024ULL * 1024ULL)),
                 (unsigned long long)((bytes % (1024ULL * 1024ULL * 1024ULL)) /
                                      (1024ULL * 1024ULL * 1024ULL) / 10ULL));
    } else if (bytes >= (1024ULL * 1024ULL)) {
        snprintf(out, cap, "%llu MB",
                 (unsigned long long)(bytes / (1024ULL * 1024ULL)));
    } else {
        snprintf(out, cap, "%llu KB",
                 (unsigned long long)(bytes / 1024ULL));
    }
}

/*
 * 刷新状态格。
 * ⚠️ 读容量要走存储队列（同步等回执），**不能在页面 build 里调** ——
 *    刚进页面时队列可能正忙着下载，会把 UI 卡住 1.5 秒。
 *    所以 build 只摆格子，容量由 ui_pages_storage_tick 定期异步刷新。
 */
void ui_pages_storage_refresh(void)
{
    if (s_storage_value_labels[UI_STORAGE_ITEM_STATUS] == NULL) {
        return;
    }

    /* 操作进行中：状态格显示进度，其余项禁用。 */
    ui_storage_op_state_t st = ui_storage_state_get();
    if (st == UI_STORAGE_OP_RUNNING) {
        lv_label_set_text(s_storage_value_labels[UI_STORAGE_ITEM_STATUS], "处理中，请勿拔卡");
        return;
    }
    if (st == UI_STORAGE_OP_DONE) {
        lv_label_set_text(s_storage_value_labels[UI_STORAGE_ITEM_STATUS], "操作完成");
        ui_storage_state_clear();
        return;
    }
    if (st == UI_STORAGE_OP_FAILED) {
        lv_label_set_text(s_storage_value_labels[UI_STORAGE_ITEM_STATUS], "操作失败");
        ui_storage_state_clear();
        return;
    }

    /* 容量是**异步**读来的（存储任务读卡 → 发布 → 这里取）。
     * 同步读会把 UI 线程卡住最多 1.5 秒，而这一页每 2 秒刷一次 ——
     * 卡一忙界面就周期性僵住（学生按什么都没反应）。 */
    uint64_t total = 0;
    uint64_t used = 0;
    uint32_t seq = 0;
    if (!ui_storage_space_read(&total, &used, &seq)) {
        lv_label_set_text(s_storage_value_labels[UI_STORAGE_ITEM_STATUS], "读取中");
        return;
    }
    if (total == 0) {
        lv_label_set_text(s_storage_value_labels[UI_STORAGE_ITEM_STATUS], "未检测到存储卡");
        return;
    }
    char total_s[24];
    char used_s[24];
    ui_storage_format_bytes(total_s, sizeof(total_s), total);
    ui_storage_format_bytes(used_s, sizeof(used_s), used);
    /* 缓冲留够：已用/总量两个字符串最长各 23 字节，加上前缀与分隔符仍要放得下。 */
    char buf[80];
    /*
     * 空间紧张时提示。
     *
     * 文案要**短**：这一格的值标签只有 cell 宽减 92（约 54px）宽，
     * 且是 LV_LABEL_LONG_WRAP —— "空间紧张 已用 12.3 GB / 64.0 GB" 会折成三行，
     * 把格子撑破。所以紧张时只说结论，不重复容量数字。
     */
    if (total > used && (total - used) < STORAGE_LOW_SPACE_BYTES) {
        snprintf(buf, sizeof(buf), "空间紧张！");
    } else {
        snprintf(buf, sizeof(buf), "已用 %s / %s", used_s, total_s);
    }
    lv_label_set_text(s_storage_value_labels[UI_STORAGE_ITEM_STATUS], buf);
}

static void ui_build_storage(lv_obj_t *content)
{
    lv_obj_t *title = ui_make_title(content, "存储卡");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

    ui_pages_grid_begin(PAGE_STORAGE, content, STORAGE_GRID_COLS, STORAGE_GRID_ROWS);
    ui_pages_grid_set_layout(PAGE_STORAGE, STORAGE_CELL_W, STORAGE_CELL_H, NULL, 0);

    int i;
    for (i = 0; i < UI_STORAGE_ITEM_COUNT; i++) {
        lv_obj_t *val = NULL;
        ui_pages_grid_add(PAGE_STORAGE, "", &val);
        s_storage_value_labels[i] = val;
    }
    ui_pages_grid_set_text(PAGE_STORAGE, UI_STORAGE_ITEM_STATUS, "存储状态");
    ui_pages_grid_set_text(PAGE_STORAGE, UI_STORAGE_ITEM_CLEAR,  "清空内容");
    ui_pages_grid_set_text(PAGE_STORAGE, UI_STORAGE_ITEM_FORMAT, "格式化 TF 卡");
    ui_pages_grid_set_text(PAGE_STORAGE, UI_STORAGE_ITEM_FACTORY, "恢复出厂");

    ui_pages_grid_set_value(PAGE_STORAGE, UI_STORAGE_ITEM_STATUS, "读取中");
    ui_pages_grid_set_value(PAGE_STORAGE, UI_STORAGE_ITEM_CLEAR,  "保留设置");
    ui_pages_grid_set_value(PAGE_STORAGE, UI_STORAGE_ITEM_FORMAT, "重写整卡");
    ui_pages_grid_set_value(PAGE_STORAGE, UI_STORAGE_ITEM_FACTORY, "清空全部数据");

    ui_pages_grid_set_origin(PAGE_STORAGE, 8, STORAGE_GRID_Y);
    ui_pages_grid_render(PAGE_STORAGE);
}

void ui_pages_storage_enter(void)
{
    /* 归零 → 第一个 tick 立刻投递一次异步容量读（页面刚进来时显示「读取中」，
     * 读到后自动刷新）。 */
    s_storage_refresh_ms = 0;
    s_space_pending = false;
    ui_pages_storage_refresh();
}

int ui_pages_storage_item(void)
{
    return ui_pages_cursor_index(PAGE_STORAGE);
}

/*
 * 短按某个操作项 —— 三个破坏性项**一律弹确认框**。
 *
 * 为什么不用「长按确认」：长按在这台设备上已经被「逐级返回」占用
 * （各页面长按 = 退出）。同一个手势不能既当确认又当退出 —— 二者互斥，
 * 用户根本不知道按下去会发生什么。确认框把两件事分开：
 * **短按 = 选择（确定/取消）**，长按 = 退出当前页。
 *
 * 「清空内容」以前是**直接执行**（以为它温和）—— 用户反馈「一点就把数据
 * 擦掉，连个提示都没有」。它删的是书、学科包、学习记录，一点就是全没了，
 * 比格式化只差一个「保留 /config」。所以三个项统一走确认框。
 *
 * 返回 0 = 已受理，负值 = 出错。
 */
int ui_pages_storage_activate(int item)
{
    /* 已有操作在跑（格式化 32GB 卡要几分钟）：不受理新的破坏性操作。 */
    if (ui_storage_state_get() == UI_STORAGE_OP_RUNNING) {
        ui_toast("正在处理，请勿拔卡");
        return -1;
    }
    switch (item) {
    case UI_STORAGE_ITEM_CLEAR:
        ui_confirm_open("清空内容？",
                        "将删除卡上的电子书、学科包与学习记录。配网档案保留，Wi-Fi 不受影响。",
                        "确定", "取消", UI_STORAGE_ITEM_CLEAR);
        return 0;
    case UI_STORAGE_ITEM_FORMAT:
        ui_confirm_open("格式化 TF 卡？",
                        "将重写整张卡，所有内容与配网档案都会丢失。Wi-Fi 不受影响。",
                        "确定", "取消", UI_STORAGE_ITEM_FORMAT);
        return 0;
    case UI_STORAGE_ITEM_FACTORY:
        ui_confirm_open("恢复出厂？",
                        "将清空卡上内容并重置档案，设备回到未登记状态。Wi-Fi 不受影响。",
                        "确定", "取消", UI_STORAGE_ITEM_FACTORY);
        return 0;
    default:
        return -1;
    }
}

/*
 * 真正执行一个操作 —— 确认框点了「确定」之后才走到这里。
 *
 * 三个操作**一律走异步**（投递不等待 + 状态轮询）：
 *   - 格式化：整卡重写，32GB 卡要几分钟；
 *   - 清空：递归删 /books /subjects /records /cache，同步等会**卡死 UI 线程**
 *     （UI 数据层超时只有 1500ms，超时既报错又泄漏信号量，屏幕会僵住）；
 *   - 恢复出厂：清内容 + 重置档案，同上。
 */
static int ui_pages_storage_run(int item)
{
    switch (item) {
    case UI_STORAGE_ITEM_CLEAR:
    case UI_STORAGE_ITEM_FORMAT:
    case UI_STORAGE_ITEM_FACTORY: {
        if (ui_storage_state_get() == UI_STORAGE_OP_RUNNING) {
            ui_toast("正在处理，请稍候");
            return -1;
        }
        if (!ui_storage_state_begin(0)) {
            ui_toast("正在处理，请稍候");
            return -1;
        }
        /* 格式化 = 整卡重写；清空 = 只删内容（保留 config）；恢复出厂 = 清内容 + 重置档案。 */
        uint8_t op = 14; /* STORAGE_OP_CLEAR_CONTENT */
        if (item == UI_STORAGE_ITEM_FORMAT) {
            op = 13; /* STORAGE_OP_FORMAT_CARD */
        } else if (item == UI_STORAGE_ITEM_FACTORY) {
            op = 16; /* STORAGE_OP_FACTORY_RESET */
        }
        if (!hal_storage_post_async(op)) {
            /* 投递失败 → 回滚状态。必须用 abort（**强制**回 IDLE）：
             * clear() 在 RUNNING 时直接返回 —— 状态会永远卡在 RUNNING，
             * 存储页从此拒绝格式化/清空/恢复出厂，只能重启设备。 */
            ui_storage_state_abort();
            ui_toast("操作提交失败");
            return -1;
        }
        if (item == UI_STORAGE_ITEM_FORMAT) {
            ui_toast("正在格式化，请勿拔卡");
        } else if (item == UI_STORAGE_ITEM_FACTORY) {
            ui_toast("正在恢复出厂");
        } else {
            ui_toast("正在清空内容");
        }
        return 0;
    }
    default:
        return -1;
    }
}

/* 确认框点了「确定」后由 router 调用：执行待办操作。 */
void ui_pages_storage_commit(int pending_action)
{
    if (pending_action < 0) {
        return;
    }
    ui_pages_storage_run(pending_action);
}

/*
 * 定期刷新状态格（容量会随下载/删除变化）。
 * 只在存储卡页上跑，2 秒一次。
 */
void ui_pages_storage_tick(uint32_t now_ms)
{
    if (s_storage_value_labels[UI_STORAGE_ITEM_STATUS] == NULL) {
        return;
    }
    if ((int32_t)(now_ms - s_storage_refresh_ms) < 0) {
        return;
    }
    s_storage_refresh_ms = now_ms + 2000;

    /* 投递一次**异步**容量读（投递不等待，结果由存储任务发布）。
     * 一次只允许一个在飞：卡被占住时（比如正在格式化）不要把存储队列塞满
     * —— 队列满了，破坏性操作就投递不上去（H4 那条）。 */
    uint64_t total = 0;
    uint64_t used = 0;
    uint32_t seq = 0;
    bool have = ui_storage_space_read(&total, &used, &seq);
    if (s_space_pending) {
        if (have && seq != s_space_seq_at_post) {
            s_space_pending = false; /* 上一次读回来了 */
        }
    }
    if (!s_space_pending && ui_storage_state_get() != UI_STORAGE_OP_RUNNING) {
        if (ui_data_storage_space_async() == UI_DATA_OK) {
            s_space_pending = true;
            s_space_seq_at_post = seq;
        }
    }

    ui_pages_storage_refresh();
}

/* ===================== 确认框 (OVERLAY_CONFIRM) ===================== */

/*
 * 为什么是浮层而不是独立页面：
 *   确认框是**盖在当前页上**的模态 —— 底下还看得见「存储卡」那页的格子，
 *   用户知道自己在确认什么操作。做成独立页面会丢掉上下文，还得再跳回来。
 *
 * 结构：
 *   半透明遮罩（全屏）
 *     └ 卡片（居中）
 *         ├ 标题（做什么）
 *         ├ 说明（会丢什么）
 *         └ 两个按钮格：「取消」「确定」（光标默认落在取消）
 *
 * 光标**默认落在「取消」**：危险操作要多点一下才生效，误触不会直接擦卡。
 */

static lv_obj_t *s_confirm_ok = NULL;
static lv_obj_t *s_confirm_cancel = NULL;
static lv_obj_t *s_confirm_title = NULL;
static lv_obj_t *s_confirm_detail = NULL;
static int s_confirm_choice = UI_CONFIRM_CHOICE_CANCEL;
static int s_confirm_pending = -1;

static void ui_confirm_render(void)
{
    if (s_confirm_ok != NULL) {
        lv_obj_set_style_bg_color(s_confirm_ok,
                                  (s_confirm_choice == UI_CONFIRM_CHOICE_OK) ? UI_C_SELECT : UI_C_CARD, 0);
        lv_obj_t *l = lv_obj_get_child(s_confirm_ok, 0);
        if (l != NULL) {
            lv_obj_set_style_text_color(l,
                                        (s_confirm_choice == UI_CONFIRM_CHOICE_OK) ? UI_C_ACCENT : UI_C_TEXT, 0);
        }
    }
    if (s_confirm_cancel != NULL) {
        lv_obj_set_style_bg_color(s_confirm_cancel,
                                  (s_confirm_choice == UI_CONFIRM_CHOICE_CANCEL) ? UI_C_SELECT : UI_C_CARD, 0);
        lv_obj_t *l = lv_obj_get_child(s_confirm_cancel, 0);
        if (l != NULL) {
            lv_obj_set_style_text_color(l,
                                        (s_confirm_choice == UI_CONFIRM_CHOICE_CANCEL) ? UI_C_ACCENT : UI_C_TEXT, 0);
        }
    }
}

static void ui_confirm_build(lv_obj_t *parent)
{
    lv_obj_t *root = lv_obj_create(parent);
    lv_obj_set_size(root, 320, 480);
    lv_obj_set_pos(root, 0, 0);
    lv_obj_set_style_bg_color(root, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_50, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(root, LV_OBJ_FLAG_HIDDEN);

    /*
     * ⚠️ 顺序很重要：**先 remove_style_all 再 set_size**。
     *    remove_style_all 会把 lv_obj_set_size 设的宽高一起清掉 ——
     *    反过来写，卡片会塌成内容大小（标题被裁、按钮没位置）。
     */
    lv_obj_t *card = lv_obj_create(root);
    lv_obj_remove_style_all(card);
    lv_obj_add_style(card, &s_style_card, LV_PART_MAIN);
    lv_obj_set_size(card, 288, 224);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, -16);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(card, 0, 0);

    s_confirm_title = lv_label_create(card);
    lv_label_set_text(s_confirm_title, "确认操作");
    lv_obj_add_style(s_confirm_title, &s_style_title, 0);
    lv_obj_set_width(s_confirm_title, 256);
    lv_obj_set_style_text_align(s_confirm_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_confirm_title, LV_ALIGN_TOP_MID, 0, 14);

    s_confirm_detail = lv_label_create(card);
    lv_label_set_text(s_confirm_detail, "");
    lv_obj_add_style(s_confirm_detail, &s_style_body, 0);
    lv_obj_set_width(s_confirm_detail, 256);
    lv_label_set_long_mode(s_confirm_detail, LV_LABEL_LONG_WRAP);
    lv_obj_align(s_confirm_detail, LV_ALIGN_TOP_MID, 0, 52);

    /* 两个按钮格：取消（左）确定（右）。 */
    s_confirm_cancel = lv_obj_create(card);
    lv_obj_remove_style_all(s_confirm_cancel);
    lv_obj_set_size(s_confirm_cancel, 124, 44);
    lv_obj_set_style_bg_color(s_confirm_cancel, UI_C_CARD, 0);
    lv_obj_set_style_bg_opa(s_confirm_cancel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_confirm_cancel, 10, 0);
    lv_obj_set_style_pad_all(s_confirm_cancel, 4, 0);
    lv_obj_clear_flag(s_confirm_cancel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(s_confirm_cancel, LV_ALIGN_BOTTOM_LEFT, 12, -12);
    lv_obj_t *cl = lv_label_create(s_confirm_cancel);
    lv_label_set_text(cl, "取消");
    lv_obj_add_style(cl, &s_style_body, 0);
    lv_obj_set_width(cl, 116);
    lv_obj_set_style_text_align(cl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(cl, LV_ALIGN_LEFT_MID, 0, 0);

    s_confirm_ok = lv_obj_create(card);
    lv_obj_remove_style_all(s_confirm_ok);
    lv_obj_set_size(s_confirm_ok, 124, 44);
    lv_obj_set_style_bg_color(s_confirm_ok, UI_C_CARD, 0);
    lv_obj_set_style_bg_opa(s_confirm_ok, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_confirm_ok, 10, 0);
    lv_obj_set_style_pad_all(s_confirm_ok, 4, 0);
    lv_obj_clear_flag(s_confirm_ok, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(s_confirm_ok, LV_ALIGN_BOTTOM_RIGHT, -12, -12);
    lv_obj_t *ol = lv_label_create(s_confirm_ok);
    lv_label_set_text(ol, "确定");
    lv_obj_add_style(ol, &s_style_body, 0);
    lv_obj_set_width(ol, 116);
    lv_obj_set_style_text_align(ol, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(ol, LV_ALIGN_LEFT_MID, 0, 0);

    s_overlays[OVERLAY_CONFIRM].root = root;
    s_overlays[OVERLAY_CONFIRM].label = s_confirm_title;
}

void ui_confirm_open(const char *title, const char *detail,
                     const char *ok_text, const char *cancel_text,
                     int pending_action)
{
    s_confirm_pending = pending_action;
    if (s_confirm_title != NULL) {
        lv_label_set_text(s_confirm_title, (title != NULL) ? title : "确认操作");
    }
    if (s_confirm_detail != NULL) {
        lv_label_set_text(s_confirm_detail, (detail != NULL) ? detail : "");
    }
    if (s_confirm_ok != NULL) {
        lv_obj_t *l = lv_obj_get_child(s_confirm_ok, 0);
        if (l != NULL) {
            lv_label_set_text(l, (ok_text != NULL) ? ok_text : "确定");
        }
    }
    if (s_confirm_cancel != NULL) {
        lv_obj_t *l = lv_obj_get_child(s_confirm_cancel, 0);
        if (l != NULL) {
            lv_label_set_text(l, (cancel_text != NULL) ? cancel_text : "取消");
        }
    }
    /* 危险操作：光标默认落在「取消」，多按一下才生效。 */
    s_confirm_choice = UI_CONFIRM_CHOICE_CANCEL;
    ui_confirm_render();
    ui_overlay_push(OVERLAY_CONFIRM);
}

void ui_confirm_close(void)
{
    ui_overlay_pop(OVERLAY_CONFIRM);
}

bool ui_confirm_is_open(void)
{
    return ui_overlay_top() == OVERLAY_CONFIRM;
}

int ui_confirm_choice(void)
{
    return s_confirm_choice;
}

void ui_confirm_move(int delta)
{
    if (delta == 0) {
        return;
    }
    s_confirm_choice = (s_confirm_choice == UI_CONFIRM_CHOICE_OK) ?
                       UI_CONFIRM_CHOICE_CANCEL : UI_CONFIRM_CHOICE_OK;
    ui_confirm_render();
}

int ui_confirm_select(void)
{
    int choice = s_confirm_choice;
    ui_overlay_pop(OVERLAY_CONFIRM);
    return choice;
}

int ui_confirm_pending_action(void)
{
    return s_confirm_pending;
}
