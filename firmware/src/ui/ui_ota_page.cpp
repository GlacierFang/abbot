/*
 * ui_ota_page.cpp —— 固件升级页的正文与刷新（真实数据）
 *
 * 数据源：ota_get_status() —— 网络任务（Core 0）写，UI 任务（Core 1）只读。
 * 刷新方式：LVGL 定时器（500ms）。状态序号没变就不重画，避免闪烁。
 *
 * 契约：
 *   - doc/04 固件升级章节：这一页要显示当前版本 / 最新版本 / 更新说明 /
 *     下载进度 / 结果提示；
 *   - 错误文案铁律：不出现 AES / HTTP / signature / Token / Python /
 *     Traceback 等技术术语（文案全部由 ota_result_text() 给，本文件只做排版）。
 *   - UI 只读状态、只发请求，不做校验、不碰密钥。
 */

#include "ui_ota_page.h"

#include <stdio.h>
#include <string.h>

#include "net_api.h"
#include "ota_client.h"
#include "ui_error.h"
#include "ui_pages.h"

#define OTA_TEXT_MAX 512
#define OTA_CHANGELOG_MAX 40 /* 更新说明最多 40 字（屏幕 280px 宽，约 17 字一行） */

static lv_obj_t *s_ota_body = NULL;
static lv_timer_t *s_ota_timer = NULL;
static uint32_t s_ota_seq = 0;
static char s_ota_text[OTA_TEXT_MAX];

static void ota_page_timer_cb(lv_timer_t *timer);

