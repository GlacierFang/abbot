// ui_voice_chat.cpp —— 语音问答页的对话式界面
//
// 职责：
//   1) 攒对话（学生问 + 助手答），最多 UI_VOICE_CHAT_MAX_TURNS 轮；
//   2) 渲染成一屏一屏的块（长回答可上下翻）；
//   3) 攒出**多轮上下文**，下一轮提问时随请求发给云端 ——
//      「那第二步呢」这类追问才接得上话。
//
// 内存：对话文本放 PSRAM（heap_caps_malloc）—— 内部 RAM 在这台设备上
// 已经被字体/字库/卡片占了不少，对话文本不参与内存在意留给它。
//
// 线程：只在 UI 核（Core 1）里被调用 —— LVGL 对象只能在 UI 核碰。

#include "ui_voice_chat.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <string.h>

#include "ui_markdown.h"
#include "ui_pages.h"
#include "voice_buf.h"

namespace {

/* ---------- 排版常量 ---------- */
constexpr lv_coord_t kBodyW = 296;       /* 正文宽（内容区 304 - 边距） */
constexpr lv_coord_t kLineH = 14;       /* 12 号字行高 */
constexpr lv_coord_t kGap = 7;          /* 空行段间距 */
constexpr lv_coord_t kIndent = 14;      /* 列表项缩进 */
constexpr lv_coord_t kTop = 40;         /* 正文起点（标题之下） */
constexpr int kLinesPerScreen = 18;     /* 一屏行数 */
constexpr lv_coord_t kViewH = kLinesPerScreen * kLineH;   /* 视口高 252 */

/* ---------- 对话记录 ---------- */
struct Turn {
    char q[UI_VOICE_CHAT_MSG_MAX];  /* 学生问 */
    char a[UI_VOICE_CHAT_MSG_MAX];  /* 助手答 */
};

Turn *g_turns = nullptr;           /* PSRAM 里的对话数组 */
int g_turn_count = 0;              /* 当前有几轮 */
int g_turn_head = 0;               /* 环形起点 */
int g_lines_total = 0;             /* 全部内容一共多少行 */
int g_scroll_line = 0;             /* 滚动：第一个可见行 */

char *g_render_buf = nullptr;      /* 渲染用的拼行缓冲（PSRAM） */
char *g_md_buf = nullptr;          /* md_parse 的输出缓冲（PSRAM） */
char *g_bubble_buf = nullptr;      /* 单气泡拼文本缓冲（PSRAM） */
md_doc_t g_doc = {};

/* ---------- 页面对象 ---------- */
lv_obj_t *g_body = nullptr;         /* 正文容器（可滚动） */
lv_obj_t *g_status = nullptr;      /* 状态行（正在思考…） */
lv_obj_t *g_input = nullptr;       /* 底部「短按说话」提示 */

/*
 * 字体：**必须**用阅读字库（GB2312 全集）。
 *
 * 对话内容全是模型生成的中文 + 数学符号（① ² √ ∠），
 * 界面字库（界面文案那几百字）里根本没有这些字 → 用它会满屏方块。
 * ui_pages_read_font() 给的就是阅读字库（和解题步骤页同一个）。
 */

constexpr size_t kTurnStride = sizeof(Turn);
constexpr size_t kMsgBytes = UI_VOICE_CHAT_MSG_MAX;
constexpr size_t kRenderBytes =
    (size_t)UI_VOICE_CHAT_MSG_MAX * 2 * UI_VOICE_CHAT_MAX_TURNS + 256;

bool ensure_mem()
{
    if (g_turns == nullptr) {
        g_turns = (Turn *)heap_caps_malloc(kTurnStride * UI_VOICE_CHAT_MAX_TURNS,
                                           MALLOC_CAP_SPIRAM);
        if (g_turns == nullptr) {
            return false;
        }
        memset(g_turns, 0, kTurnStride * UI_VOICE_CHAT_MAX_TURNS);
    }
    if (g_render_buf == nullptr) {
        g_render_buf = (char *)heap_caps_malloc(kRenderBytes, MALLOC_CAP_SPIRAM);
        if (g_render_buf == nullptr) {
            return false;
        }
    }
    if (g_md_buf == nullptr) {
        g_md_buf = (char *)heap_caps_malloc(kRenderBytes, MALLOC_CAP_SPIRAM);
        if (g_md_buf == nullptr) {
            return false;
        }
    }
    if (g_bubble_buf == nullptr) {
        g_bubble_buf = (char *)heap_caps_malloc(kRenderBytes, MALLOC_CAP_SPIRAM);
        if (g_bubble_buf == nullptr) {
            return false;
        }
    }
    return true;
}

/* 把一段 UTF-8 文本按字节上限截断（不切半个汉字）。 */
size_t trim_utf8(const char *src, char *dst, size_t cap)
{
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        /* 回退到 UTF-8 字符边界 */
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
    return n;
}

Turn *turn_at(int i)
{
    if (g_turns == nullptr || i < 0 || i >= g_turn_count) {
        return nullptr;
    }
    int idx = (g_turn_head + i) % UI_VOICE_CHAT_MAX_TURNS;
    return &g_turns[idx];
}

/* 把整段对话铺成**渲染行**（每行一条：前缀 + 正文）。 */
void rebuild_lines()
{
    if (!ensure_mem()) {
        g_lines_total = 0;
        return;
    }
    g_render_buf[0] = '\0';
    size_t used = 0;
    g_lines_total = 0;

    for (int i = 0; i < g_turn_count; i++) {
        Turn *t = turn_at(i);
        if (t == nullptr) {
            continue;
        }
        if (t->q[0] != '\0') {
            /* 安全追加：返回**真正写入**的字节数（snprintf 的返回值是「本应写入」，
             * 截断时也返回全量 —— 拿它当已写长度会让 used 越界，下一次
             * kRenderBytes - used 下溢，直接把 PSRAM 缓冲写穿）。 */
            size_t wrote = voice_buf_append_line(g_render_buf, kRenderBytes, used,
                                                 "\x01你：", t->q);
            used += wrote;
            if (wrote > 0) {
                g_lines_total++;
            }
        }
        if (t->a[0] != '\0') {
            size_t wrote = voice_buf_append_line(g_render_buf, kRenderBytes, used,
                                                 "\x02" "Abbot：", t->a);
            used += wrote;
            if (wrote > 0) {
                g_lines_total++;
            }
        }
        /* 轮与轮之间空一行 —— 原来问句和答句紧贴着排，眼睛分不清换人了 */
        if (used + 1 < kRenderBytes) {
            g_render_buf[used++] = '\n';
            g_render_buf[used] = '\0';
        }

        /* 缓冲写满了就别再拼了（后面几轮没有空间） */
        if (used >= kRenderBytes - 1) {
            break;
        }
    }
    if (used >= kRenderBytes) {
        used = kRenderBytes - 1;
    }
    g_render_buf[used] = '\0';

    /* 解析成块（每块一行）。前缀标记在渲染时还原成样式。 */
    g_doc.count = 0;
    (void)md_parse_str(g_render_buf, g_md_buf, kRenderBytes, &g_doc);
}

/* 重画一屏。
 *
 * 气泡式：学生提问靠右（浅绿底），Abbot 回答靠左（浅灰蓝底）。
 * 长回答不再按「块数」截断 —— 全部铺进容器，容器自己滚动。
 */
static void emit_bubble(bool is_q, const char *text, int *y)
{
    const lv_coord_t bubble_w = is_q ? 232 : 272;
    lv_obj_t *lb = lv_label_create(g_body);
    lv_obj_set_width(lb, bubble_w);
    lv_label_set_long_mode(lb, LV_LABEL_LONG_WRAP);
    lv_label_set_text(lb, text);
    lv_obj_set_style_text_font(lb, ui_pages_read_font(), 0);
    lv_obj_set_style_text_align(lb, is_q ? LV_TEXT_ALIGN_RIGHT : LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_color(lb, lv_color_hex(is_q ? 0x14532d : 0x1f2933), 0);
    lv_obj_set_style_bg_opa(lb, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(lb, lv_color_hex(is_q ? 0xdcfce7 : 0xeef2f7), 0);
    lv_obj_set_style_radius(lb, 10, 0);
    lv_obj_set_style_pad_all(lb, 6, 0);
    lv_obj_align(lb, is_q ? LV_ALIGN_TOP_RIGHT : LV_ALIGN_TOP_LEFT, 0, *y);
    lv_obj_update_layout(lb);
    int h = lv_obj_get_height(lb);
    if (h < kLineH) {
        h = kLineH;
    }
    *y += h + 4;
}

/* 每条消息一个气泡：同一发言人的多个 md 段落合进同一个 label（段间换行）。 */
void render_screen()
{
    if (g_body == nullptr || g_bubble_buf == nullptr) {
        return;
    }
    lv_obj_clean(g_body);
    int y = 0;
    bool last_is_q = false;
    bool have = false;
    bool cur_q = false;
    size_t used = 0;
    g_bubble_buf[0] = 0;
    for (int b = 0; b < g_doc.count; b++) {
        const md_line_t *ln = &g_doc.lines[b];
        if (ln->style == MD_STYLE_BLANK) {
            if (have && used + 1 < kRenderBytes) {
                g_bubble_buf[used++] = (char)10;
                g_bubble_buf[used] = 0;
            }
            continue;
        }
        const char *text = g_md_buf + ln->text_off;
        bool is_q = last_is_q;
        if (text[0] == (char)1 || text[0] == (char)2) {
            is_q = (text[0] == (char)1);
            text++;
        }
        last_is_q = is_q;
        if (have && is_q != cur_q) {
            emit_bubble(cur_q, g_bubble_buf, &y);
            used = 0;
            g_bubble_buf[0] = 0;
        }
        have = true;
        cur_q = is_q;
        size_t tlen = strlen(text);
        if (used > 0 && used + 1 < kRenderBytes) {
            g_bubble_buf[used++] = (char)10;
        }
        if (used + tlen >= kRenderBytes) {
            tlen = kRenderBytes - used - 1;
        }
        memcpy(g_bubble_buf + used, text, tlen);
        used += tlen;
        g_bubble_buf[used] = 0;
    }
    if (have) {
        emit_bubble(cur_q, g_bubble_buf, &y);
    }
    if (y > kViewH) {
        lv_obj_clear_flag(g_body, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(g_body, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_scroll_dir(g_body, LV_DIR_VER);
        lv_obj_set_scrollbar_mode(g_body, LV_SCROLLBAR_MODE_OFF);
        lv_obj_scroll_to_y(g_body, -(y - kViewH), LV_ANIM_OFF);
    } else {
        lv_obj_clear_flag(g_body, LV_OBJ_FLAG_SCROLLABLE);
    }
}

}  // namespace

extern "C" {

void ui_voice_chat_add_question(const char *text)
{
    if (text == nullptr || text[0] == '\0') {
        return;   /* 没听清就不显示空问句 */
    }
    if (!ensure_mem()) {
        return;
    }
    /* 追加到最后一轮（还没答完的那一轮） */
    Turn *t = nullptr;
    if (g_turn_count == 0) {
        t = &g_turns[0];
        g_turn_head = 0;
        g_turn_count = 1;
    } else {
        int idx = (g_turn_head + g_turn_count - 1) % UI_VOICE_CHAT_MAX_TURNS;
        t = &g_turns[idx];
        /* 上一轮已经答完 → 这一问是新的一轮 */
        if (t->a[0] != '\0') {
            if (g_turn_count >= UI_VOICE_CHAT_MAX_TURNS) {
                /* 满了：丢最老的一轮，环形前进 */
                g_turn_head = (g_turn_head + 1) % UI_VOICE_CHAT_MAX_TURNS;
                g_turn_count--;
            }
            idx = (g_turn_head + g_turn_count) % UI_VOICE_CHAT_MAX_TURNS;
            t = &g_turns[idx];
            memset(t, 0, sizeof(*t));
            g_turn_count++;
        }
    }
    trim_utf8(text, t->q, kMsgBytes);
    rebuild_lines();
    render_screen();
}

void ui_voice_chat_add_answer(const char *text)
{
    if (text == nullptr || text[0] == '\0') {
        return;
    }
    if (!ensure_mem()) {
        return;
    }
    Turn *t = nullptr;
    if (g_turn_count == 0) {
        t = &g_turns[0];
        g_turn_head = 0;
        g_turn_count = 1;
    } else {
        int idx = (g_turn_head + g_turn_count - 1) % UI_VOICE_CHAT_MAX_TURNS;
        t = &g_turns[idx];
    }
    trim_utf8(text, t->a, kMsgBytes);
    rebuild_lines();
    render_screen();
    if (g_status != nullptr) {
        lv_label_set_text(g_status, "");
    }
}

const char *ui_voice_chat_history(void)
{
    static char hist[UI_VOICE_CHAT_HIST_MAX + 1];
    hist[0] = '\0';
    if (!ensure_mem()) {
        return hist;
    }
    size_t used = 0;
    for (int i = 0; i < g_turn_count; i++) {
        Turn *t = turn_at(i);
        if (t == nullptr || t->q[0] == '\0') {
            continue;
        }
        /* 同上：只认「真正写入」的字节数，否则 hist（静态缓冲）会被写穿 */
        size_t wrote = voice_buf_append_line(hist, sizeof(hist), used, "学生：", t->q);
        if (wrote == 0) {
            break;
        }
        used += wrote;
        if (t->a[0] != '\0') {
            wrote = voice_buf_append_line(hist, sizeof(hist), used, "Abbot：", t->a);
            if (wrote == 0) {
                break;
            }
            used += wrote;
        }
        if (used >= sizeof(hist) - 1) {
            break;
        }
    }
    hist[used] = '\0';
    return hist;
}

void ui_voice_chat_clear(void)
{
    g_turn_count = 0;
    g_turn_head = 0;
    g_lines_total = 0;
    g_scroll_line = 0;
    if (g_turns != nullptr) {
        memset(g_turns, 0, kTurnStride * UI_VOICE_CHAT_MAX_TURNS);
    }
    rebuild_lines();
    render_screen();
}

int ui_voice_chat_turns(void)
{
    return g_turn_count;
}

void ui_voice_chat_build(lv_obj_t *content)
{
    lv_obj_t *title = lv_label_create(content);
    lv_label_set_text(title, "语音问答");
    lv_obj_set_width(title, 304);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);
    /* 标题用阅读字库 —— 界面字库有「语音问答」，但统一走阅读字库更保险。 */
    lv_obj_set_style_text_font(title, ui_pages_read_font(), 0);

    /* 正文容器 —— 对话记录画在这里。 */
    g_body = lv_obj_create(content);
    lv_obj_set_size(g_body, 304, kViewH);
    lv_obj_align(g_body, LV_ALIGN_TOP_MID, 0, kTop);
    lv_obj_set_style_bg_opa(g_body, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(g_body, 0, 0);
    lv_obj_set_style_pad_all(g_body, 0, 0);
    lv_obj_clear_flag(g_body, LV_OBJ_FLAG_SCROLLABLE);

    /* 状态行：正在思考 / 正在播报… */
    g_status = lv_label_create(content);
    lv_label_set_text(g_status, "");
    lv_obj_set_width(g_status, 304);
    lv_obj_set_style_text_align(g_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(g_status, ui_pages_read_font(), 0);
    lv_obj_align(g_status, LV_ALIGN_BOTTOM_LEFT, 0, -78);

    /* 输入提示：**不是可点的按钮**（这台设备没有触摸输入）。
       真正的入口是摇杆中心键短按。 */
    g_input = lv_label_create(content);
    lv_label_set_text(g_input, "短按说话");
    lv_obj_set_width(g_input, 160);
    lv_obj_set_style_text_align(g_input, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(g_input, ui_pages_read_font(), 0);
    lv_obj_set_style_text_color(g_input, lv_color_hex(0x166534), 0);
    lv_obj_align(g_input, LV_ALIGN_BOTTOM_MID, 0, -46);

    rebuild_lines();
    render_screen();
}

void ui_voice_chat_enter(void)
{
    render_screen();
}

bool ui_voice_chat_scroll(int delta)
{
    if (g_body == nullptr) {
        return false;
    }
    if ((lv_obj_get_scroll_top(g_body) == 0 && delta < 0)) {
        return false;
    }
    lv_obj_scroll_by(g_body, 0, delta * 40, LV_ANIM_OFF);
    return true;
}

void ui_voice_chat_set_status(const char *text)
{
    if (g_status != nullptr) {
        lv_label_set_text(g_status, (text != NULL) ? text : "");
    }
}

}  // extern "C"
