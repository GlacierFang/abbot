/*
 * ui_pages.cpp —— 13 个核心页面 + 电子书子页面 + 三层浮层的 LVGL 骨架
 *
 * 契约来源: abbot/doc/03 §二 三区骨架 / §三 浮层优先级 / §五 页面线框,
 *           abbot/doc/07 电子书子页面。
 *
 * 设计约定:
 *   - 本文件只负责**建页面**与**画内容**, 不做路由决策、不计时。
 *   - 路由决策在 ui_router.cpp; 手势的短按/长按判定由 HAL 裁定后传入。
 *   - 严禁在本文件里出现任何阻塞式网络 / TF 卡 IO —— 那是 task_net_worker / task_storage 的活。
 *   - 严禁出现 AES / HTTP / signature / Token / Python / Traceback 等技术术语字样。
 */
#include "pomo_state.h"
#include "ui_pages.h"

#include <stdio.h>
#include <string.h>

#include "lvgl.h"
#include "ui_font.h"
#include "ui_markdown.h"
#include "ui_voice_chat.h"
#include "preview_pool.h"
#include "card_progress.h"
#include "ui_error.h"

#include "hal_interfaces.h"
#include "keypad_editor.h"
#include "net_api.h"
#include "ui_book_guard.h"
#include "ui_data.h"
#include "ui_ota_page.h"
#include "ota_client.h"   /* ota_status_t / ota_get_status（设备信息页要显示固件版本） */
#include "ui_weather.h"
#include "city_db.h"
#include "ui_wifi_bg.h"
#include "ui_unibg.h"
#include "ui_home_icons.h"
#include "wifi_model.h"

/* ===================== 颜色（中性骨架，落地前按 doc/03 §一 核对） ===================== */
#define UI_C_BG        lv_color_hex(0xFFFFFF)
#define UI_C_CARD      lv_color_hex(0xF2F4F7)
#define UI_C_LINE      lv_color_hex(0xD7DCE3)
#define UI_C_TEXT      lv_color_hex(0x1F2430)
#define UI_C_SUBTEXT   lv_color_hex(0x6B7280)
/* 主色（墨绿）—— 2026-11-30 定：壁纸是米白+沙金的暖调纸感，饱和蓝贴上去像外来色。
 * 模拟屏同值见 server/web/index.html 的 COL.acc，改一处必须同时改另一处。 */
#define UI_C_ACCENT    lv_color_hex(0x166534)
#define UI_C_WARN      lv_color_hex(0xB42318)
#define UI_C_SELECT    lv_color_hex(0xE8F1EA)   /* 选中行底色 —— 模拟屏同值 COL.sel */
/* 深色浮层（提示条 / 录音浮层）上的字 —— **浅色**。
 * 底色是 UI_C_TEXT 同值的墨蓝，用 UI_C_TEXT 当字色会「深底深字」看不见（F1-3 走查发现）。 */
#define UI_C_ON_DARK    lv_color_hex(0xF5F7FA)

/* ===================== 三区几何（doc/03 §二） ===================== */
#define UI_STATUS_H    24
#define UI_HINT_H      32
#define UI_CONTENT_Y   UI_STATUS_H
#define UI_CONTENT_H   (480 - UI_STATUS_H - UI_HINT_H)   /* 424 */
#define UI_PAD         8

static lv_style_t s_style_root;
static lv_style_t s_style_card;
static lv_style_t s_style_title;
/* 主字库的可写副本（挂城市补充字库的 fallback 链，见 ui_styles_init） */
static lv_font_t s_font_title;
/* 界面 12 号字（阅读字库不在时正文用它；城市补充字库挂在它的 fallback 上） */
static lv_font_t s_font_ui12;
/* 阅读字库（F7-3，12px / 3898 字 / 思源黑体 CN OFL）：**只给书里的文字用** ——
 * 界面自己的文案仍走界面字库（界面像素不变，基准帧不被带偏）。 */
static lv_font_t s_font_read12;
/* F4-3：H1 用的 20 号字（字号只有 12/16/20 三套，不新增字号） */
static lv_font_t s_font_h1;
static lv_font_t s_font_body;
static lv_font_t s_font_hint;
static lv_font_t s_font_status;
static lv_style_t s_style_body;
static lv_style_t s_style_on_dark;   /* 深底浅字（提示条 / 录音浮层）*/
static lv_style_t s_style_hint;
static lv_style_t s_style_status;
static bool s_styles_ready = false;

/* 页面内容对象句柄, 每个页面一个 */
typedef struct {
    lv_obj_t *root;
    lv_obj_t *status;
    lv_obj_t *status_label;       /* 顶栏左格: 天气 */
    lv_obj_t *status_mid_label;   /* 顶栏中格: Wi-Fi */
    lv_obj_t *status_right_label; /* 顶栏右格: 电量 */
    lv_obj_t *content;
    lv_obj_t *hint;
} ui_page_widgets_t;

static ui_page_widgets_t s_pages[PAGE_COUNT];
static ui_page_widgets_t s_book_pages[PAGE_BOOK_COUNT - PAGE_BOOKSHELF];

/* ===================== 列表光标（doc/03 §三） ===================== */

#define UI_MAX_ITEMS 12          /* 每页最多可选行数 */
#define UI_ITEM_TEXT_MAX 72      /* 行文案（不含行首标记）上限 */
#define UI_SOLVE_TEXT_MAX 1024   /* 解析正文缓存上限 */
#define UI_SOLVE_LINES 13        /* 正文一屏显示的行数（= 渲染块数） */
/* F4-3：正文排版常量 —— 一块 = md 的一行。 */
#define UI_SOLVE_LINE_H   14     /* 正文行高（12 号字） */
#define UI_SOLVE_BODY_W   296    /* 正文可用宽度 */
#define UI_SOLVE_INDENT   14     /* 列表项缩进 */
#define UI_SOLVE_GAP      7      /* 空行（段间距） */
#define UI_SOLVE_VIEW_H   (UI_SOLVE_LINES * UI_SOLVE_LINE_H)  /* 正文视口高 182 */

typedef struct {
    lv_obj_t *row;
    lv_obj_t *label;
    char text[UI_ITEM_TEXT_MAX]; /* 去掉行首 "> " / "  " 标记后的原文 */
} ui_item_t;

static ui_item_t s_items[PAGE_COUNT][UI_MAX_ITEMS];
static uint8_t s_item_count[PAGE_COUNT];
static uint8_t s_cursor[PAGE_COUNT];
static int s_build_page = -1;     /* 正在构建的页面（-1 = 不登记条目） */

/* 光标渲染（定义在文件后面的「列表光标」段 —— 这里先前置声明） */
static void ui_cursor_render(ui_page_t page);

/* 解析结果页的动态内容 */
static lv_obj_t *s_solve_question = NULL;
static lv_obj_t *s_solve_voice = NULL;   /* 语音状态行（F4-4：底部菜单上方） */
static int s_voice_state = UI_VOICE_STATE_NONE;
static char s_solve_text[UI_SOLVE_TEXT_MAX];   /* 原文 */
/* F4-3：正文按 Markdown 解析成「块」，逐块建标签。 */
static char s_solve_md[UI_SOLVE_TEXT_MAX];     /* md_parse 的行文本（各行 NUL 结尾） */
static md_doc_t s_solve_doc;
static lv_obj_t *s_solve_labels[UI_SOLVE_LINES]; /* 一屏 13 个块标签（复用） */
static int s_solve_block = 0;    /* 滚动：第一个可见块 */
static int s_solve_shown = 0;    /* 上一屏显示了几个块 */
static char s_solve_line[UI_SOLVE_TEXT_MAX];  /* 拼前缀用的行缓冲（static：别占任务栈） */

/* 语音状态行刷新（定义在文件后面的「解析结果页」段） */
static void ui_solve_voice_apply(void);
/* 正文渲染（定义在文件后面的「解析结果页」段） */
static void ui_solve_render(void);
static void ui_solve_set_body(const char *markdown);
/* 阅读字库应用（定义在电子书段，解题结果页要用）—— 前面先声明。 */
static void ui_use_reading_font(lv_obj_t *label);

/* 语音状态行（F4-4）的排版常量 —— 底部一摞是「状态行 / 反问 / 菜单项」。
 * 菜单行高 34px（ui_make_list_item），状态行紧贴菜单上方，
 * 反问文案在状态行出现时上移一行（12 号字行高 14px）让出位置。 */
#define UI_SOLVE_MENU_H      34
#define UI_SOLVE_VOICE_Y     (-UI_SOLVE_MENU_H)
#define UI_SOLVE_QUESTION_Y  (-UI_SOLVE_MENU_H)


/* ===================== 格子选择器（3 列网格） =====================
 *
 * 为什么有它：320×480 竖屏，一列列表只露 6~8 行 —— 34 个省要翻十几屏，
 * 选「所在城市」这种事根本没法用。换成 3 列格子，一屏 15~24 个候选。
 *
 * 交互与首页六宫格、虚拟键盘同一套：
 *   上下 = 换行（±列数）；左右 = 行内移动（±1）；
 *   边界**不循环**（到头就停 —— 循环会让人以为跳到别的页去了）；
 *   短按 = 选中该格；长按 = 逐级返回。
 *
 * 与旧列表**共用光标与项序**（s_cursor / s_item_count / s_items）——
 * 所以页面动作（短按进哪一页）一行都不用改，只有排版与导航变了。
 */
#define UI_GRID_MAX_CELLS 40   /* 一页最多多少格（省 34 个够用） */
#define UI_GRID_CELL_W     96
#define UI_GRID_CELL_H     54
#define UI_GRID_GAP         6

static lv_obj_t *s_grid_parent[PAGE_COUNT];
static lv_obj_t *s_grid_cell[PAGE_COUNT][UI_GRID_MAX_CELLS];
static lv_obj_t *s_grid_label[PAGE_COUNT][UI_GRID_MAX_CELLS];
static lv_obj_t *s_grid_value[PAGE_COUNT][UI_GRID_MAX_CELLS];
static char s_grid_text[PAGE_COUNT][UI_GRID_MAX_CELLS][UI_ITEM_TEXT_MAX];
static int s_grid_cols[PAGE_COUNT];     /* 0 = 这页不是格子页 */
static int s_grid_rows[PAGE_COUNT];     /* 一屏几行 */
static int s_grid_scroll[PAGE_COUNT];   /* 滚动行偏移 */
static int s_grid_created[PAGE_COUNT];  /* 实际建了多少格（≠ 当前项数） */
static int s_grid_x[PAGE_COUNT];        /* 格子区原点（默认 0） */
static int s_grid_y[PAGE_COUNT];
/*
 * 每页可配的格子尺寸与字体（默认全用格子页的通用值 96x54 + 界面字库）。
 *
 * 为什么需要「每页可变」：
 *   通用格子 96px 宽，放「北京市」这种短名没问题；但**学科包名**是
 *   「七年级上册数学（鲁教五四制）」这种长名 —— 塞进 96px 会被裁掉一半
 *   （真机截图里就出现过半截名字）。学科包页因此改成**一列整行**：
 *   一行一个包，名字整行放得下，右边再放一个值。
 *
 * 字体同理：学科包名来自服务端 meta.json，界面字库（界面文案那几百字）里没有，
 * 必须走**阅读字库**（GB2312 全集），否则会显示成方块。
 */
static int s_grid_cell_w[PAGE_COUNT];              /* 0 = 用默认 UI_GRID_CELL_W */
static int s_grid_cell_h[PAGE_COUNT];              /* 0 = 用默认 UI_GRID_CELL_H */
static uint8_t s_grid_row_mode[PAGE_COUNT];        /* 1 = 整行样式（名字左 / 值右） */
static const lv_font_t *s_grid_font[PAGE_COUNT];   /* NULL = 用样式里的默认字体 */

static int ui_grid_cell_w(ui_page_t page)
{
    return (s_grid_cell_w[page] > 0) ? s_grid_cell_w[page] : UI_GRID_CELL_W;
}

static int ui_grid_cell_h(ui_page_t page)
{
    return (s_grid_cell_h[page] > 0) ? s_grid_cell_h[page] : UI_GRID_CELL_H;
}

/** 开始建一个格子页（清空该页的格子状态）。 */
void ui_pages_grid_begin(ui_page_t page, lv_obj_t *parent, int cols, int rows_visible)
{
    /* 格子页自己渲染（高亮 + 滚动），不走列表那套行首标记 */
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
        s_grid_text[page][i][0] = '\0';
    }
}

/** 加一格。返回它的序号（= 短按时的动作索引）。 */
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
    /* 学科包名用阅读字库（界面字库里没有这些字 → 会显示成方块） */
    if (s_grid_font[page] != NULL) {
        lv_obj_set_style_text_font(label, s_grid_font[page], 0);
    }
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_label_set_text(label, (text != NULL) ? text : "");
    if (row_mode) {
        /* 整行：名字占左侧（给右边的值留出位置），单行不折行 */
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
    snprintf(s_grid_text[page][n], UI_ITEM_TEXT_MAX, "%s", (text != NULL) ? text : "");
    /* 项序与列表页共用 —— 页面动作（短按进哪一页）不用改。
       注意 s_items 只有 UI_MAX_ITEMS(12) 格，格子页可以更多
       （城市省列表 34 个）—— 超出的只进格子自己的表，别越界写。 */
    if (n < UI_MAX_ITEMS) {
        snprintf(s_items[page][n].text, UI_ITEM_TEXT_MAX, "%s", (text != NULL) ? text : "");
        s_items[page][n].row = cell;
        /* 格子页自己渲染高亮 —— 必须清掉列表光标用的 label 指针，
           否则 ui_cursor_render() 会往已删除的标签上写字（野指针）。 */
        s_items[page][n].label = NULL;
    }
    s_item_count[page] = (uint8_t)(n + 1);
    return n;
}

/** 改某格的右值（小字，格子底部）。 */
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

/** 改某格的标题（动态列表用，比如城市名）。 */
void ui_pages_grid_set_text(ui_page_t page, int index, const char *text)
{
    if (page < 0 || page >= (int)PAGE_COUNT || index < 0 || index >= UI_GRID_MAX_CELLS) {
        return;
    }
    snprintf(s_grid_text[page][index], UI_ITEM_TEXT_MAX, "%s", (text != NULL) ? text : "");
}

/** 重画格子页：文字 + 当前格高亮 + 滚动。 */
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
            /* 这一格当前没有内容 → 藏掉（否则上一轮的旧文字还留在屏上） */
            lv_obj_add_flag(cell, LV_OBJ_FLAG_HIDDEN);
            if (s_grid_value[page][idx] != NULL) {
                lv_label_set_text(s_grid_value[page][idx], "");
            }
            continue;
        }
        int r = idx / cols;
        int c = idx % cols;
        int vr = r - scroll;                 /* 可见行内的行号 */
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
            lv_label_set_text(label, s_grid_text[page][idx]);
            /* 选中态与**列表页完全一致**：淡绿底 + 深绿字。
               原来这里用深绿底 + 白字 —— 一屏 6~18 个格子，深绿大色块铺满屏幕，
               又丑又压掉了底图。轻量高亮才和整机的浅色调一致。 */
            lv_obj_set_style_text_color(label,
                                        (idx == sel) ? UI_C_ACCENT : UI_C_TEXT, 0);
        }
        lv_obj_set_style_bg_color(cell, (idx == sel) ? UI_C_SELECT : UI_C_CARD, 0);
    }
}

/** 2-D 移动光标。dcol=±1 行内，drow=±1 换行。返回移动后的序号。 */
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

    /* 滚动：光标所在行始终在可见窗口里 */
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

/** 取某格的容器对象（要自己挪位置时用）。 */
lv_obj_t *ui_pages_grid_cell(ui_page_t page, int index)
{
    if (page < 0 || page >= (int)PAGE_COUNT || index < 0 || index >= UI_GRID_MAX_CELLS) {
        return NULL;
    }
    return s_grid_cell[page][index];
}

/** 格子区原点（默认 0,0）—— 页面要给标题/大字留位时用。 */
void ui_pages_grid_set_origin(ui_page_t page, int x, int y)
{
    if (page < 0 || page >= (int)PAGE_COUNT) {
        return;
    }
    s_grid_x[page] = x;
    s_grid_y[page] = y;
    ui_pages_grid_render(page);
}

/*
 * 设置某页的格子几何（宽 / 高）与字体 —— 学科包页用它把 3 列小格子
 * 换成「一列整行」，好让长名字整行放得下。
 * row_mode = 1 时格子是**整行**样式：名字靠左、值靠右（不是格子里的上下两段）。
 */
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

/** 设置格子项数（动态列表用：城市两级项数不同）。 */
void ui_pages_grid_set_count(ui_page_t page, int count)
{
    if (page < 0 || page >= (int)PAGE_COUNT) {
        return;
    }
    if (count < 0) { count = 0; }
    if (count > UI_GRID_MAX_CELLS) { count = UI_GRID_MAX_CELLS; }
    s_item_count[page] = (uint8_t)count;
    /* 项数变少 → 光标可能落在不存在的项上；夹回有效范围 */
    if (count > 0 && (int)s_cursor[page] >= count) {
        s_cursor[page] = (uint8_t)(count - 1);
    }
    /* 滚动行也不能超出新项数能撑出来的范围 */
    int maxrow = (count > 0) ? (count - 1) / (s_grid_cols[page] > 0 ? s_grid_cols[page] : 1) : 0;
    int maxscroll = maxrow - s_grid_rows[page] + 1;
    if (maxscroll < 0) { maxscroll = 0; }
    if (s_grid_scroll[page] > maxscroll) { s_grid_scroll[page] = maxscroll; }
}

/** 该页是不是格子页（0 = 不是）。 */
int ui_pages_grid_cols(ui_page_t page)
{
    if (page < 0 || page >= (int)PAGE_COUNT) {
        return 0;
    }
    return s_grid_cols[page];
}

/** 格子页当前项数。 */
int ui_pages_grid_count(ui_page_t page)
{
    if (page < 0 || page >= (int)PAGE_COUNT) {
        return 0;
    }
    return (int)s_item_count[page];
}

/* ===================== 番茄钟（doc/03 §五 第 8 页） ===================== */

/*
 * 番茄钟状态 —— 枚举与判定规则都在 pomo_state.h（纯 C，可主机侧单测）。
 * 这里只用别名，别再定义第二份。
 */
typedef pomo_st_t pomo_state_t;
#define POMO_IDLE    POMO_ST_IDLE
#define POMO_READY   POMO_ST_READY
#define POMO_RUNNING POMO_ST_RUNNING
#define POMO_PAUSED  POMO_ST_PAUSED
#define POMO_DONE    POMO_ST_DONE

/*
 * 番茄钟页的列表项（产品定 2026-12-08，A2 方案）。
 *
 * 最后一项是「开始」—— 因为短按在列表页里恒为「选中当前项」，
 * 而产品要求「选完时长还要再短按一次才开始」
 * （自定义完也是：回番茄钟页 → 短按开始）。
 * 所以「开始」必须是一个**可见的列表项**，短按的语义才统一。
 */
#define POMO_ITEM_PRESET0 0   /* 15 分钟 */
#define POMO_ITEM_PRESET1 1   /* 25 分钟 */
#define POMO_ITEM_PRESET2 2   /* 45 分钟 */
#define POMO_ITEM_CUSTOM  3   /* 自定义 */
#define POMO_ITEM_START   4   /* 开始 */
#define POMO_ITEM_COUNT   5