/** 把更新说明压成一行（换行折成空格），最多 OTA_CHANGELOG_MAX 个字。 */
static void ota_changelog_flat(const char *src, char *out, size_t cap)
{
    size_t o = 0;
    if (out == NULL || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (src == NULL) {
        return;
    }
    for (const char *p = src; *p != '\0' && o + 1 < cap && o < OTA_CHANGELOG_MAX; p++) {
        if (*p == '\r') {
            continue;
        }
        if (*p == '\n') {
            out[o++] = ' ';
            continue;
        }
        out[o++] = *p;
    }
    out[o] = '\0';
}

/** 往正文缓冲里追加一段（自动截断，不会越界）。 */
static void ota_append(char *out, size_t cap, size_t *off, const char *text)
{
    if (out == NULL || text == NULL || off == NULL || cap == 0) {
        return;
    }
    if (*off + 1 >= cap) {
        return;
    }
    size_t n = strlen(text);
    if (*off + n + 1 > cap) {
        n = cap - *off - 1;
    }
    memcpy(out + *off, text, n);
    *off += n;
    out[*off] = '\0';
}

/** 按当前状态拼出这一页要显示的正文。 */
static void ota_page_render(char *out, size_t cap)
{
    ota_status_t st;
    char line[160];
    size_t off = 0;

    if (out == NULL || cap == 0) {
        return;
    }
    out[0] = '\0';
    ota_get_status(&st);

    /* 底部按钮文案与状态一一对应：忙时明确显示“正在…”，不可误以为还能再点。 */
    const char *btn = "检查更新";
    switch (st.state) {
    case OTA_STATE_PRECHECK:
        btn = "正在检查…";
        break;
    case OTA_STATE_CHECKING:
        btn = "正在检查…";
        break;
    case OTA_STATE_DOWNLOADING:
        btn = "正在下载…";
        break;
    case OTA_STATE_VERIFYING:
        btn = "正在校验…";
        break;
    case OTA_STATE_WRITING:
        btn = "正在写入…";
        break;
    case OTA_STATE_REBOOTING:
        btn = "正在重启…";
        break;
    case OTA_STATE_UPDATE_READY:
        if (st.has_update) {
            btn = "立即升级";
        }
        break;
    default:
        break;
    }
    ui_pages_ota_set_button_text(btn);

    snprintf(line, sizeof(line), "当前版本：%s\n",
             (st.current_ver[0] != '\0') ? st.current_ver : "-");
    ota_append(out, cap, &off, line);

    /* 只在确实有新版本时才展示“最新版本 + 更新说明”。 */
    if (st.has_update && st.latest_ver[0] != '\0') {
        snprintf(line, sizeof(line), "最新版本：%s\n", st.latest_ver);
        ota_append(out, cap, &off, line);
        char cl[OTA_CHANGELOG_MAX + 2];
        ota_changelog_flat(st.changelog, cl, sizeof(cl));
        if (cl[0] != '\0') {
            snprintf(line, sizeof(line), "更新说明：%s\n", cl);
            ota_append(out, cap, &off, line);
        }
    }

    switch (st.state) {
    case OTA_STATE_UPDATE_READY:
        ota_append(out, cap, &off, "发现新版本，按「立即升级」确认安装\n");
        break;
    case OTA_STATE_PRECHECK:
        ota_append(out, cap, &off, "正在检查升级条件…\n");
        break;
    case OTA_STATE_CHECKING:
        ota_append(out, cap, &off, "正在检查更新…\n");
        break;
    case OTA_STATE_DOWNLOADING:
        snprintf(line, sizeof(line), "正在下载固件：%d%%\n", st.progress_pct);
        ota_append(out, cap, &off, line);
        break;
    case OTA_STATE_VERIFYING:
        ota_append(out, cap, &off, "正在校验固件…\n");
        break;
    case OTA_STATE_WRITING:
        ota_append(out, cap, &off, "正在写入固件，请勿断电…\n");
        break;
    case OTA_STATE_REBOOTING:
        ota_append(out, cap, &off, "正在重启，请稍候…\n");
        break;
    case OTA_STATE_DONE:
        if (st.message[0] != '\0') {
            ota_append(out, cap, &off, st.message);
            ota_append(out, cap, &off, "\n");
        }
        break;
    case OTA_STATE_FAILED:
        /* 时钟熔断（doc/04 §1.3）：查更新被 net 层拦下时，别显示笼统的
         * 「网络连接失败」—— 换成「设备时间尚未校准」这句真正有用的提示 */
        if (st.result == OTA_ERR_NET && net_clock_is_unverified()) {
            ota_append(out, cap, &off, ui_error_text(ERR_CLOCK_NEED_SYNC));
        } else if (st.message[0] != '\0') {
            ota_append(out, cap, &off, st.message);
        }
        ota_append(out, cap, &off, "\n");
        break;
    default:
        break;
    }

    /* 常驻提示：目前只有「未检测到电池：升级请接通外接供电，全程勿断电」。
     * 不拦升级，只在页面一直挂着这一行（任何状态都显示）。 */
    if (st.hint[0] != '\0') {
        ota_append(out, cap, &off, st.hint);
        ota_append(out, cap, &off, "\n");
    }
}

void ui_ota_page_refresh(void)
{
    ota_status_t st;

    ota_get_status(&st);
    s_ota_seq = st.seq;
    /* 渲染到**静态**缓冲：界面核的栈只有 4KB，不能在这里放大块局部变量 */
    ota_page_render(s_ota_text, sizeof(s_ota_text));
    if (s_ota_body != NULL) {
        lv_label_set_text(s_ota_body, s_ota_text);
    }
}

/** OTA 是否正在跑（检查/下载/校验/重启），跑的时候别再投新请求。 */
static bool ota_busy(const ota_status_t *st)
{
    return st->state == OTA_STATE_PRECHECK || st->state == OTA_STATE_CHECKING ||
           st->state == OTA_STATE_DOWNLOADING || st->state == OTA_STATE_VERIFYING ||
           st->state == OTA_STATE_WRITING || st->state == OTA_STATE_REBOOTING;
}

static bool ota_enqueue(uint8_t op)
{
    net_request_t req = {};
    req.op = op;
    if (hal_net_request_queue() == NULL ||
        xQueueSend(hal_net_request_queue(), &req, 0) != pdTRUE) {
        return false;
    }
    return true;
}

bool ui_ota_page_request_check(void)
{
    ota_status_t st;
    ota_get_status(&st);
    if (ota_busy(&st)) {
        return false;
    }
    return ota_enqueue(NET_OP_OTA_CHECK);
}

bool ui_ota_page_update_ready(void)
{
    ota_status_t st;
    ota_get_status(&st);
    return st.state == OTA_STATE_UPDATE_READY && st.has_update;
}

bool ui_ota_page_request_install(void)
{
    ota_status_t st;
    ota_get_status(&st);
    if (ota_busy(&st)) {
        return false;
    }
    if (st.state != OTA_STATE_UPDATE_READY || !st.has_update) {
        return false;
    }
    return ota_enqueue(NET_OP_OTA_INSTALL);
}

static void ota_page_timer_cb(lv_timer_t *timer)
{
    char fresh[OTA_TEXT_MAX];
    (void)timer;

    ota_page_render(fresh, sizeof(fresh));
    if (strcmp(fresh, s_ota_text) != 0) {
        snprintf(s_ota_text, sizeof(s_ota_text), "%s", fresh);
        if (s_ota_body != NULL) {
            lv_label_set_text(s_ota_body, s_ota_text);
        }
    }
}

void ui_ota_page_build(lv_obj_t *content)
{
    if (content == NULL) {
        return;
    }
    ota_page_render(s_ota_text, sizeof(s_ota_text));
    s_ota_body = ui_pages_make_label(content, s_ota_text, false);
    lv_obj_align(s_ota_body, LV_ALIGN_TOP_LEFT, 0, 40);

    /* 刷新定时器只建一个（页面可能被重建，标签由本模块持有） */
    if (s_ota_timer == NULL) {
        s_ota_timer = lv_timer_create(ota_page_timer_cb, 500, NULL);
    }
    ui_ota_page_refresh();
}