static pomo_state_t s_pomo_state = POMO_IDLE;
static uint32_t s_pomo_total_ms = 0;
static uint32_t s_pomo_remain_ms = 0;
static uint32_t s_pomo_last_ms = 0;
static bool s_pomo_tick_ready = false;
static lv_obj_t *s_pomo_time_label = NULL;
static lv_obj_t *s_pomo_sub_label = NULL;

/* 专注时长（分钟）：默认 25，可调，持久化在 TF 卡 /config/settings.json */
static int s_focus_minutes = UI_DATA_FOCUS_DEFAULT;

/* F9-2：音量 / 屏幕亮度档位（持久化在 TF 卡 /config/profile.json） */
static int s_volume_level = UI_DATA_VOLUME_DEFAULT;
static int s_brightness_level = UI_DATA_BRIGHTNESS_DEFAULT;
static bool s_levels_loaded = false;
static lv_obj_t *s_volume_value_label = NULL;
static lv_obj_t *s_brightness_value_label = NULL;

/* F4-1：取景预览（相机页） */
static lv_obj_t *s_camera_img = NULL;      /* 取景画面（lv_img） */
static lv_obj_t *s_camera_tip = NULL;      /* 底部用法提示 */
static lv_obj_t *s_camera_busy = NULL;     /* 「正在识别题目…」状态行 */
static int s_camera_busy_flag = 0;         /* 识别中（禁重复拍照） */
static lv_img_dsc_t s_preview_dsc[2];      /* 两份描述符轮换（避开图片缓存） */
static uint8_t s_preview_desc = 0;         /* 当前用哪一份描述符 */
static uint8_t s_preview_shown = 0;         /* UI 手上的帧下标 */
static bool s_preview_has = false;          /* UI 手上有帧吗 */

/* F4-2：对焦框（叠在取景画面上，实时反映 AF 状态） */
static lv_obj_t *s_af_box = NULL;             /* 对焦框 */
static int s_af_poll_tick = 0;                /* 节流计数（UI tick ≈5ms，20 次 ≈100ms） */
static bool s_af_timeout_shown = false;       /* 超时提示只弹一次 */

/* 对焦框三态的视觉（doc F4-2 ③）：合焦变绿/收紧、对焦中黄色、超时红 */
#define UI_AF_BOX_W_FOCUSING 180
#define UI_AF_BOX_H_FOCUSING 130
#define UI_AF_BOX_W_FOCUSED  120
#define UI_AF_BOX_H_FOCUSED   90
#define UI_AF_COLOR_FOCUSING lv_color_hex(0xEAB308)   /* 黄 */

/* 预览画面在内容区顶端（304×228，TOP_MID）—— 对焦框按它的中心摆。
   不能用 align_to(img)：建页时图片还没有帧（尺寸 0），会把框顶到屏外。 */
#define UI_AF_PREVIEW_CX 160
#define UI_AF_PREVIEW_CY (PREVIEW_H / 2)

/* 首页六宫格（3 列 × 2 行）—— 坐标与图标数组都来自构建期产物 ui_home_icons.h */
static lv_obj_t *s_home_label[UI_HOME_ICON_COUNT];
static lv_obj_t *s_home_sel_frame = NULL;
static lv_obj_t *s_home_sched_title = NULL;   /* 「今天 周X」 */
static lv_obj_t *s_home_sched_body = NULL;    /* 「第N节 科目」 */
static int s_home_sel = 0;
/* 设置页「所在城市」右侧的值标签 */
static lv_obj_t *s_city_value_label = NULL;
/* F9-4：设置页「电池与省电」「关于设备」右侧的值标签 */
static lv_obj_t *s_battery_value_label = NULL;
static int s_battery_pct = -1;   /* 当前电量百分比（-1 = 未知） */

/* ===================== 学科卡片（doc/04 §四） ===================== */

/* 学科包列表最多显示几个。
   原来是 8 —— 正好等于「一屏 8 行」，于是**第 9 个包永远看不见**
   （格子只建 8 个，滚动也滚不到没有格子的第 9 行）。
   现在建满 24 个格子（= TF 卡一层的条目上限 UI_DATA_MAX_FILES），
   一屏仍显示 8 行，剩下的靠上下滚。 */
#define UI_MAX_PACKS   24
#define UI_PACK_ID_MAX 32  /* 学科包 id 长度上限 */

static const card_pack_t *s_cards = NULL;   /* 已载入的卡片集（UI 持有指针） */
static int s_card_index = 0;                /* 当前这张卡（0 起） */
static bool s_card_show_answer = false;     /* 当前是不是背面 */
static lv_obj_t *s_card_label = NULL;       /* 卡片正文标签 */
static lv_obj_t *s_card_pos_label = NULL;   /* 「第 N / M 张」 */
/* F6-1：空状态时菜单项与操作提示必须让位给空状态本身，
   否则「空白卡片区」和「[ 翻面 ] / [ 语音追问这题 ]」在同一屏打架。 */
static lv_obj_t *s_card_menu_rows[2] = { NULL, NULL };
static lv_obj_t *s_card_hint_label = NULL;  /* 「左右键换一张」 */
static lv_obj_t *s_card_empty_label = NULL; /* 空状态文案（居中） */

/* F6-1：翻卡页按「有没有卡片」摆画面（有卡片=卡片+菜单，没卡片=只有空状态） */
static void ui_pages_refresh_card_study(void);

/* 学科包列表（读卡上 /subjects 下的真实目录） */
static char s_pack_ids[UI_MAX_PACKS][UI_PACK_ID_MAX];
static int s_pack_count = 0;
/*
 * 学科包页：**一列整行**（不是 3 列小格子）。
 *
 * 为什么改：学科包名是「七年级上册数学（鲁教五四制）」这种长名，
 * 96px 的小格子放不下（真机截图里名字被裁成半截「年级上册数学（鲁」）。
 * 一行一个包，名字整行放得下，右边再放学习进度。
 */
#define SUBJECT_GRID_COLS 1
#define SUBJECT_GRID_ROWS 8        /* 一屏最多 8 个包（超出可上下滚） */
#define SUBJECT_CELL_W   296        /* 整行宽度（内容区 304 - 边距） */
#define SUBJECT_CELL_H   40         /* 整行高度 */
static lv_obj_t *s_subject_value_labels[UI_MAX_PACKS];   /* 每格的右值标签 */
static lv_obj_t *s_subject_empty_label = NULL;           /* 空状态文案 */

/* OOBE 自动接入进度页（doc/04 §1.2 自动登记） */
static lv_obj_t *s_oobe_state_label = NULL;

/* ===================== 书架与阅读页（doc/07） ===================== */

#define UI_MAX_BOOKS       8    /* 书架最多列出的书 */
#define UI_MAX_CHAPTERS    128  /* 章节索引上限（每章 8 字节索引） */
#define UI_READER_HISTORY  16   /* 往回翻记住的页起点数 */

static char s_book_names[UI_MAX_BOOKS][UI_DATA_MAX_NAME];
static uint32_t s_book_sizes[UI_MAX_BOOKS];
static int s_book_count = 0;
static int s_book_cursor = 0;
static lv_obj_t *s_book_labels[UI_MAX_BOOKS];   /* 左侧：书名（带光标标记） */
static lv_obj_t *s_book_subs[UI_MAX_BOOKS];     /* 右侧：「未读」/ 百分比 */

static char s_reader_path[UI_DATA_MAX_PATH];
static uint32_t s_reader_offset = 0;
static uint32_t s_reader_consumed = 0;
static uint32_t s_reader_size = 0;

/* ===================== 阅读子页状态（菜单 / 目录 / 跳转） =====================
 *
 * 三个子页共用同一套结构：进页重建 → 手势改状态 → 再重建。
 *   PAGE_BOOK_MENU  快捷菜单（目录 / 百分比定位 / 亮度 / 返回书架）
 *   PAGE_BOOK_TOC   章节目录（8 章一页，左右翻页，短按跳章）
 *   PAGE_BOOK_JUMP  百分比定位（左右 ±1%，上下 ±10%，短按确认跳转）
 * 跳转落点一律走 ui_data_percent_to_offset() + UTF-8 首字节对齐（doc/07 §3.4）。
 * ================================================================================== */
#define UI_TOC_PER_PAGE   8     /* 目录页每页章数（doc/07 §4.2 ④） */
#define UI_TOC_TITLE_MAX  32    /* 单个章节标题最长字节 */
#define UI_JUMP_BAR_W     256   /* 跳转页进度条宽（px）—— 与旧版 16 个全角格同宽 */
#define UI_JUMP_BAR_H     12    /* 跳转页进度条高（px） */
#define UI_MENU_ROWS      4     /* 菜单最多 4 项（doc/07 §4.2 ③） */

static int s_book_menu_sel = 0;    /* 菜单光标 */
static int s_book_toc_sel = 0;     /* 目录选中章（全局索引） */
static int s_book_toc_page = 0;    /* 目录当前页 */
static int s_book_jump_pct = 0;    /* 跳转目标百分比 */

/* 菜单项动作码（定义在 ui_pages.h，ui_router 依此跳转） */
static int s_menu_actions[UI_MENU_ROWS];
static int s_menu_count = 0;

/* 章节索引：只存两样 —— 每章在正文里的字节偏移、每章在 .toc 里的行首位置。
 * 章节标题**不常驻内存**：显示哪一页，才把那 8 行按位置读回来
 * （doc/07 §4.2 ④「每页显示 8 章，流式局部读取」）。 */
static uint32_t s_chapter_offsets[UI_MAX_CHAPTERS];
static uint32_t s_chapter_toc_pos[UI_MAX_CHAPTERS];
static int s_chapter_count = 0;
static char s_chapter_title[UI_TOC_TITLE_MAX];   /* 正文状态栏用的当前章节名 */
static int s_chapter_title_idx = -1;
static char s_toc_path[UI_DATA_MAX_PATH];
static uint32_t s_toc_size = 0;

/* .toc 流式读取的缓冲（静态，不占 UI 任务栈） */
static uint8_t s_toc_chunk[256];
static char s_toc_line[96];
static uint8_t s_toc_readbuf[1024];

static char s_toc_titles[UI_TOC_PER_PAGE][UI_TOC_TITLE_MAX];  /* 当前页标题缓存 */
static int s_toc_page_cached = -1;                            /* 标题缓存对应的页号 */
static uint32_t s_reader_history[UI_READER_HISTORY];
static int s_reader_history_count = 0;
static lv_obj_t *s_reader_body = NULL;
static lv_obj_t *s_reader_progress_label = NULL;   /* 阅读进度（内容区左下） */
static lv_obj_t *s_bookshelf_quota_label = NULL;   /* 今日剩多少分（内容区右上） */

/* ===================== 阅读护栏（doc/07 §2.3 / §2.4） ===================== */

static ui_bookmarks_t s_bookmarks;           /* /records/bookmarks.json 的内存形态 */
static bool s_bookmarks_loaded = false;
static ui_book_guard_t s_book_guard;         /* /config/profile.json 的护栏配置 */
static bool s_book_guard_loaded = false;
static uint32_t s_reader_tick_last_ms = 0;   /* 上一次计时的毫秒计数 */
static uint32_t s_reader_session_ms = 0;     /* 本次会话的零头（不足 1 秒的部分） */
static bool s_reader_counting = false;       /* 是否正在计当日阅读时长 */
static lv_obj_t *s_locked_title = NULL;      /* 宵禁 / 上限提示页 */
static lv_obj_t *s_locked_body = NULL;

/* 进度表读写用的缓冲（静态：不占 UI 任务栈） */
static char s_bookmarks_buf[1024];
static char s_bookmarks_bak_buf[1024];
static char s_bookmarks_out[1400];

/* 浮层句柄 */
typedef struct {
    lv_obj_t *root;
    lv_obj_t *label;
} ui_overlay_widgets_t;

static ui_overlay_widgets_t s_overlays[OVERLAY_COUNT];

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

    /* 字号分档 (2026-11-27): 原来四个样式全是 16px 一档, 层级只能靠位置和留白硬凑。
     * 现按 doc/03 §11 与 NOTES-WiFi扫描页排版.md 的目标层级接线:
     *   标题 16 号 / 状态行 12 号 / 列表行 12 号 / 行尾元信息 12 号。
     * 列表行降到 12px 是为了对齐模拟屏: 信号格 4 个 █ 在 16px 下占 64px,
     * 在 12px 下只占 48px, SSID 才有空间不被更早截断。 */
    /* F9-3：主字库的**可写副本** + 城市补充字库的 fallback 链。
     * lv_font_t.fallback 只能设在非 const 对象上 —— 主字库是 const，所以复制一份。
     * 效果: 主字库有的字照旧由主字库渲染（逐像素不变），
     *       主字库没有的城市字才走补充字库。 */
    s_font_title = ui_font_cn_16;
    s_font_title.fallback = &ui_font_city_16;
    /* F4-3：H1 用 20 号。20 号没有配套的城市补充字库 → 挂 16 号那份当
       fallback：标题里万一出现主字库没有的城市字，好歹能显示出来（略小），
       而不是变成方块。 */
    s_font_h1 = ui_font_cn_20;
    s_font_h1.fallback = &ui_font_city_16;
    /* F7-3：正文**优先用阅读字库**（GB2312 全集 6878 字，内置固件）——
       界面字库兜底（它自己还挂着城市补充字库的 fallback 链）。
       阅读字库是**随固件一起编进去的**（src/ui/fonts/ui_font_read_12.c），
       所以这里无条件引用 —— 没有「没生成时改用界面字库」那回事。 */
    s_font_ui12 = ui_font_cn_12;
    s_font_ui12.fallback = &ui_font_city_12;
    s_font_body = ui_font_cn_12;
    s_font_body.fallback = &ui_font_city_12;
    /* 阅读字库：缺字时回退到界面字库（链条 阅读 → 界面 → 城市） */
    s_font_read12 = ui_font_read_12;
    s_font_read12.fallback = &s_font_ui12;
    s_font_hint = ui_font_cn_12;
    s_font_hint.fallback = &ui_font_city_12;
    s_font_status = ui_font_cn_12;
    s_font_status.fallback = &ui_font_city_12;

    lv_style_init(&s_style_title);
    lv_style_set_text_color(&s_style_title, UI_C_TEXT);
    lv_style_set_text_font(&s_style_title, &s_font_title);

    lv_style_init(&s_style_body);
    lv_style_set_text_color(&s_style_body, UI_C_TEXT);
    lv_style_set_text_font(&s_style_body, &s_font_body);

    /* 深底浅字（F1-3 走查发现：提示条与录音浮层是墨蓝底，
     * 用 UI_C_TEXT 当字色会「深底深字」——提示条弹出来了但看不见字。 */
    lv_style_init(&s_style_on_dark);
    lv_style_set_text_color(&s_style_on_dark, UI_C_ON_DARK);
    lv_style_set_text_font(&s_style_on_dark, &s_font_body);

    lv_style_init(&s_style_hint);
    lv_style_set_text_color(&s_style_hint, UI_C_SUBTEXT);
    lv_style_set_text_font(&s_style_hint, &s_font_hint);

    lv_style_init(&s_style_status);
    lv_style_set_text_color(&s_style_status, UI_C_SUBTEXT);
    lv_style_set_text_font(&s_style_status, &s_font_status);

    s_styles_ready = true;
}

/* ===================== 通用构件 ===================== */

static lv_obj_t *ui_make_root(lv_obj_t *parent)
{
    lv_obj_t *root = lv_obj_create(parent);
    /* LVGL 8.x 没有 lv_obj_set_style_all (那是 v9 的 API) —— 等价写法是
     * 先清掉默认样式再挂自己的。 */
    lv_obj_remove_style_all(root);
    lv_obj_add_style(root, &s_style_root, LV_PART_MAIN);
    lv_obj_set_size(root, 320, 480);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    return root;
}

/*
 * 顶栏 = 三格（doc/03 §二 三区骨架）: 左天气 / 中 Wi-Fi / 右电量。
 *
 * 三格对所有页面是**同一份内容**（天气来自服务端, Wi-Fi 与电量来自设备自身）,
 * 所以顶栏不随页面变 —— 页面自己的信息（今日剩多少分 / 读到哪了）画在内容区。
 *
 * 坐标按模拟屏 statusBar() 对齐: 左 x=4 / 中 x=150 / 右右对齐(右缘距边 4px)。
 */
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

    /* 左格：天气（doc/03 §10.1 三态文案，超宽省略号收尾） */
    w->status_label = lv_label_create(bar);
    /* F1-2 加固：LVGL 建出来的标签默认文本是 "Text"（lv_label_init 里写死的）。
     * 建完立刻置空 —— 万一这一格在第一次 ui_status_write() 之前被看见，
     * 露出来的也是空字符串而不是英文占位符。 */
    lv_label_set_text(w->status_label, "");
    lv_obj_add_style(w->status_label, &s_style_status, 0);
    lv_obj_set_width(w->status_label, 144);
    lv_label_set_long_mode(w->status_label, LV_LABEL_LONG_DOT);
    lv_obj_align(w->status_label, LV_ALIGN_LEFT_MID, 4, 0);

    /* 中格：Wi-Fi 状态（未连接 / 搜索中 / 连接中 / 已连 SSID） */
    w->status_mid_label = lv_label_create(bar);
    lv_label_set_text(w->status_mid_label, "");
    lv_obj_add_style(w->status_mid_label, &s_style_status, 0);
    lv_obj_set_width(w->status_mid_label, 160);
    lv_label_set_long_mode(w->status_mid_label, LV_LABEL_LONG_DOT);
    lv_obj_align(w->status_mid_label, LV_ALIGN_LEFT_MID, 150, 0);

    /* 右格：电量百分比（低于 15% 转告警色，同模拟屏） */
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

/* 改底栏提示文案（ui_make_hint 建出来的 bar 里只有一个 label）。 */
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
    lv_obj_set_style_pad_all(bar, 4, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *label = lv_label_create(bar);
    lv_label_set_text(label, text);
    lv_obj_add_style(label, &s_style_hint, 0);
    /* X-1 全局规则：底栏操作说明一律居中。
     * 做法是把 label 宽度撑满底栏内容区（320 - 2x pad = 312），
     * 再用 LV_TEXT_ALIGN_CENTER 让文字在框内居中 ——
     * 只把 label 对齐到 MID 而不改文字对齐，文字仍旧贴左，等于没改。 */
    lv_obj_set_width(label, 312);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(label, LV_ALIGN_LEFT_MID, 0, 0);
    return bar;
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

/* X-1 全局规则：操作说明类文字一律居中。
 * ui_make_label() 建出来的标签默认宽 280px、文字左对齐，
 * 即便把标签本身对齐到 *_MID，文字仍然贴在框左边 ——
 * 所以凡是「说明 / 提示 / 操作指引」类的标签都要额外调用它，
 * 把文字在框内居中（框本身仍靠 *_MID 定位）。
 * 纯数据（进度、百分比、列表项）不调用。 */
static void ui_center_label(lv_obj_t *label)
{
    if (label == NULL) {
        return;
    }
    /* 内容区宽 320 - 2×UI_PAD(8) = 304 —— 把标签撑满内容区，
     * 文字居中后正好落在屏幕中线（只改文字对齐而不改宽度，
     * 文字会在 280px 的框里居中，比屏幕中线偏左 8px）。 */
    lv_obj_set_width(label, 304);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
}

/* 页面大标题：一律**文字居中**（X-3 · 2026-12-07）。
 *
 * 踩过的坑（X-1 只管了底栏操作说明，标题这一类漏了）：
 * ui_make_label() 建出来的标签默认宽 280px、文字**左对齐** ——
 * 只写 lv_obj_align(title, LV_ALIGN_TOP_MID) 的话，**框居中而字仍贴左**，
 * 视觉上标题还是靠左（首页「解题步骤」「学科包」「固件升级」… 全是这样）。
 *
 * 正解：框撑满内容区（304px）+ LV_TEXT_ALIGN_CENTER ——
 * 文字中心正好落在屏幕中线 160，与对象是 TOP_LEFT 还是 TOP_MID 无关。
 * （城市选择页与 Wi-Fi 列表页早先手工设过同样的对齐，这块把它们也统一收进来。） */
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

/**
 * 阅读字库（GB2312 全集）—— 给别的 UI 模块渲染**模型生成的文本**用。
 *
 * 为什么外部模块要这个：模型回答里有 ① ² √ ∠ 这类符号，
 * 界面字库（界面文案那几百字）里没有 → 用界面字库会显示成方块。
 * 解题步骤页、卡片页、对话页都用它。
 */
const lv_font_t *ui_pages_read_font(void)
{
    return &s_font_read12;
}


/**
 * 建一个正文 / 标题标签（样式与页面内一致）。
 *
 * 供 src/ui/ui_ota_page.cpp 用 —— 它要自己持有这个标签并定时刷新它的文字。
 */
lv_obj_t *ui_pages_make_label(lv_obj_t *parent, const char *text, bool title)
{
    return ui_make_label(parent, text, title);
}

/* 列表项: 文案 + 右侧副文案, 返回可点击的整行对象 */
/*
 * 列表项：左侧主文本 + 右侧副文本（如「未读」）。
 *
 * out_main = 左侧书名标签；out_sub = 右侧副标签。
 * 两个都要拿到的页面（书架页）用这个；只要副标签的页面用下面的 ex。
 */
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

    /* 登记为可选行（光标用）：行首的 "> " / "  " 标记在渲染时按光标位置重写 */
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

/* 0. 首次开机引导 (PAGE_OOBE)
 *
 * 首屏 = **品牌区**（设计稿整屏底图，见 src/ui/wifi_bg.c）+ 下方两个选项：
 *   - 「连接 Wi-Fi 网络」→ PAGE_WIFI_SCAN
 *
 * 品牌区按设计稿原样呈现（不重画标题、不改文案），这一层只负责交互。
 * 接入进度由 `ui_pages_set_pair_state()` 刷新，UI 不自己计时、不发网络请求。
 */

/* 首屏品牌区底图：设计稿整屏 320x480，按 LVGL 原生 16 位色内存布局存放。
 * LVGL 的 lv_img_dsc_t 要求 header.cf = LV_IMG_CF_TRUE_COLOR、data_size = w*h*2。 */
static lv_img_dsc_t s_oobe_bg_dsc;

static void ui_oobe_bg_init(void)
{
    s_oobe_bg_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
    s_oobe_bg_dsc.header.w = UI_WIFI_BG_WIDTH;
    s_oobe_bg_dsc.header.h = UI_WIFI_BG_HEIGHT;
    s_oobe_bg_dsc.data_size = UI_WIFI_BG_PIXELS * 2;
    /* 数组是 const uint16_t；这里按字节视图交给 LVGL（两种 const 声明都能编译）。 */
    s_oobe_bg_dsc.data = (uint8_t *)(uintptr_t)ui_wifi_bg;
}

/* ===================== 通用背景图（全 App 共用一份） =====================
 *
 * unibg.png 是所有页面的通用底图（abbot/ui/unibg.png → 构建期 RGB565 静态数组，
 * 见 tools/gen_home_assets.py）。一份数组全局共用 —— flash 只占一份。
 * 例外：开机品牌页（PAGE_OOBE，自带整屏品牌图）与虚拟键盘页（PAGE_KEYBOARD）不铺这张。
 * F3-1：Wi-Fi 搜索列表页（PAGE_WIFI_SCAN）原先也没铺 —— 白底，与其它页不一致，
 * 现在补上通用底图（与其它页一致）。
 */
static lv_img_dsc_t s_unibg_dsc;

static void ui_unibg_bg_init(void)
{
    s_unibg_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
    s_unibg_dsc.header.w = UI_UNIBG_WIDTH;
    s_unibg_dsc.header.h = UI_UNIBG_HEIGHT;
    s_unibg_dsc.data_size = UI_UNIBG_PIXELS * 2;
    s_unibg_dsc.data = (uint8_t *)(uintptr_t)ui_unibg;
}

/** 铺通用底图，并让状态条 / 内容层 / 提示条透明 —— 壁纸从整屏透上来。 */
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

    /* 品牌区 = 设计稿整屏底图 (320x480), 作为 img 部件铺满整页并压到最底层。
     * 走 lv_img_set_src + 变量图源 (LV_IMG_CF_TRUE_COLOR) ——
     * LVGL 会按屏幕自身的 lv_color_t 布局读像素, 颜色与 UI 其它元素一致。 */
    lv_obj_t *bg = lv_img_create(root);
    lv_img_set_src(bg, &s_oobe_bg_dsc);
    lv_obj_set_pos(bg, 0, 0);
    lv_obj_move_to_index(bg, 0);

    /* 状态条 / 内容层 / 提示条都让位给品牌区 (透明, 底图透出来)。 */
    lv_obj_set_style_bg_opa(s_pages[PAGE_OOBE].status, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(s_pages[PAGE_OOBE].hint, LV_OPA_TRANSP, 0);

    /* F1-2：OOBE 是整屏品牌页 —— **整条顶栏不画**（不是画三个占位）。
     * 顶栏三格是 lv_label_create 建的，LVGL 默认文本就是 "Text"；
     * 而状态刷新（ui_pages_set_status）对 PAGE_OOBE 明确 continue 跳过
     * （品牌图整屏、顶栏让位），所以没人给这三格写过字 → 顶部露出三个 "Text"。
     * 这里直接把顶栏整个藏掉（保留对象，不删，后续要用可再放开）。 */
    lv_obj_add_flag(s_pages[PAGE_OOBE].status, LV_OBJ_FLAG_HIDDEN);

    /* 状态行：等待连接网络 → 连接中… → 已联网
     * （字库里没有 ● / ✓，用字库已有的 · 代替）
     * 位置：设计稿整屏底图里「CHOOSE A WIFI NETWORK」之下是空白带，
     * 状态行与选项都落在这条带里并整体居中 —— 不压设计稿文案，也不贴左边。 */
    s_oobe_state_label = ui_make_label(content, "等待连接网络", false);
    lv_obj_set_width(s_oobe_state_label, 320);
    lv_obj_set_style_text_align(s_oobe_state_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_oobe_state_label, 0, 312);

    lv_obj_t *item1 = ui_make_list_item(content, "> [ 连接 Wi-Fi 网络 ]", NULL);
    lv_obj_set_size(item1, 320, 34);
    lv_obj_set_pos(item1, 0, 352);
    /* 行内标签宽 316（320 − 2×pad）→ 文字在行内居中，整行视觉居中 */
    lv_obj_t *item1_label = lv_obj_get_child(item1, 0);
    if (item1_label) {
        lv_obj_set_width(item1_label, 316);
        lv_obj_set_style_text_align(item1_label, LV_TEXT_ALIGN_CENTER, 0);
    }
}

/** 按接入状态刷新 OOBE 状态行（文案温和，不出现任何技术术语）。 */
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

/* 1. 主仪表盘 (PAGE_HOME)
 *
 * 天气是**真实数据**：由 src/ui/ui_router.cpp 在收到服务端心跳应答后写入
 * （doc/05 §5.2 的 weather{temp,text}），显示在顶栏左格。
 * 温度未知时左格显示占位符 `--°`，不显示假数据、不写失败文案。
 */
/* ===================== 首页：六宫格 + 当天课表 =====================
 *
 * 页面坐标（y=0 是屏幕顶）:
 *   课表块  标题 y=32 (16px) / 正文 y=56 (12px) —— 当天没课就整块不显示
 *   宫格    图标 96x96, 列 x=8/112/216, 行 y=160/286
 *           名称紧贴图标下方 UI_HOME_LABEL_GAP, 12px 居中
 *
 * 图标是构建期就把壁纸像素合成好的不透明图（tools/gen_home_assets.py）——
 * 运行时按普通图片贴上去, 不依赖 16bit 下的真彩 alpha 解码。
 * 天气不在这一层 —— 它在顶部状态栏左格（doc/03 §10.1）。
 */
#define HOME_GRID_COLS 3
#define HOME_GRID_ROWS 2

static const char *s_home_item_names[UI_HOME_ICON_COUNT] = {
    "拍题导学", "语音提问", "学科卡片", "电子书架", "专注番茄", "系统设置"
};

static lv_img_dsc_t s_home_icon_dsc[UI_HOME_ICON_COUNT];

static void ui_home_icons_init(void)
{
    static const uint16_t *data[UI_HOME_ICON_COUNT] = {
        ui_home_icon_0, ui_home_icon_1, ui_home_icon_2,
        ui_home_icon_3, ui_home_icon_4, ui_home_icon_5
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

/** 格子左上角（页面坐标）。 */
static void ui_home_grid_pos(int idx, lv_coord_t *x, lv_coord_t *y)
{
    static const lv_coord_t col_x[HOME_GRID_COLS] = {
        UI_HOME_COL_X0, UI_HOME_COL_X1, UI_HOME_COL_X2
    };
    static const lv_coord_t row_y[HOME_GRID_ROWS] = {
        UI_HOME_ROW_Y0, UI_HOME_ROW_Y1
    };
    *x = col_x[idx % HOME_GRID_COLS];
    *y = row_y[idx / HOME_GRID_COLS];
}

/** 选中态：图标外 2px 主色描边, 名称跟着变色。 */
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

/** 首页光标：左右换列、上下换行。返回移动后的索引。 */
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
    ui_home_render();
    return s_home_sel;
}

/** 首页当前选中的格子（0..5）。 */
int ui_pages_home_index(void)
{
    return s_home_sel;
}

/** 首页光标复位（进页时调用）。 */
void ui_pages_home_reset(void)
{
    s_home_sel = 0;
    ui_home_render();
}

static void ui_build_home(lv_obj_t *content)
{
    lv_obj_t *root = lv_obj_get_parent(content);

    /* 这一层放首页自己的东西（课表块 + 宫格），按页面坐标摆:
     * 墙纸已经铺在 root 底层, 这一层全是透明底, 只画字和图。 */
    lv_obj_t *layer = lv_obj_create(root);
    lv_obj_remove_style_all(layer);
    lv_obj_set_size(layer, 320, 480);
    lv_obj_set_pos(layer, 0, 0);
    lv_obj_set_style_bg_opa(layer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(layer, 0, 0);
    lv_obj_set_style_pad_all(layer, 0, 0);
    lv_obj_clear_flag(layer, LV_OBJ_FLAG_SCROLLABLE);

    /* ---- 当天课表（只有展示；没课就不占位） ---- */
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

    /* ---- 六个功能格子 ---- */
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

    /* 选中框压在图标上面（最后建 → 画在最上层） */
    s_home_sel_frame = lv_obj_create(layer);
    lv_obj_remove_style_all(s_home_sel_frame);
    lv_obj_set_size(s_home_sel_frame, UI_HOME_ICON_W + 4, UI_HOME_ICON_H + 4);
    lv_obj_set_style_bg_opa(s_home_sel_frame, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_home_sel_frame, 2, 0);
    /* X-2：选中外框改灰（原墨绿太扎眼）—— 文字仍随选中变绿 */
    lv_obj_set_style_border_color(s_home_sel_frame, UI_C_SUBTEXT, 0);
    lv_obj_set_style_radius(s_home_sel_frame, 12, 0);
    lv_obj_set_style_pad_all(s_home_sel_frame, 0, 0);
    lv_obj_clear_flag(s_home_sel_frame, LV_OBJ_FLAG_SCROLLABLE);

    ui_home_render();
}

/* 2. 拍题取景 (PAGE_CAMERA) */
static void ui_build_camera(lv_obj_t *content)
{
    /* F4-1：取景画面 = 预览帧（304×228 RGB565）。
       两份描述符轮着换 —— 免得 LVGL 的图片缓存按同一个 src 指针命中旧图。 */
    int i;
    for (i = 0; i < 2; i++) {
        s_preview_dsc[i].header.cf = LV_IMG_CF_TRUE_COLOR;
        s_preview_dsc[i].header.w = PREVIEW_W;
        s_preview_dsc[i].header.h = PREVIEW_H;
        s_preview_dsc[i].data = NULL;
        s_preview_dsc[i].data_size = PREVIEW_BYTES;
    }
    lv_obj_t *img = lv_img_create(content);
    lv_img_set_src(img, &s_preview_dsc[0]);
    lv_obj_set_style_border_width(img, 2, 0);
    lv_obj_set_style_border_color(img, UI_C_ACCENT, 0);
    lv_obj_align(img, LV_ALIGN_TOP_MID, 0, 0);
    s_camera_img = img;

    /* F4-2：对焦框（初始隐藏，等 AF 状态） */
    lv_obj_t *box = lv_obj_create(content);
    lv_obj_set_size(box, UI_AF_BOX_W_FOCUSING, UI_AF_BOX_H_FOCUSING);
    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(box, 3, 0);
    lv_obj_set_style_border_color(box, UI_AF_COLOR_FOCUSING, 0);
    lv_obj_set_pos(box, UI_AF_PREVIEW_CX - UI_AF_BOX_W_FOCUSING / 2,
                  UI_AF_PREVIEW_CY - UI_AF_BOX_H_FOCUSING / 2);
    lv_obj_add_flag(box, LV_OBJ_FLAG_HIDDEN);
    s_af_box = box;


    lv_obj_t *tip = ui_make_label(content, "把题目放进取景框，保持平稳", false);
    ui_center_label(tip);   /* X-1：底部用法提示居中 */
    lv_obj_align(tip, LV_ALIGN_BOTTOM_MID, 0, -8);
    s_camera_tip = tip;

    /* 识别中状态（2026-12-09）：按了拍照之后屏幕上**必须**有反馈。
       原来只有一条 2 秒的底部提示条，等它消失后画面就和没按过一样 ——
       用户只看到「按了没反应」。这里给一个**常驻**的状态行：
       「正在识别题目…」，识别完成跳结果页时自然被换掉。 */
    lv_obj_t *busy = ui_make_label(content, "正在识别题目…", false);
    ui_center_label(busy);
    lv_obj_align(busy, LV_ALIGN_BOTTOM_MID, 0, -8);
    lv_obj_set_style_text_color(busy, UI_C_ACCENT, 0);
    lv_obj_add_flag(busy, LV_OBJ_FLAG_HIDDEN);
    s_camera_busy = busy;
}

/* 拍照后的状态切换：busy=1 → 显示「正在识别题目…」并盖住用法提示。 */
void ui_pages_camera_set_busy(int busy)
{
    if (s_camera_busy != NULL) {
        if (busy) {
            lv_obj_clear_flag(s_camera_busy, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_camera_busy, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_camera_tip != NULL) {
        if (busy) {
            lv_obj_add_flag(s_camera_tip, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_clear_flag(s_camera_tip, LV_OBJ_FLAG_HIDDEN);
        }
    }
    s_camera_busy_flag = (busy != 0);
}

int ui_pages_camera_is_busy(void)
{
    return s_camera_busy_flag;
}

/* ---------- 取景预览（F4-1） ---------- */

/** 把 AF 状态画到对焦框上（doc F4-2 ③）。 */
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
        /* 合焦：框收紧 + 变绿 */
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
    /* 尺寸变了要重新摆（按预览画面中心） */
    lv_obj_set_size(s_af_box, w, h);
    lv_obj_set_pos(s_af_box, UI_AF_PREVIEW_CX - w / 2, UI_AF_PREVIEW_CY - h / 2);
    lv_obj_clear_flag(s_af_box, LV_OBJ_FLAG_HIDDEN);
}

/** 进拍题页：打开取景预览（相机任务开始取帧）+ 触发一次对焦。 */
void ui_pages_camera_enter(void)
{
    /* 进页 → 清掉上一次遗留的「识别中」（上次的结果已经出来了） */
    ui_pages_camera_set_busy(0);
    s_preview_has = false;
    s_af_poll_tick = 0;
    s_af_timeout_shown = false;
    preview_pool_set_active(true);
    /* F4-2：触发一次对焦（**非阻塞**，L-3）—— UI 随后轮询状态画对焦框。 */
    hal_camera_af_start();
}

/** 出拍题页：关掉预览（不再取帧，不耗电），并把手上的帧还回池子。 */
void ui_pages_camera_leave(void)
{
    preview_pool_set_active(false);
    if (s_preview_has) {
        preview_pool_release(s_preview_shown);
        s_preview_has = false;
    }
}

/** 每帧轮询：有新帧就换上（并把上一帧还给相机）。 */
void ui_pages_camera_tick(void)
{
    uint8_t idx = 0;
    if (!preview_pool_take(&idx)) {
        return;
    }
    uint8_t *px = preview_pool_pixels(idx);
    if (px == NULL) {
        preview_pool_release(idx);
        return;
    }
    /* 换一份描述符（src 指针变了，图片缓存不会命中旧图） */
    s_preview_desc = (uint8_t)((s_preview_desc + 1) % 2);
    s_preview_dsc[s_preview_desc].data = px;
    if (s_camera_img != NULL) {
        lv_img_set_src(s_camera_img, &s_preview_dsc[s_preview_desc]);
    }
    /* 上一帧还给相机（相机才能覆盖它） */
    if (s_preview_has) {
        preview_pool_release(s_preview_shown);
    }
    s_preview_shown = idx;
    s_preview_has = true;
}

/** AF 状态轮询：每 20 次 tick 查一次（≈100ms）。 */
void ui_pages_camera_af_tick(void)
{
    s_af_poll_tick++;
    if (s_af_poll_tick < 20) {
        if (s_af_poll_tick != 1) {
            return;   /* 第一次立刻查一次（进页就能看到状态），之后每 20 次查一次 */
        }
    } else {
        s_af_poll_tick = 0;
    }
    ui_af_apply_state(hal_camera_af_state());
}
/* 3. 解析结果 (PAGE_SOLVE_RESULT) */
static void ui_build_solve_result(lv_obj_t *content)
{
    lv_obj_t *title = ui_make_title(content, "解题步骤");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

    /*
     * F4-3：正文从「一个大 label 塞整段文本」改成**逐块建标签**。
     * 一块 = Markdown 的一行（标题 / 列表项 / 正文 / 空行）。
     * 建 13 个标签常驻（= 一屏行数），每次渲染复用它们。
     */
    int i;
    for (i = 0; i < UI_SOLVE_LINES; i++) {
        lv_obj_t *lb = lv_label_create(content);
        lv_label_set_text(lb, "");       /* LVGL 标签默认文本是 "Text"，必须先写空串 */
        lv_obj_add_style(lb, &s_style_body, 0);
        /* 正文走**阅读字库**（与翻卡页、电子书同一套）：
           这一页装的是模型生成的数学讲解，里面有 ① ² √ ∠ 等符号，
           界面字库（界面文案那几百字）里没有 → 用界面字库会显示成方块。
           阅读字库自带 fallback（s_font_ui12），字库没有的字回落界面字库。 */
        ui_use_reading_font(lb);
        lv_obj_set_width(lb, UI_SOLVE_BODY_W);
        lv_label_set_long_mode(lb, LV_LABEL_LONG_WRAP);
        lv_obj_add_flag(lb, LV_OBJ_FLAG_HIDDEN);
        s_solve_labels[i] = lb;
    }

    /*
     * 语音状态行（F4-4）：位置在**底部菜单上方**。
     * 默认不显示 —— 建完立刻写空串（LVGL 标签默认文本是 "Text"，
     * 不写就会把占位符露到屏幕上）。
     */
    lv_obj_t *voice = ui_make_label(content, "", false);
    lv_obj_align(voice, LV_ALIGN_BOTTOM_LEFT, 0, UI_SOLVE_VOICE_Y);
    /* 语音状态行装的是**模型生成的讲解文本**，同样可能带数学符号 → 阅读字库。 */
    ui_use_reading_font(voice);
    s_solve_voice = voice;

    lv_obj_t *q = ui_make_label(content, "还有哪里没想明白？", false);
    lv_obj_align(q, LV_ALIGN_BOTTOM_LEFT, 0, UI_SOLVE_QUESTION_Y);
    /* 追问行装的是**模型的 feynman_question**（模型生成的文本）→ 阅读字库。 */
    ui_use_reading_font(q);
    s_solve_question = q;

    lv_obj_t *menu = ui_make_list_item(content, "> [ 口述你的思路 ]", NULL);
    lv_obj_align(menu, LV_ALIGN_BOTTOM_LEFT, 0, 0);

    /* 默认正文（还没收到 AI 回答时的占位）—— 走同一套 Markdown 渲染。 */
    ui_solve_set_body("1. 先圈出已知条件\n2. 找出它们之间的联系\n3. 一步一步往下推\n4. 回头检查每一步");
}

/* 4. 学科卡片包列表 (PAGE_SUBJECT_LIST)
 *
 * 内容由 `ui_pages_refresh_subject_list()` 从 TF 卡的 /subjects 重建
 * （这里只放标题占位）—— 列表显示的是**真实已下载**的学科包，不是写死的假数据。
 */
static void ui_build_subject_list(lv_obj_t *content)
{
    lv_obj_t *title = ui_make_title(content, "学科包");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

    /* 一列整行：名字整行放得下（长名字不再被裁），右边放学习进度。
       字体用阅读字库 —— 学科包名来自服务端，界面字库里没有这些字。 */
    ui_pages_grid_begin(PAGE_SUBJECT_LIST, content, SUBJECT_GRID_COLS, SUBJECT_GRID_ROWS);
    ui_pages_grid_set_layout(PAGE_SUBJECT_LIST, SUBJECT_CELL_W, SUBJECT_CELL_H,
                             &s_font_read12, 1);
    int i;
    for (i = 0; i < UI_MAX_PACKS; i++) {
        lv_obj_t *val = NULL;
        ui_pages_grid_add(PAGE_SUBJECT_LIST, "", &val);
        s_subject_value_labels[i] = val;
    }
    /* 标题占住上面一行，格子往下挪 */
    ui_pages_grid_set_origin(PAGE_SUBJECT_LIST, 0, 44);

    s_subject_empty_label = ui_make_label(content, "还没有下载学科包", false);
    ui_center_label(s_subject_empty_label);
    lv_obj_align(s_subject_empty_label, LV_ALIGN_CENTER, 0, 0);
}

/* 5. 翻卡学习 (PAGE_CARD_STUDY)
 *
 * 正面是题干，短按翻面看答案，长按退出（doc/03 §四 手势表）。
 * 左右键在卡片之间翻。
 */
static void ui_build_card_study(lv_obj_t *content)
{
    lv_obj_t *card = ui_make_card(content);
    lv_obj_set_size(card, 280, 260);
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 0);
    /* 卡片**可滚动** —— 题干长的卡片（理化题动辄一两百字）装不下 260px，
       不滚动的话下半截永远看不见（用户反馈「学科包显示不全」）。 */
    lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *label = ui_make_label(card, "", false);
    /* 宽度必须是**卡片内容区**宽度（280 - 2×pad4 = 272），
       原来用 ui_make_label 的默认 280 —— 文字框比卡片内容区宽 8px，
       每行右边那一个字被卡片圆角裁掉（"直线" 的"线"字只剩一半）。 */
    lv_obj_set_width(label, 272);
    lv_obj_align(label, LV_ALIGN_TOP_LEFT, 0, 0);
    /* 卡片正文走**阅读字库**（GB2312 全集 + 界面字库兜底）：
       学科卡片里有 ∠ △ ① ² 这类符号，界面字库（界面文案那几百字）里没有 ——
       用界面字库会把它们显示成方块。 */
    lv_obj_set_style_text_font(label, &s_font_read12, 0);
    s_card_label = label;

    /* F6-1：空状态文案单独一个标签，摆在卡片正中。
       注意 9.3.1 的坑：标签对象居中 ≠ 文字居中 —— 必须同时给宽度 + LV_TEXT_ALIGN_CENTER。 */
    lv_obj_t *empty = ui_make_label(card, "还没有打开学科包", false);
    lv_obj_set_width(empty, 240);
    lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(empty, LV_ALIGN_CENTER, 0, 0);
    s_card_empty_label = empty;

    /* 「第 N / M 张」放在**卡片内右下角** ——
       原来它挂在 content 的右上角，和卡片里的题干文字同在一条横线上，会撞一起。
       它挂在 **content**（不是 card）：card 现在可滚动，挂在 card 里会跟着题干一起滚走。 */
    lv_obj_t *pos = ui_make_label(content, "", false);
    /* 同样按 9.3.1 的坑：标签默认宽 280 文字左对齐，
       直接 BOTTOM_RIGHT 对齐的话文字还是贴在框左边 —— 得给窄宽 + 右对齐。 */
    lv_obj_set_width(pos, 120);
    lv_obj_set_style_text_align(pos, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align_to(pos, card, LV_ALIGN_BOTTOM_RIGHT, -6, -6);
    s_card_pos_label = pos;

    /* 菜单只有两项是**可确认**的（doc/03 §四）：翻面 / 语音追问。
     * 第三行是操作提示（左右键翻卡），用普通标签 —— 不是可选行。 */
    static const char *items[] = {
        "> [ 翻面 ]",
        "  [ 语音追问这题 ]",
    };
    int i;
    for (i = 0; i < 2; i++) {
        lv_obj_t *row = ui_make_list_item(content, items[i], NULL);
        lv_obj_align(row, LV_ALIGN_BOTTOM_LEFT, 0, -70 + i * 26);
        s_card_menu_rows[i] = row;
    }
    lv_obj_t *hint = ui_make_label(content, "左右键换一张", false);
    ui_center_label(hint);   /* X-1：底部操作说明居中 */
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -18);
    s_card_hint_label = hint;

    /* F6-1：建页时先按「有没有卡片」摆一次 —— 没有卡片就只显示空状态。 */
    ui_pages_refresh_card_study();
}

/* 6. 番茄专注时钟 (PAGE_POMODORO) */
static void ui_build_pomodoro(lv_obj_t *content)
{
    /*
     * 大倒计时（产品定 2026-12-08）：这是番茄钟页的**主角**。
     * 20px 是固件字库最大的一档（模拟屏用 44px 强调态，固件做不了那么大）。
     * 居中放在上部，下方留给出状态行与时长列表。
     */
    lv_obj_t *time = ui_make_title(content, "25:00");
    lv_obj_set_style_text_font(time, &ui_font_cn_20, 0);
    /* 大倒计时在**上部**（产品定 2026-12-08：倒计时是这页的主角）。 */
    lv_obj_align(time, LV_ALIGN_TOP_MID, 0, 24);
    s_pomo_time_label = time;

    lv_obj_t *sub = ui_make_label(content, "准备开始", false);
    /* 状态行跟大倒计时一样居中（§X-1：底部区域文字居中，这里是内容区居中） */
    ui_center_label(sub);
    lv_obj_align(sub, LV_ALIGN_TOP_MID, 0, 62);
    s_pomo_sub_label = sub;

    /*
     * 时长列表（产品定 2026-12-08，A2 方案）：
     * 番茄钟页**有光标**了 —— 15 / 25 / 45 / 自定义 四行，上下选、短按确认。
     *
     * 为什么是列表而不是「左右键调时长」：
     *   旧交互（左右 ±5 分钟）没法表达「我想用 33 分钟」—— 自定义只能进键盘。
     *   列表能同时容纳「预设」与「自定义」两种入口，交互统一。
     *
     * 行高 34px（与其它列表页一致），从 y=40 往下排。
     */
    /* 时长格子：3 列（15 / 25 / 45 / 自定义 / 开始 = 3×2）。
       上方留给大倒计时（y=24 起）+ 状态行（y=62），格子摆在下面。 */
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
            /*
             * 「自定义」下面标出范围。
             *
             * 为什么必须标：时长范围是 5~60 分钟（pomo_state.h），
             * 输了 1 分钟会被**静默**夹成 5 —— 用户看着自己选的值变成了 5，
             * 只会以为设备算错了。先让人看见范围，再谈输多少。
             */
            lv_obj_t *range = NULL;
            ui_pages_grid_add(PAGE_POMODORO, items[i], &range);
            if (range != NULL) {
                lv_label_set_text(range, "5~60");
            }
        } else {
            ui_pages_grid_add(PAGE_POMODORO, items[i], NULL);
        }
    }
    /* 格子整体下移，给大倒计时留位 */
    ui_pages_grid_set_origin(PAGE_POMODORO, 0, 110);

    lv_obj_t *note = ui_make_label(content, "到点会响一声提示音", false);
    ui_center_label(note);   /* X-1：底部区域文字居中 */
    lv_obj_align(note, LV_ALIGN_BOTTOM_MID, 0, 0);
}

/* F9-2：音量 / 屏幕亮度（定义在文件后面的「音量 / 屏幕亮度」段） */
static void ui_levels_load(void);
static void ui_levels_refresh_labels(void);

/* 8. 系统设置 (PAGE_SETTINGS)
 *
 * 「所在城市」是真入口：短按进入候选城市列表，选中后落盘 TF 卡并随心跳上报
 * （doc/05 §5.2）。右侧显示当前城市名（还没设置过时显示「未设置」）。
 */
static void ui_build_settings(lv_obj_t *content)
{
    /* 3 列格子（8 项 = 3×3）：一屏看全，不用上下翻页。
       项序与旧列表**完全一致** —— 短按进哪一页的映射一行都不用改。 */
    ui_pages_grid_begin(PAGE_SETTINGS, content, 3, 3);
    lv_obj_t *val = NULL;
    ui_pages_grid_add(PAGE_SETTINGS, "无线网络", NULL);
    ui_pages_grid_add(PAGE_SETTINGS, "音量", &val);
    s_volume_value_label = val;
    ui_pages_grid_add(PAGE_SETTINGS, "屏幕亮度", &val);
    s_brightness_value_label = val;
    ui_pages_grid_add(PAGE_SETTINGS, "固件升级", NULL);
    /* 「电池与省电」**删掉了**（2026-12-11）：
       它右边只显示电量百分比 —— 与顶栏右上角**完全重复**；
       而省电策略（60 秒降亮度 / 180 秒息屏）是**硬编码**的，界面上根本调不了。
       一个调不了、还重复的格子，纯占位置。
       「关于设备」改成真页面「设备信息」（设备编号 + 固件版本 + 机型）——
       报障要报设备编号，而它在原来的界面上**根本看不到**。 */
    ui_pages_grid_add(PAGE_SETTINGS, "设备信息", NULL);
    ui_pages_grid_add(PAGE_SETTINGS, "所在城市", &val);
    s_city_value_label = val;
    ui_pages_grid_add(PAGE_SETTINGS, "关机", NULL);

    /* 读回保存的档位（首次进设置页才读卡；读完立刻生效） */
    ui_levels_load();
    if (s_city_value_label != NULL) {
        lv_label_set_text(s_city_value_label, "未设置");
    }
}

/* 设置页的「调档模式」
 *
 * 格子化之后左右键要留给「行内移动」，所以 F9-2 的「左右调音量/亮度」
 * 改成：短按进入该格的调档模式 → 上下键调档 → 短按完成。
 */
static int s_settings_adjust = 0;   /* 0=无 1=音量 2=屏幕亮度 */

/** 进入/退出调档模式（mode=0 退出）。 */
void ui_pages_settings_adjust_mode(int mode)
{
    s_settings_adjust = mode;
    if (s_pages[PAGE_SETTINGS].hint != NULL) {
        lv_label_set_text(s_pages[PAGE_SETTINGS].hint,
                          (mode == 1) ? "上下调节音量 | 短按完成"
                          : (mode == 2) ? "上下调节屏幕亮度 | 短按完成"
                          : "上下换行 | 左右移动 | 短按确定 | 长按退出");
    }
    ui_pages_grid_render(PAGE_SETTINGS);
}

/** 当前是否处于调档模式（0 = 否）。 */
int ui_pages_settings_adjust_active(void)
{
    return s_settings_adjust;
}

/** 调档模式下按上下：调一档。 */
void ui_pages_settings_adjust(int delta)
{
    if (s_settings_adjust == 1) {
        ui_pages_volume_adjust(delta);
    } else if (s_settings_adjust == 2) {
        ui_pages_brightness_adjust(delta);
    }
}

/* ===================== 13. 选择城市 (PAGE_CITY)
 *
 * F9-3：省市**两级联动**选择（照搬小王子日历的「固定列表 picker，不允许自由输入」）。
 *   - 第 1 层：省列表（city_db 34 个省/直辖市/自治区/特别行政区）
 *   - 第 2 层：该省的市列表（city_db 的 city 表，最多 22 个）
 *   - 短按：省 → 进市列表；市 → 选定并落盘（由 ui_router 执行落盘+上报）
 *   - 长按：市 → 回省列表；省 → 回设置页
 *
 * 排版改成**3 列格子**（与首页六宫格、虚拟键盘同一套操作）：
 *   上下 = 换行，左右 = 行内移动，边界不循环；
 *   省 34 个一屏装不下 → 按行滚动。
 *
 * 数据源是**固件内置城市库** city_db（打包进 Flash，离线可查）——
 * 旧版那 12 条硬编码候选列表已删（城市数据不再两处维护）。
 * ===================================================== */
#define CITY_GRID_COLS    3     /* 一行几个 */
#define CITY_VISIBLE_ROWS 6     /* 一屏几行（6×3 = 18 个） */
#define CITY_GRID_CELLS   40    /* 最多项数（省 34 个） */

static lv_obj_t *s_city_title = NULL;
static int s_city_level = 0;    /* 0 = 省列表；1 = 市列表 */
static int s_city_prov = 0;     /* 当前省的序号（第 2 层用） */

/** 当前层一共有多少项。 */
static int ui_city_total(void)
{
    if (s_city_level == 1) {
        return city_db_province_city_count(s_city_prov);
    }
    return city_db_province_count();
}

/** 当前层第 index 项的名字（省名 / 城市名）。越界返回空串。 */
static const char *ui_city_name_at(int index)
{
    if (s_city_level == 1) {
        const city_db_city_t *c = city_db_city(s_city_prov, index);
        return (c != NULL) ? city_db_city_name(c) : "";
    }
    const city_db_province_t *pv = city_db_province(index);
    return (pv != NULL) ? city_db_province_name(pv) : "";
}

/** 改标题（第 1 层「选择所在城市」，第 2 层是省名）。 */
static void ui_city_set_title(const char *text)
{
    if (s_city_title != NULL) {
        lv_label_set_text(s_city_title, (text != NULL) ? text : "");
    }
}

/** 用格子控件重画当前层（项数与文字随层级变）。 */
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
    /* 进页回到第 1 层（省列表），光标复位。 */
    s_city_level = 0;
    s_city_prov = 0;
    ui_pages_cursor_reset(PAGE_CITY);
    ui_city_set_title("选择所在城市");
    ui_city_render();
}

/** 上下：换行（格子一行的距离）。 */
int ui_pages_city_move(int delta)
{
    return ui_pages_grid_move(PAGE_CITY, 0, delta);
}

/** 左右：行内移动。 */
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
        /* 第 1 层：进这个省的市列表 */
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
    /* 第 2 层：选定了（真正落盘/上报由 ui_router 做） */
    return 1;
}

int ui_pages_city_back(void)
{
    if (s_city_level == 1) {
        /* 回第 1 层，光标停回刚才那个省 */
        s_city_level = 0;
        ui_pages_cursor_reset(PAGE_CITY);
        /* 光标停回刚才那个省 */
        ui_pages_grid_move(PAGE_CITY, 0, 0);
        s_cursor[PAGE_CITY] = (uint8_t)s_city_prov;
        ui_city_set_title("选择所在城市");
        ui_city_render();
        return 0;
    }
    /* 已经在第 1 层：交给路由回设置页 */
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

    /* 格子：先按最大项数建好，层级切换时只改文字与项数 */
    ui_pages_grid_begin(PAGE_CITY, content, CITY_GRID_COLS, CITY_VISIBLE_ROWS);
    int i;
    for (i = 0; i < CITY_GRID_CELLS; i++) {
        ui_pages_grid_add(PAGE_CITY, "", NULL);
    }
    ui_city_render();
}

/* ===================== 9. Wi-Fi 扫描列表 (PAGE_WIFI_SCAN)
 *
 * 页面上显示的是**真扫描结果**：进页时向网络任务提交扫描请求，
 * 心跳里轮询缓存回来的结果，按信号强弱排序、同名合并，标出加密与已保存。
 * 底层扫描与连接都在 Core 0 的网络任务里做（doc/02 §4.1），UI 不阻塞。
 * ===================================================== */

#define WIFI_VISIBLE_ROWS 8   /* 旧列表行数（保留给文档说明用） */
#define WIFI_ROW_H        34  /* 行高（与别页的行高一致） */
#define WIFI_RAW_MAX      16  /* 一次扫描最多缓存的热点数 */
/* 格子化：3 列 × 6 行 = 18 格，最多 12 个热点 + 1 个「重新扫描」= 13 格 */
#define WIFI_GRID_COLS     3
#define WIFI_GRID_ROWS     6
#define WIFI_GRID_CELLS    (WIFI_MODEL_MAX_APS + 1)
#define WIFI_GRID_Y       62   /* 标题 + 状态行 + 分隔线之下 */

/* 静态缓冲：UI 核栈只有 4KB，列表构建路径不开大缓冲 */
static struct WifiApInfo s_wifi_raw[WIFI_RAW_MAX];
static struct WifiApInfo s_wifi_aps[WIFI_MODEL_MAX_APS];
static lv_obj_t *s_wifi_status_label = NULL;
static lv_obj_t *s_wifi_value_labels[WIFI_GRID_CELLS];  /* 每格右下角的小字（已连/已存/锁） */
static int s_wifi_ap_count = 0;
static int s_wifi_cursor = 0;     /* 0..ap_count-1 = 热点；= ap_count 时是「重新扫描」 */
static int s_wifi_scroll = 0;      /* 列表滚动偏移 */
static wifi_conn_state_t s_wifi_conn;
static uint32_t s_wifi_result_seq = 0;     /* 已看过的连接结果序号 */
static uint32_t s_wifi_seen_scan_seq = 0;   /* 已看过的扫描结果序号 */
static char s_wifi_line[UI_ITEM_TEXT_MAX + 4];
static char s_wifi_pending_ssid[33];    /* 正在连接的目标 */
static bool s_wifi_keep_list = false;      /* 下次进列表页时保留原列表（F3-3）*/
static char s_wifi_connected_ssid[33];  /* 已经连上的那个 */

/** 建一行「不登记进通用光标」的可选行（Wi-Fi 页与键盘页各自管光标）。 */
static lv_obj_t *ui_make_row(lv_obj_t *parent, lv_obj_t **out_label)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, 300, WIFI_ROW_H);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 2, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *label = lv_label_create(row);
    lv_label_set_text(label, "");
    lv_obj_add_style(label, &s_style_body, 0);
    lv_obj_align(label, LV_ALIGN_LEFT_MID, 0, 0);
    if (out_label != NULL) {
        *out_label = label;
    }
    return row;
}

static void ui_build_wifi_scan(lv_obj_t *content)
{
    lv_obj_t *title = ui_make_title(content, "选择无线网络");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

    /* 状态行与标题同轴居中；列表就绪后状态行留空（不占位、不说废话）。 */
    s_wifi_status_label = ui_make_label(content, "正在搜索附近的无线网络…", false);
    lv_obj_align(s_wifi_status_label, LV_ALIGN_TOP_MID, 0, 28);
    lv_obj_set_style_text_align(s_wifi_status_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_wifi_status_label, UI_C_SUBTEXT, 0);

    /* 标题区与列表区之间的细分隔线 */
    lv_obj_t *sep = lv_obj_create(content);
    lv_obj_set_size(sep, 288, 1);
    lv_obj_set_pos(sep, 0, 52);
    lv_obj_set_style_bg_color(sep, UI_C_LINE, 0);
    lv_obj_set_style_bg_opa(sep, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    lv_obj_clear_flag(sep, LV_OBJ_FLAG_SCROLLABLE);

    /* 格子化：热点每格一个（SSID + 小字标记），最后一个格是「重新扫描」。 */
    ui_pages_grid_begin(PAGE_WIFI_SCAN, content, WIFI_GRID_COLS, WIFI_GRID_ROWS);
    int i;
    for (i = 0; i < WIFI_GRID_CELLS; i++) {
        lv_obj_t *val = NULL;
        ui_pages_grid_add(PAGE_WIFI_SCAN, "", &val);
        s_wifi_value_labels[i] = val;
    }
    ui_pages_grid_set_origin(PAGE_WIFI_SCAN, 0, WIFI_GRID_Y);
}

/** 重画 Wi-Fi 格子（真数据 + 光标高亮由格子控件负责）。 */
static void ui_wifi_render_rows(void)
{
    char buf[UI_ITEM_TEXT_MAX];
    char meta[16];
    int i;
    for (i = 0; i < s_wifi_ap_count && i < WIFI_MODEL_MAX_APS; i++) {
        int connected = (s_wifi_connected_ssid[0] != '\0' &&
                         strcmp(s_wifi_aps[i].ssid, s_wifi_connected_ssid) == 0);
        /* 格子里只放 SSID（信号条 + SSID 拼一起在 96px 的格子里会挤成两行） */
        wifi_model_format_row(buf, sizeof(buf), &s_wifi_aps[i], connected);
        const char *name = buf;
        const char *bars = strstr(buf, " ");
        if (bars != NULL) {
            name = bars + 1;   /* 跳过前面的信号格（它们是「█」块，太占宽度） */
        }
        ui_pages_grid_set_text(PAGE_WIFI_SCAN, i, name);
        wifi_model_format_meta(meta, sizeof(meta), &s_wifi_aps[i], connected);
        if (meta[0] == '\0') {
            /* 没有锁/已连/已存标记时，用信号强弱占住小字位 */
            snprintf(meta, sizeof(meta), "%s",
                     wifi_model_level_text(wifi_model_signal_level(s_wifi_aps[i].rssi)));
        }
        ui_pages_grid_set_value(PAGE_WIFI_SCAN, i, meta);
    }
    /* 「重新扫描」永远是最后一格 */
    ui_pages_grid_set_text(PAGE_WIFI_SCAN, s_wifi_ap_count, "重新扫描");
    ui_pages_grid_set_value(PAGE_WIFI_SCAN, s_wifi_ap_count, "再扫一次");

    ui_pages_grid_set_count(PAGE_WIFI_SCAN, s_wifi_ap_count + 1);
    ui_pages_grid_render(PAGE_WIFI_SCAN);
}

/** 重画顶部状态行（连接中 / 成功 / 失败 / 没扫到）。 */
static void ui_wifi_render_status(void)
{
    if (s_wifi_status_label == NULL) {
        return;
    }
    const char *text = wifi_conn_hint(&s_wifi_conn);
    if (s_wifi_conn.phase == WIFI_CONN_SCANNING) {
        text = "正在搜索附近的无线网络…";
    } else if (s_wifi_conn.phase == WIFI_CONN_IDLE && s_wifi_ap_count == 0) {
        /* 状态行走 12px 档: 17 字 = 204px, 落在 280px 宽的标签里不折行, 不压 y=52 的分隔线 */
        text = "附近没搜到无线网络，请靠近路由器";
    } else if (s_wifi_conn.phase == WIFI_CONN_IDLE) {
        /* 列表就绪：状态行不占位，避免「正在准备」这种无信息量的废话 */
        text = "";
    }
    /* 失败态**不覆盖** wifi_conn_hint() 的文案：
     *   它按尝试次数分两档 —— 未到上限「没连上，可以再试一次」，
     *   到了上限「没连上，请核对密码或换一个网络」。
     *   这里原先写死一句，把那个上限提示整个盖掉了（F3-3 走查发现）。 */
    lv_label_set_text(s_wifi_status_label, text);
}

/** 把网络任务缓存回来的扫描结果整理成列表。 */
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
    /* 排序 + 同名合并 + 标出已保存的网络 */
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
    s_wifi_cursor = 0;
    s_wifi_scroll = 0;
    ui_pages_cursor_reset(PAGE_WIFI_SCAN);
    wifi_conn_scan_finish(&s_wifi_conn, n);
    ui_wifi_render_rows();
    ui_wifi_render_status();
}

void ui_pages_wifi_scan_keep_list_on_return(void)
{
    s_wifi_keep_list = true;
}

void ui_pages_wifi_scan_enter(uint32_t now_ms)
{
    /* 从键盘页退出回来（长按 / 60 秒无操作）：
     * **保留刚扫到的列表与光标位置**，不重新扫描 ——
     * 用户是回来换一个网络重试的，把列表清空等于让ta白输一遍密码（F3-3 走查发现）。 */
    if (s_wifi_keep_list) {
        s_wifi_keep_list = false;
        ui_wifi_render_rows();
        ui_wifi_render_status();
        return;
    }
    /* 从键盘输完密码刚回来：连接已经在进行中，别把状态冲掉（否则会白扫一次） */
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
    net_wifi_request_scan();          /* UI 只提交请求 */
    wifi_conn_scan_start(&s_wifi_conn, now_ms);
    ui_wifi_render_rows();
    ui_wifi_render_status();
}

void ui_pages_wifi_scan_tick(uint32_t now_ms)
{
    /* 1) 扫描结果到了没 */
    if (s_wifi_conn.phase == WIFI_CONN_SCANNING) {
        uint32_t seq = net_wifi_scan_seq();
        if (seq != s_wifi_seen_scan_seq && net_wifi_scan_cache_ready()) {
            s_wifi_seen_scan_seq = seq;
            ui_wifi_take_scan_results();
        } else if (wifi_conn_scan_expired(&s_wifi_conn, now_ms)) {
            /* 扫太久没结果：给温和提示，不空屏 */
            wifi_conn_scan_finish(&s_wifi_conn, 0);
            ui_wifi_render_status();
        }
    }

    /* 2) 连接结果 */
    if (s_wifi_conn.phase == WIFI_CONN_CONNECTING) {
        if (net_wifi_connect_result_seq() != s_wifi_result_seq) {
            s_wifi_result_seq = net_wifi_connect_result_seq();
            bool ok = (net_wifi_connect_result() == 1);
            wifi_conn_connect_finish(&s_wifi_conn, ok);
            if (ok) {
                /* 连上了：记住是哪个，后面列表里给它标「已连」 */
                snprintf(s_wifi_connected_ssid, sizeof(s_wifi_connected_ssid), "%s",
                         s_wifi_pending_ssid);
                /* 再刷新列表把刚连的网络标成「已保存」 */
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
    /* 格子化：上下 = 换行（走格子控件的滚动） */
    int c = ui_pages_grid_move(PAGE_WIFI_SCAN, 0, delta);
    s_wifi_cursor = c;
    ui_wifi_render_rows();
    return c;
}

/** 左右：行内移动（格子控件负责边界不循环）。 */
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
    net_wifi_submit_connect(ssid, password ? password : "");  /* 密码只进内存，不进日志 */
    ui_wifi_render_status();
}

void ui_pages_wifi_scan_action(uint32_t now_ms)
{
    if (s_wifi_conn.phase == WIFI_CONN_CONNECTING) {
        return;   /* 正在连，不重复发起 */
    }
    /* 光标以格子控件为准（s_cursor[PAGE_WIFI_SCAN]） */
    s_wifi_cursor = ui_pages_cursor_index(PAGE_WIFI_SCAN);
    if (s_wifi_cursor < 0) {
        s_wifi_cursor = 0;
    }
    if (s_wifi_cursor >= s_wifi_ap_count) {
        /* 重新扫描 */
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
        /* 加密网络：先进键盘输密码 */
        ui_pages_keyboard_enter(ap->ssid, true, now_ms);
        ui_router_go(PAGE_KEYBOARD);
        return;
    }
    ui_pages_wifi_scan_connect(ap->ssid, "", now_ms);
}

/* ===================== 10. 虚拟键盘 (PAGE_KEYBOARD)
 *
 * 真键盘：能移动光标、输入、退格、空格、大小写切换、显/隐、清空、确认。
 * 编辑逻辑全在 keypad_editor.c（纯逻辑，主机侧有测试），
 * 这一层只负责画键位与把摇杆动作翻译成编辑动作。
 * ===================================================== */

#define KEY_ROWS      6
#define KEY_COLS      10
#define KEY_ROW_H     38
#define KEY_TOP_Y     74
#define KEY_IDLE_MS   60000UL   /* 60 秒无操作退出（doc/03 §五 第 12 页） */

typedef enum {
    K_CHAR = 0,  /* 普通字符 */
    K_SHIFT,     /* 大小写切换 */
    K_SPACE,     /* 空格 */
    K_BACK,      /* 退格 */
    K_LEFT,      /* 光标左移 */
    K_RIGHT,     /* 光标右移 */
    K_MASK,      /* 显 / 隐 */
    K_CLEAR,     /* 清除 */
    K_OK,        /* 确认 */
    K_LAYER,     /* 字母层 <-> 数字符号层 */
} keypad_key_act_t;

typedef struct {
    const char *label;        /* 功能键的显示文字（普通字符键为 NULL） */
    char ch;                  /* 普通字符键的字符（字母层为小写） */
    keypad_key_act_t act;
} keypad_key_t;

/* 字母层: 三排字母 + 三排功能键 */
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

/*
 * 数字层（自定义时长用）：只有 0-9 + 退格/清除/确认。
 *
 * 为什么单独一层而不是复用「数字符号层」：那个层有 30 个符号，
 * 用户要输的是「最多 60 分钟」—— 让他在符号堆里找数字是折磨。
 * 几何与字母层完全一致（6 行、同样格宽），换层时键位不跳动。
 */
static const keypad_key_t s_key_rows_digit[KEY_ROWS][KEY_COLS] = {
    { { NULL, '1', K_CHAR }, { NULL, '2', K_CHAR }, { NULL, '3', K_CHAR },
      { NULL, '4', K_CHAR }, { NULL, '5', K_CHAR }, { NULL, '6', K_CHAR },
      { NULL, '7', K_CHAR }, { NULL, '8', K_CHAR }, { NULL, '9', K_CHAR },
      { NULL, '0', K_CHAR } },
    { { "退格", 0, K_BACK }, { "清除", 0, K_CLEAR } },
    { { "确定", 0, K_OK } },
};

/* 数字符号层: 数字 + 常用符号（密码里要用） */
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

/* 每行的键数与格宽（合计不超过 300px 内容宽度；两层几何一致，便于原地换层） */
static const uint8_t s_key_count[KEY_ROWS] = { 10, 10, 10, 4, 4, 1 };
static const uint16_t s_key_w[KEY_ROWS] = { 30, 30, 30, 75, 75, 300 };

/*
 * 数字层的每行键数（与上面不同：数字层只有 0-9 + 退格/清除/确定）。
 * 三张表 —— 字母层 / 数字符号层 / 数字层。
 */
static const uint8_t s_key_count_digit[KEY_ROWS] = { 10, 2, 1, 0, 0, 0 };
/*
 * 数字层的键宽：行 0 是 0-9（与密码层同宽 30px）；
 * 行 1 是「退格/清除」（两个字，要更宽的格子 75px）；
 * 行 2 是「确定」（独占一行，150px）。
 */
static const uint16_t s_key_w_digit[KEY_ROWS] = { 30, 75, 150, 0, 0, 0 };

static lv_obj_t *s_key_obj[KEY_ROWS][KEY_COLS];
static lv_obj_t *s_key_label[KEY_ROWS][KEY_COLS];
static lv_obj_t *s_key_title_label = NULL;
static lv_obj_t *s_key_input_label = NULL;
static keypad_editor_t s_keypad;
static int s_key_row = 0;
static int s_key_col = 0;
/*
 * 键盘层：0 = 字母层，1 = 数字符号层，2 = **数字层**（自定义时长用）。
 * 数字层是独立模式 —— 它没有「切到字母层」这个键（用户来输数字，
 * 不需要回去输字母），只有 退格 / 清除 / 确定。
 */
static int s_key_layer = 0;
static bool s_key_confirmed = false;
static uint32_t s_key_last_ms = 0;
static char s_key_input_line[KEYPAD_MAX_TEXT + 16];
static char s_key_title[64];
static char s_key_target[33];

/* 当前层的键位表与每行键数（三层：字母 / 数字符号 / 数字）。 */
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

static void ui_keyboard_render_input(void)
{
    char vis[KEYPAD_MAX_TEXT + 2];
    int n = keypad_editor_render(&s_keypad, vis, sizeof(vis));
    int c = s_keypad.cursor;
    if (c > n) {
        c = n;
    }
    /* 光标处插一个下划线 */
    memcpy(s_key_input_line, vis, (size_t)c);
    s_key_input_line[c] = '_';
    memcpy(s_key_input_line + c + 1, vis + c, (size_t)(n - c));
    s_key_input_line[n + 1] = '\0';
    if (s_key_input_label != NULL) {
        /* buf 要比「密码：」+ 输入行更长，否则 gcc 的 -Wformat-truncation 会报错 */
        char buf[KEYPAD_MAX_TEXT + 48];
        /* 数字模式（自定义时长）显示「分钟：」—— 不是密码 */
        snprintf(buf, sizeof(buf), "%s%s",
                 (s_key_layer == 2) ? "分钟：" : "密码：", s_key_input_line);
        lv_label_set_text(s_key_input_label, buf);
    }
}

static void ui_keyboard_render_keys(void)
{
    const keypad_key_t (*rows)[KEY_COLS] = s_key_current_rows();
    const uint8_t *counts = s_key_current_counts();
    int r, c;
    for (r = 0; r < KEY_ROWS; r++) {
        /* 本层用不到的行**整行隐藏** —— 不留空框（数字层只有 3 行）。 */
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
            lv_obj_clear_flag(s_key_obj[r][c], LV_OBJ_FLAG_HIDDEN);
            /* 按层的键宽重设大小与位置（数字层的功能键更宽）。 */
            {
                uint16_t w = (s_key_layer == 2) ? s_key_w_digit[r] : s_key_w[r];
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
                /* 换层键的标签指向「切过去的那一层」 */
                snprintf(buf, sizeof(buf), "%s", (s_key_layer == 0) ? "123" : "ABC");
            } else if (k->act == K_SHIFT) {
                snprintf(buf, sizeof(buf), "%s", s_keypad.shift ? "大写" : "大小写");
            } else {
                snprintf(buf, sizeof(buf), "%s", k->label);
            }
            lv_label_set_text(s_key_label[r][c], buf);
            bool sel = (r == s_key_row && c == s_key_col);
            lv_obj_set_style_text_color(s_key_label[r][c], sel ? UI_C_ACCENT : UI_C_TEXT, 0);
            lv_obj_set_style_bg_color(s_key_obj[r][c], sel ? UI_C_CARD : UI_C_BG, 0);
            lv_obj_set_style_bg_opa(s_key_obj[r][c], sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        }
    }
}

static void ui_build_keyboard(lv_obj_t *content)
{
    s_key_title_label = ui_make_title(content, "输入密码");
    lv_obj_align(s_key_title_label, LV_ALIGN_TOP_MID, 0, 0);

    s_key_input_label = ui_make_label(content, "密码：", false);
    lv_obj_align(s_key_input_label, LV_ALIGN_TOP_LEFT, 0, 28);

    /*
     * 每行建**三层里键数最多的那个**那么多格 —— 数字层（自定义时长）
     * 的行分布与密码层不同，少建了就没地方放。
     *
     * ⚠️ 不能一律建 KEY_COLS(10) 列：密码层的第 4/5 行格宽是 75px，
     * 10 列就是 750px —— 直接溢出屏幕。
     * 每层实际用哪些行，由 ui_keyboard_render_keys() 按层隐藏。
     */
    int r, c;
    for (r = 0; r < KEY_ROWS; r++) {
        int max_cols = s_key_count[r];
        if (s_key_count_digit[r] > max_cols) {
            max_cols = s_key_count_digit[r];
        }
        for (c = 0; c < max_cols; c++) {
            lv_obj_t *obj = lv_obj_create(content);
            /* 宽度/位置在 ui_keyboard_render_keys() 里按层重设（这里先给默认值）。 */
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
    s_key_layer = 0;   /* 默认字母层 */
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

/*
 * 进「数字模式」：自定义番茄时长用（产品定 2026-12-08）。
 *
 * 与密码键盘的差别：
 *   - 只有 0-9 + 退格/清除/确定（数字层）
 *   - 不掩码（用户要看到自己输的分钟数）
 *   - 最多 2 位（最多 60 分钟）
 *   - 标题不写「输入密码」
 */
void ui_pages_keyboard_enter_digits(const char *title, uint32_t now_ms)
{
    keypad_editor_init(&s_keypad);
    keypad_editor_set_mask(&s_keypad, false);
    keypad_editor_set_max_len(&s_keypad, 2);
    s_key_row = 0;
    s_key_col = 0;
    s_key_layer = 2;   /* 数字层 */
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
    /* 每行的键数**按当前层**（数字层行 2 只有「确定」一个键，
     * 用密码层的计数会移到不存在的键位上）。 */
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
            /* 字母层走编辑器的字符映射（大小写粘滞在这里收尾） */
            keypad_editor_type_key(&s_keypad, k->ch);
        } else {
            /* 数字符号层 / 数字层：字符原样写入，不受大小写影响 */
            keypad_editor_insert(&s_keypad, k->ch);
        }
        break;
    case K_LAYER:
        /* 数字层没有这个键（层切换只在字母层 <-> 数字符号层之间） */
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
    /* 清掉内存里的明文，别留在 buffer 里 */
    keypad_editor_clear(&s_keypad);
    s_key_confirmed = false;
}

/* 11. 固件升级 (PAGE_OTA)
 *
 * 正文（当前版本 / 最新版本 / 更新说明 / 下载进度 / 结果提示）是**真实数据**：
 * 由 src/ui/ui_ota_page.cpp 持有并定时刷新，数据源是网络任务写的 OTA 状态。
 */
static void ui_build_ota(lv_obj_t *content)
{
    lv_obj_t *title = ui_make_title(content, "固件升级");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

    ui_ota_page_build(content);

    lv_obj_t *item = ui_make_list_item(content, "> [ 检查更新 ]", NULL);
    lv_obj_align(item, LV_ALIGN_BOTTOM_MID, 0, 0);
}

/* ===================== 学科卡片：公开接口 ===================== */

/** 刷新学科包列表（读卡上 /subjects 下的真实学科包目录）。 */
/**
 * 某个学科包的掌握度：「[N/M 已学]」（F8-2）。
 *
 * 只有**已经打开过**的包算得出来（卡片在包里，加密 → 不打开不知道有哪些卡）；
 * 其余的包返回 false（调用方显示「已下载」）。
 */
/*
 * 学科包在列表上显示的**名称**（不是目录编号）。
 *
 * 目录名是 pack_id（zb_m7_math）—— 那是给机器看的，用户看到编号没有任何意义。
 * 真正的名字在 /subjects/<pack_id>/meta.json 的 "name" 字段里
 * （例："七年级上册数学（鲁教五四制）"）。
 *
 * 读不到就用目录名兜底（离线、没同步过 meta 的老包都不能因此列表全空）。
 */
const char *ui_subject_pack_display_name(const char *pack_id)
{
    /*
     * 缓冲区按**名字**的长度给，不是按 pack_id 的长度给。
     *
     * 之前这里用 UI_PACK_ID_MAX(32) —— 而学科包名「七年级上册数学（鲁教五四制）」
     * 有 42 字节，于是名字被截成「七年级上册数学（鲁教」（真机截图里就是这个半截）。
     * 现在给 96 字节：够放常见的长名字。
     */
    static char s_name[96];
    s_name[0] = 0;
    if (pack_id == NULL || pack_id[0] == 0) {
        return "";
    }
    char path[96];
    snprintf(path, sizeof(path), "/subjects/%s/meta.json", pack_id);
    static char meta[512];
    uint32_t len = 0;
    if (ui_data_read_text(path, meta, (uint32_t)sizeof(meta), &len) > 0 && len > 0) {
        /* 找 "name" 后面的字符串值（够用即可：meta.json 是服务端自己写的，格式固定） */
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
                        if (n >= sizeof(s_name)) { n = sizeof(s_name) - 1; }
                        memcpy(s_name, beg, n);
                        s_name[n] = 0;
                        if (s_name[0] != 0) {
                            return s_name;
                        }
                    }
                }
            }
        }
    }
    snprintf(s_name, sizeof(s_name), "%s", pack_id);
    return s_name;
}

bool ui_subject_pack_progress(const char *pack_id, char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return false;
    }
    out[0] = 0;
    if (pack_id == NULL || s_cards == NULL || s_cards->count <= 0) {
        return false;
    }
    if (strcmp(s_cards->pack_id, pack_id) != 0) {
        return false;   /* 不是当前载入的那个包 */
    }
    static char buf[1024];
    uint32_t len = 0;
    if (ui_data_read_text(UI_DATA_PATH_PROGRESS, buf, (uint32_t)sizeof(buf), &len) <= 0 || len == 0) {
        /* 没有进度文件 → 全是未学 */
        snprintf(out, cap, "[0/%d 已学]", s_cards->count);
        return true;
    }
    int learned = 0;
    int i;
    for (i = 0; i < s_cards->count; i++) {
        if (card_progress_is_learned(buf, len, s_cards->items[i].id)) {
            learned++;
        }
    }
    snprintf(out, cap, "[%d/%d 已学]", learned, s_cards->count);
    return true;
}

/**
 * 把一张卡标记成**已学**（F8-2：答对才算）。
 *
 * 读-改-写 /records/progress.json（别的字段原样保留），原子写。
 */
void ui_pages_mark_card_learned(const char *card_id)
{
    if (card_id == NULL || card_id[0] == 0) {
        return;
    }
    static char buf[1024];
    uint32_t len = 0;
    if (ui_data_read_text(UI_DATA_PATH_PROGRESS, buf, (uint32_t)sizeof(buf), &len) <= 0 || len == 0) {
        /* 没有进度文件 → 造一份空的 */
        snprintf(buf, sizeof(buf), "{\n  \"cards\": {}\n}\n");
        len = (uint32_t)strlen(buf);
    }
    if (card_progress_mark_learned(buf, (uint32_t)sizeof(buf), &len, card_id) != 0) {
        return;   /* 写不进去就算了，不影响答题 */
    }
    ui_data_write_text(UI_DATA_PATH_PROGRESS, buf, len);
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

    uint32_t i;
    for (i = 0; rc == UI_DATA_OK && i < count && s_pack_count < UI_MAX_PACKS; i++) {
        const char *name = files[i].name;
        if (name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        size_t n = strlen(name);
        if (n >= UI_PACK_ID_MAX) {
            continue;
        }
        snprintf(s_pack_ids[s_pack_count], UI_PACK_ID_MAX, "%s", name);
        /* 右值 = 学习进度「[N/M 已学]」。
           **不再显示「已下载」** —— 这一页列的**全都是**已下载的包，
           「已下载」对每个包都成立，等于没有信息（用户反馈：毫无意义）。
           进度未知时留空：宁可空着，也不写一句废话。 */
        char right_text[24];
        right_text[0] = '\0';
        (void)ui_subject_pack_progress(name, right_text, sizeof(right_text));
        ui_pages_grid_set_text(PAGE_SUBJECT_LIST, s_pack_count,
                                ui_subject_pack_display_name(name));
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

/** 当前选中的学科包 id（没有则空串）。 */
const char *ui_pages_selected_pack_id(void)
{
    int idx = ui_pages_cursor_index(PAGE_SUBJECT_LIST);
    if (idx < 0 || idx >= s_pack_count) {
        return "";
    }
    return s_pack_ids[idx];
}

/** 载入卡片集（UI 持有指针，不拷贝 —— 上层持有所有权）。 */
void ui_pages_set_cards(const card_pack_t *pack)
{
    s_cards = pack;
    s_card_index = 0;
    s_card_show_answer = false;
    if (s_cards != NULL && s_cards->count > 0) {
        ui_pages_show_card(0, false);
    }
    ui_pages_refresh_card_study();
}

/* F6-1：翻卡页的「有卡片 / 空状态」两态。
 *
 * 旧问题：这一页是**建页时就把两个菜单项画死**的，
 * 于是没有学科包时进来看见的是「空白卡片区 + [ 翻面 ] + [ 语音追问这题 ]」，
 * 菜单和数据在同一个空白区打架。
 *
 * 现在按卡片张数切换：
 *   - 有卡片：卡片正文 + 「第 N / M 张」+ 两个菜单项 + 「左右键换一张」
 *   - 没卡片：只留卡片框里的空状态文案，菜单项与操作提示全部隐藏
 */
static void ui_pages_refresh_card_study(void)
{
    if (s_card_label == NULL) {
        return;
    }
    bool has_cards = (s_cards != NULL && s_cards->count > 0);
    int i;
    for (i = 0; i < 2; i++) {
        if (s_card_menu_rows[i] == NULL) {
            continue;
        }
        if (has_cards) {
            lv_obj_clear_flag(s_card_menu_rows[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_card_menu_rows[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_card_hint_label != NULL) {
        if (has_cards) {
            lv_obj_clear_flag(s_card_hint_label, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_card_hint_label, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_card_empty_label != NULL) {
        if (has_cards) {
            lv_obj_add_flag(s_card_empty_label, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_clear_flag(s_card_empty_label, LV_OBJ_FLAG_HIDDEN);
        }
    }
    /* F2-2：空状态页的底栏提示也要对。
     * 没卡片时这一页只剩「长按退出」是真能按的：
     * 上下没有可选行、左右没有卡可翻、短按也没有菜单项可确认。 */
    ui_set_hint_text(s_pages[PAGE_CARD_STUDY].hint,
                     has_cards ? "上下选择 | 左右翻卡 | 短按确定 | 长按退出"
                               : "长按退出");
    if (has_cards) {
        /* 回到当前这张卡的正面/背面（重建或载入后都要重写一次文案） */
        lv_obj_clear_flag(s_card_label, LV_OBJ_FLAG_HIDDEN);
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

/** 显示第 index 张卡（show_answer = true 显示背面）。 */
void ui_pages_show_card(int index, bool show_answer)
{
    if (s_cards == NULL || index < 0 || index >= s_cards->count) {
        return;
    }
    s_card_index = index;
    s_card_show_answer = show_answer;
    const card_item_t *item = &s_cards->items[index];
    if (s_card_label != NULL) {
        lv_label_set_text(s_card_label, show_answer ? item->answer : item->question);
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
    /* 书架内容由 ui_pages_refresh_bookshelf() 从 TF 卡重建（这里只放标题占位） */
    lv_obj_t *title = ui_make_title(content, "我的书架");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);
}

/** 给「书里的文字」换上阅读字库（UI 自己的文案不受影响）。 */
static void ui_use_reading_font(lv_obj_t *label)
{
    if (label == NULL) {
        return;
    }
    lv_obj_set_style_text_font(label, &s_font_read12, 0);
}

static void ui_build_reader(lv_obj_t *content)
{
    lv_obj_t *body = ui_make_label(content, "还没有打开书籍", false);
    /* 标签宽要**撑满内容区**（320 − 2×UI_PAD = 304）——
       原来用 ui_make_label 的默认 280，正文右边就空掉 24px。 */
    lv_obj_set_width(body, 304);
    lv_obj_align(body, LV_ALIGN_TOP_LEFT, 0, 0);
    ui_use_reading_font(body);   /* F7-3：正文用阅读字库 */
    s_reader_body = body;

    /* 阅读进度画在内容区左下（模拟屏 PAGE_READER 同一位置）——
     * 顶栏是全局三格，不放页面级信息。 */
    lv_obj_t *prog = ui_make_label(content, "", false);
    lv_obj_set_width(prog, 220);
    lv_obj_set_style_text_align(prog, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_align(prog, LV_ALIGN_BOTTOM_LEFT, 0, -2);
    s_reader_progress_label = prog;
}


static void ui_build_book_menu(lv_obj_t *content)
{
    /* 内容由 ui_book_menu_render() 按真实状态重建（进页时清空重画）。 */
    lv_obj_t *title = ui_make_title(content, "阅 读 功 能 菜 单");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);
}

static void ui_build_book_toc(lv_obj_t *content)
{
    /* 内容由 ui_book_toc_render() 按 .toc 真实章节重建。 */
    lv_obj_t *title = ui_make_title(content, "章节目录");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);
}

static void ui_build_book_jump(lv_obj_t *content)
{
    /* 内容由 ui_book_jump_render() 按目标百分比重建。 */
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

/* 语音问答页（2026-12-09）：
 *
 * 原来首页「语音提问」一按就弹录音条 —— 底下还是首页六宫格，
 * 用户既不知道「现在在问什么」，也不知道问完去哪看答案。
 * 现在改成：**先进入这个功能页**，页里说清楚能干什么、能怎么退出，
 * 短按才开始说话。有上下文的语音追问（解析结果页「口述你的思路」、
 * 翻卡页「语音追问这题」）本来就在功能里，不动。 */
static void ui_build_voice(lv_obj_t *content)
{
    /*
     * 语音问答页现在是**对话式**的：一问一答都留在这页上，
     * 追问「那第二步呢」还能接上话（历史随请求发给云端）。
     * 具体绘制在 ui_voice_chat.cpp —— 那套逻辑自成一体。
     */
    ui_voice_chat_build(content);
}

/* 设备信息页（2026-12-11）
 *
 * 为什么有这一页：设置页原来那个「关于设备」是**空壳** —— 没有值，
 * 点进去只弹一句「设备信息暂未开放」。而**设备编号**（报障时家长要报的那个）
 * 在整个界面上**根本看不到**。这一页把它和固件版本、机型一起显示出来。
 *
 * 数据都是真的：设备编号来自 net 层（NVS 里那张卡），固件版本来自 OTA 状态
 * （网络任务写、UI 只读），机型是编译期常量。
 */
static void ui_build_device_info(lv_obj_t *content)
{
    lv_obj_t *title = ui_make_title(content, "设 备 信 息");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

    char buf[192];
    ota_status_t st;
    memset(&st, 0, sizeof(st));
    ota_get_status(&st);
    const char *dev_id = net_device_id();
    snprintf(buf, sizeof(buf),
             "设备编号：%s\n\n固件版本：%s\n\n机型：ESP32-S3 墨水屏\n\n"
             "报障时请把设备编号一并提供",
             (dev_id != NULL && dev_id[0] != '\0') ? dev_id : "未登记",
             (st.current_ver[0] != '\0') ? st.current_ver : NET_FW_VERSION);

    lv_obj_t *body = ui_make_label(content, buf, false);
    lv_obj_set_width(body, 304);
    lv_obj_align(body, LV_ALIGN_TOP_LEFT, 0, 24);
    ui_use_reading_font(body);   /* 设备编号是 ASCII，但用阅读字库避免字体缺字 */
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
    [PAGE_DEVICE_INFO]  = ui_build_device_info,
};

static const ui_page_builder_t s_book_builders[PAGE_BOOK_COUNT - PAGE_BOOKSHELF] = {
    [PAGE_BOOKSHELF - PAGE_BOOKSHELF] = ui_build_bookshelf,
    [PAGE_READER - PAGE_BOOKSHELF]    = ui_build_reader,
    [PAGE_BOOK_MENU - PAGE_BOOKSHELF] = ui_build_book_menu,
    [PAGE_BOOK_TOC - PAGE_BOOKSHELF]  = ui_build_book_toc,
    [PAGE_BOOK_JUMP - PAGE_BOOKSHELF] = ui_build_book_jump,
    [PAGE_BOOK_LOCKED - PAGE_BOOKSHELF] = ui_build_book_locked,
};

/* 各页底部提示文案 (doc/03 §五) */
static const char *s_page_hints[PAGE_COUNT] = {
    [PAGE_HOME]         = "方向键移动 | 短按确定",
    [PAGE_OOBE]         = "短按确定",
    [PAGE_WIFI_SCAN]    = "上下选择 | 短按连接 | 长按退出",
    [PAGE_SETTINGS]     = "上下换行 | 左右移动 | 短按确定 | 长按退出",
    [PAGE_SUBJECT_LIST] = "上下选择 | 短按进入 | 长按退出",
    [PAGE_CARD_STUDY]   = "上下选择 | 左右翻卡 | 短按确定 | 长按退出",
    [PAGE_CAMERA]       = "短按拍照 | 长按退出",
    [PAGE_SOLVE_RESULT] = "上下滚动 | 短按确定 | 长按退出",
    [PAGE_KEYBOARD]     = "上下左右选择 | 短按输入 | 长按退出",
    [PAGE_OTA]          = "上下选择 | 短按确定 | 长按退出",
    /* F8-1：时长设置搬进番茄钟页 —— 左右连续调、上下切预设 */
    [PAGE_POMODORO]     = "上下选时长 | 短按确认 | 长按退出",
    /* 城市页是省市两级：短按进下一层/确定，长按退一层（F9-3） */
    [PAGE_CITY]         = "上下选择 | 短按确定 | 长按返回",
    [PAGE_VOICE]        = "短按说话 | 上下翻对话 | 长按退出",
    [PAGE_DEVICE_INFO]  = "短按返回",
};

static const char *s_book_hints[PAGE_BOOK_COUNT - PAGE_BOOKSHELF] = {
    [PAGE_BOOKSHELF - PAGE_BOOKSHELF] = "上下选择 | 短按打开 | 长按退出",
    [PAGE_READER - PAGE_BOOKSHELF]    = "左右翻页 | 上下调亮度 | 短按打开菜单 | 长按退出",
    [PAGE_BOOK_MENU - PAGE_BOOKSHELF] = "上下选择 | 短按确定 | 左右调亮度 | 长按退出",
    [PAGE_BOOK_TOC - PAGE_BOOKSHELF]  = "上下选择 | 左右翻目录 | 短按跳转 | 长按退出",
    [PAGE_BOOK_JUMP - PAGE_BOOKSHELF] = "上下微调 | 左右微调 | 短按跳转 | 长按退出",
    [PAGE_BOOK_LOCKED - PAGE_BOOKSHELF] = "长按退出",
};

/* ===================== 浮层 ===================== */

static void ui_build_overlays(lv_obj_t *parent)
{
    /* 提醒弹窗: 最高优先级, 居中卡片 */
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

    /* 录音浮层: 中优先级, 顶部波形 + 倒计时 */
    {
        lv_obj_t *root = lv_obj_create(parent);
        lv_obj_set_size(root, 320, 120);
        lv_obj_set_pos(root, 0, 0);
        lv_obj_set_style_bg_color(root, lv_color_hex(0x1F2430), 0);
        lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(root, 0, 0);
        lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(root, LV_OBJ_FLAG_HIDDEN);

        lv_obj_t *label = lv_label_create(root);
        lv_label_set_text(label, "正在录音…  短按结束  上推取消");
        /* 深底 → 浅字（同上，F1-3 走查发现） */
        lv_obj_add_style(label, &s_style_on_dark, 0);
        lv_obj_align(label, LV_ALIGN_LEFT_MID, 0, 0);

        s_overlays[OVERLAY_RECORDING].root = root;
        s_overlays[OVERLAY_RECORDING].label = label;
    }

    /* 提示条: 最低优先级, 底部 2 秒 */
    {
        lv_obj_t *root = lv_obj_create(parent);
        lv_obj_set_size(root, 320, 40);
        /* 提示条**上移到底栏之上**（2026-12-07 产品定）：原来压在 y=440~480，
           正好盖住底栏操作提示（y=448~480）的一半。现在 404~444，不打架。 */
        lv_obj_set_pos(root, 0, 404);
        lv_obj_set_style_bg_color(root, lv_color_hex(0x1F2430), 0);
        lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(root, 0, 0);
        lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(root, LV_OBJ_FLAG_HIDDEN);

        lv_obj_t *label = lv_label_create(root);
        lv_label_set_text(label, "");
        /* 深底 → 浅字（F1-3 走查发现：原来用 s_style_body，深底深字看不见） */
        lv_obj_add_style(label, &s_style_on_dark, 0);
        /* X-1：底部提示条同样居中（底栏类一律居中，无例外） */
        lv_obj_set_width(label, 320);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(label, LV_ALIGN_CENTER, 0, 0);

        s_overlays[OVERLAY_TOAST].root = root;
        s_overlays[OVERLAY_TOAST].label = label;
    }
}

/* ===================== 对外接口 ===================== */

void ui_pages_init(lv_obj_t *parent)
{
    ui_styles_init();
    ui_oobe_bg_init();
    ui_unibg_bg_init();
    ui_home_icons_init();
    /* 浮层**必须最后建**（F2-3 走查发现的坑）：
       每一页的根对象里都铺了一张**全屏不透明壁纸图**，
       浮层若建在页面之前，就会被这些壁纸图整个盖住 ——
       提示条 / 录音浮层 / 错误弹窗全都看不见（用户收不到任何反馈）。
       所以：先建所有页面，最后建浮层，浮层才在最上面。 */

    int i;
    for (i = 0; i < PAGE_COUNT; i++) {
        lv_obj_t *root = ui_make_root(parent);
        s_pages[i].root = root;
        s_pages[i].status = ui_make_status(root, &s_pages[i]);
        s_pages[i].content = ui_make_content(root);
        s_pages[i].hint = ui_make_hint(root,
            (s_page_hints[i] != NULL) ? s_page_hints[i] : "");
        /* 通用底图: 开机品牌页与虚拟键盘页除外（F3-1：Wi-Fi 列表页改为与其它页一致，铺同一张底图） */
        if (i != PAGE_OOBE && i != PAGE_KEYBOARD) {
            ui_apply_wallpaper(root, s_pages[i].status, s_pages[i].content, s_pages[i].hint);
        }
        s_build_page = i;   /* 构建期间登记可选行 */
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

    /* 浮层最后建 —— 见上面那段注释（F2-3 走查发现的坑）。 */
    ui_build_overlays(parent);
}

/* ===================== 列表光标 ===================== */

static void ui_cursor_render(ui_page_t page)
{
    if (page < 0 || page >= (int)PAGE_COUNT) {
        return;
    }
    /* 格子页自己渲染高亮 —— 这里**不要**碰 s_items。
       格子页的 s_item_count 可以是 40（34 个省），而 s_items 只有
       UI_MAX_ITEMS(12) 格 —— 越界读到的 label 是野指针，一写就崩。 */
    if (s_grid_cols[page] > 0) {
        return;
    }
    /* 列表页：s_item_count 也不该超过 s_items 的行数（同样的越界坑） */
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

/* ===================== 关机项（doc/02 §3.6 关机契约） ===================== */

/** 改设置页「关机」那一行的文案（行首标记由光标渲染统一补）。 */
static void ui_settings_shutdown_set_text(const char *text)
{
    if (s_item_count[PAGE_SETTINGS] <= UI_SETTINGS_SHUTDOWN_ITEM) {
        return;
    }
    ui_item_t *item = &s_items[PAGE_SETTINGS][UI_SETTINGS_SHUTDOWN_ITEM];
    if (item->label == NULL) {
        return;
    }
    snprintf(item->text, UI_ITEM_TEXT_MAX, "%s", text);
    ui_cursor_render(PAGE_SETTINGS);
}

void ui_pages_settings_shutdown_armed(bool armed)
{
    ui_settings_shutdown_set_text(armed ? "关机（长按确认）" : "关机");
}

void ui_pages_settings_shutdown_status(const char *text)
{
    if (text == NULL) {
        return;
    }
    ui_settings_shutdown_set_text(text);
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
    /* 首页是二维宫格, 不走列表光标 —— 单独复位 */
    if (page == PAGE_HOME) {
        ui_pages_home_reset();
    }
    /* 格子页：滚动行也要复位，否则进页时光标在第 0 格但窗口停在中间 */
    if (s_grid_cols[page] > 0) {
        s_grid_scroll[page] = 0;
        ui_pages_grid_render(page);
    }
}

/* ===================== 番茄钟（doc/03 §五 第 8 页） ===================== */

/** 刷新番茄钟页面上的大字与状态行。 */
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
    if (s_pomo_state == POMO_PAUSED) {
        sub = "已暂停";
    } else if (s_pomo_state == POMO_DONE) {
        sub = "已完成，专注结束";
    } else if (s_pomo_state == POMO_IDLE) {
        sub = "选一个时长";
    } else if (s_pomo_state == POMO_READY) {
        sub = "准备开始";
    }
    lv_label_set_text(s_pomo_sub_label, sub);
}

/*
 * 番茄钟页的**初始化**：时长重置为默认 25、状态 = 「选一个时长」。
 *
 * 时长**不记忆**（产品定 2026-12-08）：每次进页面都是默认 25 分钟。
 * 之前是读 TF 卡上的 settings.json（持久化），现在改成纯内存 ——
 * 用户选了一次就本次生效，下次进来还是 25。
 *
 * ⚠️ 只有**真正进入**番茄钟时才调用（路由层判过来源）；
 * 从数字键盘输完时长回来时**不能**调 —— 那会把刚设好的时长重置回 25。
 */
void ui_pages_pomodoro_reset(void)
{
    s_focus_minutes = UI_DATA_FOCUS_DEFAULT;
    s_pomo_total_ms = (uint32_t)s_focus_minutes * 60000u;
    s_pomo_remain_ms = s_pomo_total_ms;
    /* 进页面是「选一个时长」—— 选完时长才开始跑（产品定 2026-12-08） */
    s_pomo_state = POMO_IDLE;
    s_pomo_tick_ready = false;
    ui_pomodoro_render();
}

void ui_pages_pomodoro_tick(uint32_t now_ms)
{
    if (s_pomo_state != POMO_RUNNING) {
        return;
    }
    if (!s_pomo_tick_ready) {
        /* 首帧只对齐基准，不计时间（暂停/继续后也一样） */
        s_pomo_last_ms = now_ms;
        s_pomo_tick_ready = true;
        return;
    }
    /* 毫秒差值（uint32 回绕安全），不做秒级累加 —— 免得长跑漂移 */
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
        /* 到点出声：只投递请求给音频任务，UI 不阻塞 */
        hal_audio_request_tone(880, 800);
    }
    ui_pomodoro_render();
}

void ui_pages_pomodoro_toggle(void)
{
    switch (s_pomo_state) {
    case POMO_IDLE:
        /* 「准备开始」时短按 = 开始跑（产品定 2026-12-08） */
        s_pomo_state = POMO_RUNNING;
        s_pomo_tick_ready = false;
        break;
    case POMO_RUNNING:
        s_pomo_state = POMO_PAUSED;
        s_pomo_tick_ready = false;
        break;
    case POMO_PAUSED:
        s_pomo_state = POMO_RUNNING;
        s_pomo_tick_ready = false;
        break;
    case POMO_DONE:
        /* 完成后再来一次短按 = 重新开始一轮 */
        s_pomo_remain_ms = s_pomo_total_ms;
        s_pomo_state = POMO_RUNNING;
        s_pomo_tick_ready = false;
        break;
    default:
        break;
    }
    ui_pomodoro_render();
}

/*
 * 选一个预设时长（产品定 2026-12-08）。
 *
 * **正在跑 / 已暂停时不能改时长**（产品原话：「正在跑的时候不要修改时间」）——
 * 改时长意味着重新计时，学生会以为刚才那段专注白费了。
 * 此时直接忽略（返回 false），由路由层决定要不要给一句提示。
 */
bool ui_pages_pomodoro_set_preset(int minutes)
{
    if (!pomo_st_can_set_duration(s_pomo_state)) {
        return false;   /* 跑着/暂停中 —— 锁定时长 */
    }
    minutes = pomo_st_clamp_minutes(minutes);
    s_focus_minutes = minutes;
    s_pomo_total_ms = (uint32_t)minutes * 60000u;
    s_pomo_remain_ms = s_pomo_total_ms;
    ui_pomodoro_render();
    return true;
}


/*
 * 短按：选中光标所在的列表项（产品定 2026-12-08，A2 方案）。
 *
 * 路由层只管「把短按转过来」，具体怎么反应在这里 —— 因为
 * 「选中预设 / 进自定义键盘 / 开始」三件事的判定要看当前状态。
 *
 * 返回值给路由层用：
 *   0 = 已就地处理
 *   1 = 需要进数字键盘（路由层去切页面）
 */
int ui_pages_pomodoro_select_item(int idx)
{
    /* 跑着 / 暂停中 —— 时长锁定（产品定：「正在跑的时候不要修改时间」） */
    if (s_pomo_state == POMO_RUNNING || s_pomo_state == POMO_PAUSED) {
        if (idx == POMO_ITEM_START) {
            ui_pages_pomodoro_toggle();   /* 暂停 / 继续 */
            return 0;
        }
        return 0;   /* 其余项：忽略（时长锁着） */
    }

    switch (idx) {
    case POMO_ITEM_PRESET0:
        ui_pages_pomodoro_set_preset(UI_DATA_FOCUS_PRESETS[0]);
        s_pomo_state = POMO_READY;
        ui_pomodoro_render();
        return 0;
    case POMO_ITEM_PRESET1:
        ui_pages_pomodoro_set_preset(UI_DATA_FOCUS_PRESETS[1]);
        s_pomo_state = POMO_READY;
        ui_pomodoro_render();
        return 0;
    case POMO_ITEM_PRESET2:
        ui_pages_pomodoro_set_preset(UI_DATA_FOCUS_PRESETS[2]);
        s_pomo_state = POMO_READY;
        ui_pomodoro_render();
        return 0;
    case POMO_ITEM_CUSTOM:
        /* 进数字键盘输分钟数（路由层负责切页面） */
        return 1;
    case POMO_ITEM_START:
        /* 「开始」：IDLE 时先得选过时长 */
        if (s_pomo_state == POMO_IDLE) {
            return 0;   /* 还没选时长 —— 什么都不做 */
        }
        s_pomo_remain_ms = s_pomo_total_ms;
        s_pomo_state = POMO_RUNNING;
        s_pomo_tick_ready = false;
        ui_pomodoro_render();
        return 0;
    default:
        break;
    }
    return 0;
}

/*
 * 自定义时长输完（数字键盘确定）—— 落到番茄钟页。
 *
 * minutes <= 0 表示用户没输或输的非法 → 什么都不改。
 */
bool ui_pages_pomodoro_set_custom(int minutes)
{
    if (minutes <= 0) {
        return false;
    }
    if (!ui_pages_pomodoro_set_preset(minutes)) {
        return false;   /* 跑着 —— 锁定 */
    }
    s_pomo_state = POMO_READY;
    ui_pomodoro_render();
    return true;
}

/* 当前时长（分钟）—— 自定义完从键盘回来时用它。 */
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

/* 时长是否被锁定（跑着/暂停中）—— 路由层用它决定要不要提示。 */
bool ui_pages_pomodoro_duration_locked(void)
{
    return pomo_st_duration_locked(s_pomo_state);
}

void ui_pages_pomodoro_stop(void)
{
    s_pomo_state = POMO_IDLE;
    s_pomo_remain_ms = 0;
    s_pomo_tick_ready = false;
    ui_pomodoro_render();
}

/* ===================== 专注时长（番茄钟页内，纯内存不落盘） ===================== */

/*
 * 专注时长：**纯内存，不落盘**（产品定 2026-12-08）。
 *
 * 之前是持久化在 TF 卡 settings.json（进页面读卡、改时长写卡）。
 * 产品明确「不需要记住」—— 选了一次就本次生效，下次进来还是 25 分钟。
 *
 * 所以这一段不再读卡、不再写卡，只保留一个内存值 s_focus_minutes。
 */
int ui_pages_focus_minutes(void)
{
    return s_focus_minutes;
}

/* ===================== 音量 / 屏幕亮度（PAGE_SETTINGS，F9-2） ===================== */

/** 把右侧两个档位标签刷新成当前档位。 */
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

/** 首次用到时才去读卡（读卡要走存储任务，不能在开机路径上干等）。 */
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
    /* 读回来的档位立刻生效（亮度立即可见；音量下一次播报生效） */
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
    /* 音量：HAL 只存档位，**下一次播报**按新档位算增益（所以不用重播）。 */
    hal_audio_set_volume((uint8_t)s_volume_level);
    /* 落盘：原子写 + .bak 自愈（doc/04 §2.3），读-改-写不碰其它字段 */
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
    /* 亮度：立即可见 */
    hal_display_set_backlight((uint8_t)s_brightness_level);
    ui_data_device_levels_set(s_volume_level, s_brightness_level);
    ui_levels_refresh_labels();
}

/* ===================== 首页今日课程（读 /config/schedule.json） ===================== */

/** 星期几（中文）。入参是公历日期。 */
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
    /* 读不到课表 = 当天没课 —— 整块不显示, 不占位。 */
    if (rc != UI_DATA_OK || count == 0) {
        lv_obj_add_flag(s_home_sched_title, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_home_sched_body, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    snprintf(buf, sizeof(buf), "今天 %s", ui_weekday_cn(&today));
    lv_label_set_text(s_home_sched_title, buf);

    /* 每行一节课: 「第N节 科目」 —— N 是课表里的真实节次, 不是枚举序号 */
    size_t pos = 0;
    uint32_t i;
    int n;
    for (i = 0; i < count && i < 4 && pos < sizeof(buf); i++) {
        /* 节次：课表里写了真实节次就用它；没写就按顺序数（避免「第0节」） */
        unsigned per = (lessons[i].period > 0) ? lessons[i].period : (i + 1);
        n = snprintf(buf + pos, sizeof(buf) - pos, "%s第%u节 %s",
                     (i == 0) ? "" : "\n", per, lessons[i].subject);
        if (n <= 0) {
            break;
        }
        pos += (size_t)n;
    }
    if (count > 4 && pos < sizeof(buf)) {
        snprintf(buf + pos, sizeof(buf) - pos, "\n……");
    }
    lv_label_set_text(s_home_sched_body, buf);

    lv_obj_clear_flag(s_home_sched_title, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_home_sched_body, LV_OBJ_FLAG_HIDDEN);
}

/* ===================== 天气与城市（doc/05 §5.2） ===================== */

/**
 * 刷新设置页「所在城市」右侧的值。
 *
 * `zh` 是给用户看的中文名（候选表里的那一列）；没设置过时传 NULL → 显示「未设置」。
 */
void ui_pages_set_city_label(const char *zh)
{
    if (s_city_value_label == NULL) {
        return;
    }
    lv_label_set_text(s_city_value_label, (zh != NULL && zh[0] != '\0') ? zh : "未设置");
}

/* ===================== 书架与阅读页（doc/07） ===================== */

/* ===================== 阅读护栏：进度表与配置读写 ===================== */

/**
 * 读 /records/bookmarks.json；主文件坏了就退回 .bak（doc/07 §2.3 的自愈路径）。
 *
 * 只走 ui_data（存储任务请求/应答）—— UI 任务不碰 SPI（doc/02 §4.2）。
 */
static void ui_book_load_marks(void)
{
    uint32_t n1 = 0;
    uint32_t n2 = 0;

    s_bookmarks_buf[0] = '\0';
    s_bookmarks_bak_buf[0] = '\0';
    int r1 = ui_data_read_text(UI_DATA_PATH_BOOKMARKS, s_bookmarks_buf,
                               (uint32_t)sizeof(s_bookmarks_buf), &n1);
    int r2 = ui_data_read_text(UI_DATA_PATH_BOOKMARKS_BAK, s_bookmarks_bak_buf,
                               (uint32_t)sizeof(s_bookmarks_bak_buf), &n2);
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
        /* 两份都不可用：当作没有进度（不编造） */
        json = "";
        len = 0;
    }
    ui_bookmarks_parse(json, len, &s_bookmarks);
    if (s_bookmarks.schema_version == 0) {
        s_bookmarks.schema_version = 1;
    }
    s_bookmarks_loaded = true;
}

/** 读护栏配置（/config/profile.json）；读不到就用默认值（22:00 / 06:30 / 45 分钟）。 */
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

/** 把进度表写回 /records/bookmarks.json（原子写：.tmp → .bak → 改名，doc/04 §2.3）。 */
static void ui_book_save_marks(void)
{
    int n = ui_bookmarks_format(&s_bookmarks, s_bookmarks_out, sizeof(s_bookmarks_out));
    if (n <= 0) {
        return;
    }
    ui_data_write_text(UI_DATA_PATH_BOOKMARKS, s_bookmarks_out, (uint32_t)n);
}

/** 记下当前这本书的进度并落盘（翻页停顿即自动保存 → 下次打开秒回原位）。 */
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

/**
 * 关机前把会话状态落盘：阅读进度 + 当日阅读时长（doc/07 §2.3 / §2.4）。
 *
 * 写盘走 ui_data_* 队列 → Core 0 存储任务完成（UI 核不碰 TF 卡，doc/02 §4.1）。
 */
void ui_pages_save_session_state(void)
{
    if (!s_bookmarks_loaded) {
        ui_book_load_marks();
    }
    ui_book_save_progress();
}

/** 跨日清零（doc/07 §2.4）：日期变了就把当日已读秒数清零。 */
static void ui_book_daily_rollover_check(void)
{
    char today[UI_DATA_MAX_DATE_STR];

    if (ui_data_today_str(today, sizeof(today)) != UI_DATA_OK) {
        return;   /* 没校时：不动计数器，也不编日期 */
    }
    if (ui_book_daily_rollover(&s_bookmarks, today)) {
        ui_book_save_marks();
    }
}

/** 把偏移对齐到 UTF-8 字符首字节（doc/07 §3.2：绝不切坏多字节字符）。 */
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
    if (!s_book_guard_loaded) {
        ui_book_load_guard();
    }
    ui_book_daily_rollover_check();

    /* 宵禁：跨午夜区间按 now >= start || now < end 判（doc/07 §2.4） */
    if (ui_data_local_minutes(&now_min) == UI_DATA_OK &&
        ui_book_curfew_active(&s_book_guard.curfew, now_min)) {
        ui_pages_set_book_locked_text("该休息啦", "现在是阅读休息时段\n明早再来读书吧");
        return false;
    }

    /* 每日课外阅读时长上限 */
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
        s_reader_tick_last_ms = now_ms;   /* 暂停：不累计 */
        return;
    }
    uint32_t delta = now_ms - s_reader_tick_last_ms;
    s_reader_tick_last_ms = now_ms;
    if (delta > 2000u) {
        return;   /* 停顿或休眠后醒来：不补计 */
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
    ui_book_save_progress();   /* 退出阅读页也保存进度与当日时长 */
}

/** 重画书架光标标记。 */
static void ui_bookshelf_render_cursor(void)
{
    int i;
    for (i = 0; i < s_book_count; i++) {
        if (s_book_labels[i] == NULL) {
            continue;
        }
        /* 显示名去掉 .txt 后缀（文件名本体要带后缀，正文路径靠它） */
        char shown[UI_DATA_MAX_NAME + 1];
        size_t dn = strlen(s_book_names[i]);
        if (dn > 4 && strcmp(s_book_names[i] + dn - 4, ".txt") == 0) {
            dn -= 4;
        }
        memcpy(shown, s_book_names[i], dn);
        shown[dn] = '\0';
        char buf[UI_DATA_MAX_NAME + 4];
        snprintf(buf, sizeof(buf), "%s%s", (i == s_book_cursor) ? "> " : "  ", shown);
        lv_label_set_text(s_book_labels[i], buf);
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
    memset(s_book_labels, 0, sizeof(s_book_labels));
    memset(s_book_subs, 0, sizeof(s_book_subs));

    lv_obj_t *title = ui_make_title(content, "我的书架");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

    /* 内容区右上：今日剩多少分（模拟屏 PAGE_BOOKSHELF 同一位置） */
    lv_obj_t *quota = ui_make_label(content, "", false);
    lv_obj_set_width(quota, 150);
    lv_obj_set_style_text_align(quota, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align(quota, LV_ALIGN_TOP_RIGHT, 0, 4);
    s_bookshelf_quota_label = quota;

    /* 进度表与护栏配置：书架要显示每本书的实时进度、今天还能读多久 */
    ui_book_load_marks();
    if (!s_book_guard_loaded) {
        ui_book_load_guard();
    }

    ui_data_file_t files[UI_DATA_MAX_FILES];
    uint32_t count = 0;
    int rc = ui_data_list_files(UI_DATA_DIR_BOOKS, files, UI_DATA_MAX_FILES, &count);
    if (rc != UI_DATA_OK) {
        lv_obj_t *empty = ui_make_label(content, "暂时读不到内容", false);
        lv_obj_align(empty, LV_ALIGN_CENTER, 0, 0);
        return;
    }

    uint32_t i;
    for (i = 0; i < count && s_book_count < UI_MAX_BOOKS; i++) {
        const char *name = files[i].name;
        size_t n = strlen(name);
        if (n < 5 || strcmp(name + n - 4, ".txt") != 0) {
            continue;   /* 只列正文，.toc 是配套目录 */
        }
        snprintf(s_book_names[s_book_count], UI_DATA_MAX_NAME, "%s", name);
        s_book_sizes[s_book_count] = files[i].size;
        char sub[24];
        int pct = -1;
        int idx = ui_bookmarks_find(&s_bookmarks, name);
        if (idx >= 0) {
            uint32_t total = files[i].size;
            if (total == 0) {
                total = s_bookmarks.items[idx].total_bytes;
            }
            /* 实时重算进度，绝不信 JSON 里的 percent（doc/07 §2.3） */
            pct = ui_book_progress_percent(s_bookmarks.items[idx].offset, total);
        }
        if (pct > 0) {
            snprintf(sub, sizeof(sub), "%d%%", pct);
        } else {
            snprintf(sub, sizeof(sub), "未读");
        }
        lv_obj_t *row = ui_make_list_item_ex2(content, "  ", sub,
                                              &s_book_labels[s_book_count],
                                              &s_book_subs[s_book_count]);
        lv_obj_align(row, LV_ALIGN_TOP_LEFT, 0, 44 + s_book_count * 40);
        /* F7-3：书名也用阅读字库（书名可能是生僻字） */
        ui_use_reading_font(s_book_labels[s_book_count]);
        s_book_count++;
    }

    /* 内容区右上：今天还能读多久（doc/07 §4.1） */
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
        lv_obj_align(empty, LV_ALIGN_CENTER, 0, 0);
        return;
    }
    ui_bookshelf_render_cursor();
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
    ui_bookshelf_render_cursor();
    return c;
}

/**
 * 流式扫一遍同名 .toc（每行「章节标题|起始字节偏移量」，doc/07 §2.2）。
 *
 * 只记两样：每章在正文里的字节偏移 + 每章在 .toc 里的行首位置。
 * 章节标题**不常驻内存** —— 显示哪一页，才把那几行按位置读回来
 * （doc/07 §4.2 ④「每页显示 8 章，流式局部读取」）。
 *
 * 异常行整行丢弃（doc/07 §6 第 3 条）：无分隔符 / 标题为空 / 偏移量非十进制整数 /
 * 偏移量越过正文末尾；标题本身含 '|' 竖线照样能解析。
 */
static void ui_reader_load_toc(void)
{
    s_chapter_count = 0;
    /* 先清掉上一本的「标题不缩进」例外表 —— 下面有两个早退路径
       （.toc 缺失），不清的话会拿上一本的偏移来判。 */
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
    uint32_t line_start = 0;   /* 当前行在 .toc 里的起始字节 */
    uint32_t line_len = 0;
    bool line_over = false;    /* 行过长 → 整行丢弃 */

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
    /* 章节标题是**顶格**的（中文排版：标题不缩进）——
       把它们的正文偏移告诉数据层，排版时跳过缩进。 */
    ui_data_set_no_indent_offsets(s_chapter_offsets, s_chapter_count);
}

/**
 * 读回某一章的标题（按需从 .toc 读那一行，标题不常驻内存）。
 * 读不到就返回空串 —— 该章仍可跳转，只是没有名字。
 */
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

/** 当前所在章节标题（没有目录则返回空串）。 */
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

/** 渲染当前页 + 状态栏进度。 */
static int ui_reader_render(void)
{
    if (s_reader_body == NULL) {
        return -1;
    }
    /* 缓冲要多留出缩进的位置：一页 14 行，每行最多加 9 个空格 = 126 字节。 */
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

    if (s_reader_progress_label != NULL) {
        /* 实时重算进度，绝不信 JSON 里的 percent（doc/07 §2.3） */
        int pct = ui_book_progress_percent(s_reader_offset, s_reader_size);
        char sbuf[64];
        const char *chapter = ui_current_chapter_title();
        if (chapter[0] != '\0') {
            snprintf(sbuf, sizeof(sbuf), "%s · 已读 %d%%", chapter, pct);
        } else {
            snprintf(sbuf, sizeof(sbuf), "已读 %d%%", pct);
        }
        lv_label_set_text(s_reader_progress_label, sbuf);
    }
    return 0;
}

int ui_pages_bookshelf_open_selected(void)
{
    if (s_book_cursor < 0 || s_book_cursor >= s_book_count) {
        return -1;
    }
    snprintf(s_reader_path, sizeof(s_reader_path), "%s/%s", UI_DATA_DIR_BOOKS,
             s_book_names[s_book_cursor]);
    /*
     * 段落首行缩进两字（中文排版）。
     *
     * 缩进串为什么是 9 个**半角**空格而不是 2 个全角空格（U+3000）：
     *   阅读字库（GB2312 全集那 6931 个字形）里**没有 U+3000** ——
     *   放进去渲染出来宽度是 0，等于没缩进。
     *   而半角空格 U+0020 的字宽是 43/16 px ≈ 2.69px，
     *   9 个 ≈ 24.2px ≈ 两个全角字（12px × 2）—— 视觉上就是「缩进两字」。
     */
    ui_data_set_para_indent("         ");
    s_reader_offset = 0;
    s_reader_consumed = 0;
    s_reader_history_count = 0;
    s_reader_size = 0;
    ui_data_file_size(s_reader_path, &s_reader_size);
    ui_reader_load_toc();

    /* 恢复上次进度：每本书只维护**唯一最新进度**（翻页停顿即自动保存） */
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
    ui_book_save_progress();   /* 翻页后自动保存进度 */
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
    ui_book_save_progress();   /* 翻页后自动保存进度 */
}

/* ===================== 阅读子页：菜单 / 章节目录 / 百分比定位（doc/07 §4.2 ③④⑤） =====================
 *
 * 三个子页共用一套结构：进页重建 → 手势改状态 → 再重建。
 *   PAGE_BOOK_MENU  快捷菜单（目录 / 百分比定位 / 亮度 / 返回书架）
 *   PAGE_BOOK_TOC   章节目录（8 章一页，左右翻页，短按跳章）
 *   PAGE_BOOK_JUMP  百分比定位（左右 ±1%，上下 ±10%，短按确认跳转）
 * 跳转落点一律走 ui_data_percent_to_offset() + UTF-8 首字节对齐（doc/07 §3.4）。
 * ================================================================================== */

/** 菜单页重建（doc/07 §4.2 ③）。 */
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
        char line[96];   /* 前缀 2 字节 + text 最多 63 字节 + 结尾 */
        snprintf(line, sizeof(line), "%s%s", (i == s_book_menu_sel) ? "> " : "  ", text);
        lv_obj_t *row = ui_make_label(content, line, false);
        lv_obj_align(row, LV_ALIGN_TOP_LEFT, 0, 56 + i * 40);
    }
}

/** 把可能落在字符中间的偏移对齐到该字符的首字节（doc/07 §3.4）。 */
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

/** 跳到正文的某个字节偏移：对齐 → 重画 → 存进度。返回新偏移，失败返回 -1。 */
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
    s_reader_history_count = 0;   /* 跳走后旧页起点栈作废 */
    s_reader_consumed = 0;
    ui_reader_render();
    ui_book_save_progress();
    return (int)aligned;
}

/** 按页读回章节标题（标题不常驻内存，只留当前页 8 个）。 */
static void ui_book_toc_load_page_titles(int page)
{
    memset(s_toc_titles, 0, sizeof(s_toc_titles));
    int first = page * UI_TOC_PER_PAGE;
    if (first >= s_chapter_count) {
        s_toc_page_cached = page;
        return;
    }
    /* 一次范围读回本页的整段行，再逐行判定 —— 避免每章一次读 */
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
            break;   /* 末行不完整 → 不解析 */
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

/** 目录页重建（doc/07 §4.2 ④）。 */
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
        char line[64];
        snprintf(line, sizeof(line), "%s%s", (idx == s_book_toc_sel) ? "> " : "  ",
                 s_toc_titles[i]);
        lv_obj_t *row = ui_make_label(content, line, false);
        lv_obj_align(row, LV_ALIGN_TOP_LEFT, 0, 56 + i * 40);
        ui_use_reading_font(row);   /* F7-3：章节名用阅读字库 */
    }
}

/** 百分比定位页重建（doc/07 §4.2 ⑤）。 */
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

    /* F7-1：确定值进度条。
     * 旧实现是用字符画的假进度条（"█" 填充 + "░" 空位）。
     * "░"(U+2591) 在 12px 位图字体里是斜向抖出来的点阵，渲染出来像
     * LVGL 的 indeterminate 斜线纹 —— 看着像坏掉，实际是字形选择的问题。
     * 现在换成真正的 lv_bar（固件与 host 共用同一份 lv_conf，LV_USE_BAR=1），
     * 填充比例 = 目标百分比，与上方百分比文案严格一致。
     * LV_ANIM_OFF：不走动画，保证 golden 逐像素回归可复现。 */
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
    ui_center_label(hint);   /* X-1：操作说明居中 */
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 175);
    lv_obj_t *hint2 = ui_make_label(content, "短按确认跳转", false);
    ui_center_label(hint2);   /* X-1：操作说明居中 */
    lv_obj_align(hint2, LV_ALIGN_TOP_MID, 0, 200);
}

/* ---------- 三个子页的公开操作（ui_router 依此分发手势） ---------- */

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
    /* 换页 → 重新读回这一页的标题 */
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

/*
 * 顶栏三格（doc/03 §二 骨架 + §10 顶栏口径）：
 *   左 = 天气，中 = Wi-Fi 连接状态，右 = 电量百分比。
 *
 * 三格**对所有页面是同一份内容** —— 天气来自服务端心跳，Wi-Fi 与电量来自设备自身，
 * 都不是页面级信息。页面自己的信息（今日剩多少分 / 读到哪了）画在内容区。
 *
 * 这里缓存一份内容，写入时只刷真正变了的格子：LVGL 每次 set_text 都会重排文字，
 * 顶栏每页各有一份，18 页一起刷没有必要。
 */
static char s_status_weather[64];
static char s_status_wifi[48];
static char s_status_battery[16];
static bool s_status_battery_warn = false;

/** 把三格写进一个页面的顶栏。 */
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
        lv_label_set_text(w->status_right_label, s_status_battery);
        lv_obj_set_style_text_color(w->status_right_label,
                                    s_status_battery_warn ? UI_C_WARN : UI_C_TEXT, 0);
    }
}


/**
 * 写顶部状态栏三格（天气 / Wi-Fi / 电量）。
 *
 * 内容对所有页面一致，所以一次写入全部页面 —— 切页时不用再补写。
 * 三格都没变就直接返回（不重排文字）。
 */
void ui_pages_set_status(const char *weather, const char *wifi, int battery_pct)
{
    char bat[16];
    const char *w = (weather != NULL) ? weather : "";
    const char *f = (wifi != NULL) ? wifi : "";
    bool warn;

    /* 电量格与模拟屏同格式：[85%]；低于 15% 转告警色 */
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
    /* F9-4：设置页「电池与省电」右侧的电量跟着一起更新。 */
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

    int i;
    for (i = 0; i < PAGE_COUNT; i++) {
        if (i == PAGE_OOBE) {
            continue;   /* 引导页是整屏品牌图，顶栏让位（与模拟屏一致） */
        }
        ui_status_write(&s_pages[i]);
    }
    for (i = 0; i < PAGE_BOOK_COUNT - PAGE_BOOKSHELF; i++) {
        ui_status_write(&s_book_pages[i]);
    }
}


/* ===================== 解析结果页 ===================== */

/**
 * 语音状态行刷新（F4-4）。
 *
 * 状态行在**底部菜单上方**；状态行出现时把上面的反问文案上移一行，
 * 两行不重叠。状态回到 NONE 时反问文案落回原位、状态行清空 ——
 * 「播完就清掉」，不在屏幕上留痕迹。
 *
 * 文案用的字都在主字库里（tools/font_charset.txt）—— 缺字形会渲成方块。
 */
static void ui_solve_voice_apply(void)
{
    if (s_solve_voice == NULL) {
        return;
    }
    const char *text = "";
    int qy = UI_SOLVE_QUESTION_Y;
    switch (s_voice_state) {
    case UI_VOICE_STATE_FETCHING:
        text = "正在获取语音";
        break;
    case UI_VOICE_STATE_PLAYING:
        text = "正在播报";
        break;
    case UI_VOICE_STATE_FAILED:
        text = "语音获取失败，请稍后重试";
        break;
    case UI_VOICE_STATE_NONE:
    default:
        text = "";
        break;
    }
    if (text[0] != '\0') {
        qy = UI_SOLVE_QUESTION_Y - UI_SOLVE_LINE_H;
    }
    lv_label_set_text(s_solve_voice, text);
    if (s_solve_question != NULL) {
        lv_obj_align(s_solve_question, LV_ALIGN_BOTTOM_LEFT, 0, qy);
    }
}

void ui_pages_set_voice_status(int state)
{
    if (state < UI_VOICE_STATE_NONE || state > UI_VOICE_STATE_FAILED) {
        state = UI_VOICE_STATE_NONE;
    }
    s_voice_state = state;
    ui_solve_voice_apply();
}

/* ============================================================
 * 解析结果页正文（F4-3：按 Markdown 渲染）
 *
 * 一块 = Markdown 的一行：
 *   - H1 → 20 号字；H2/H3 → 16 号字；正文 / 列表 → 12 号字（不新增字号）
 *   - 列表项缩进 14px，前面加项目符号（无序「· 」/ 有序「N. 」）
 *   - 整行加粗 → 用主色（没有加粗字重，字号只有 12/16/20 三套）
 *   - 空行 → 段间距 7px（不占标签）
 *
 * 长句会折行 → 摆下一块之前先量这一块的实际高度（lv_obj_update_layout）。
 * ============================================================ */

static void ui_solve_render(void)
{
    int i;
    if (s_solve_labels[0] == NULL) {
        return;   /* 页面还没建（不该发生，但别碰野指针） */
    }
    /* 先全清空 */
    for (i = 0; i < UI_SOLVE_LINES; i++) {
        lv_obj_add_flag(s_solve_labels[i], LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_solve_labels[i], "");
    }

    int y = 0;
    int slot = 0;
    int shown = 0;
    int b = s_solve_block;
    while (b < (int)s_solve_doc.count && slot < UI_SOLVE_LINES) {
        const md_line_t *ln = &s_solve_doc.lines[b];
        b++;
        if (ln->style == MD_STYLE_BLANK) {
            /* 空行 = 段间距（不占标签） */
            if (y + UI_SOLVE_GAP >= UI_SOLVE_VIEW_H) {
                break;
            }
            y += UI_SOLVE_GAP;
            continue;
        }

        /* 正文默认走**阅读字库**（与翻卡页、电子书同一套）。
           这一页装的是模型生成的数学讲解，里面有 ① ² √ ∠ 等符号，
           界面字库（界面文案那几百字）里没有 → 用界面字库会显示成方块。
           注意：这里每行都会 lv_obj_set_style_text_font() 重新设字体，
           所以**必须在渲染时选阅读字库**，建标签时设的会被这一行覆盖掉。
           阅读字库自带 fallback（s_font_ui12），它没有的字回落界面字库。 */
        lv_font_t *font = &s_font_read12;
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
            prefix = "· ";     /* 字库里没有「•」，用已有的「·」 */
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
            color = UI_C_ACCENT;   /* 没有加粗字重 → 用主色区分 */
        }
        snprintf(s_solve_line, sizeof(s_solve_line), "%s%s",
                 prefix, s_solve_md + ln->text_off);

        lv_obj_t *lb = s_solve_labels[slot];
        lv_obj_clear_flag(lb, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_text_font(lb, font, 0);
        lv_obj_set_style_text_color(lb, color, 0);
        lv_obj_set_width(lb, UI_SOLVE_BODY_W - indent);
        lv_label_set_text(lb, s_solve_line);
        lv_obj_align(lb, LV_ALIGN_TOP_LEFT, indent, 36 + y);

        /* 量实际高度（长句折行 → 下一块要往下让） */
        lv_obj_update_layout(lb);
        int h = lv_obj_get_height(lb);
        if (h < UI_SOLVE_LINE_H) {
            h = UI_SOLVE_LINE_H;
        }
        y += h;
        slot++;
        shown++;
        if (y >= UI_SOLVE_VIEW_H) {
            break;
        }
    }
    s_solve_shown = shown;
}

/** 解析正文并渲染（AI 回答来了 / 页面建好时都走这里）。 */
static void ui_solve_set_body(const char *markdown)
{
    snprintf(s_solve_text, sizeof(s_solve_text), "%s", (markdown != NULL) ? markdown : "");
    s_solve_doc.count = 0;
    (void)md_parse_str(s_solve_text, s_solve_md, sizeof(s_solve_md), &s_solve_doc);
    s_solve_block = 0;
    ui_solve_render();
}

void ui_pages_set_solve_result(const char *markdown, const char *question)
{
    ui_solve_set_body(markdown);
    if (s_solve_question != NULL) {
        lv_label_set_text(s_solve_question, (question != NULL) ? question : "还有哪里没想明白？");
    }
    /* 新的一份回答 = 上一次的语音状态作废（清掉，别留着旧提示） */
    s_voice_state = UI_VOICE_STATE_NONE;
    ui_solve_voice_apply();
}

bool ui_pages_solve_scroll(int delta)
{
    int total = (int)s_solve_doc.count;
    if (total <= 0) {
        return false;
    }
    /* 滚到底 = 最后一块能看见（**按块计数**，F4-3） */
    int max_scroll = total - s_solve_shown;
    if (max_scroll < 0) {
        max_scroll = 0;
    }
    int next = s_solve_block + delta;
    if (next < 0) {
        next = 0;
    }
    if (next > max_scroll) {
        next = max_scroll;
    }
    if (next == s_solve_block) {
        return false;
    }
    s_solve_block = next;
    ui_solve_render();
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
