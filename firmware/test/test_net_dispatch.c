/**
 * test_net_dispatch.c —— 网络请求调度的**路由**测试（纯 C，主机侧可跑）
 *
 * 验证的是「op 是否路由到正确的端点、参数是否原样传下去」——
 * 这件事真机上没法验（要真发一次请求），但恰恰是最容易写错的地方。
 *
 * 做法：给 net_api 层的一组函数提供**桩实现**，记录每次被调用的是哪个端点，
 * 然后喂不同的 `net_request_t.op`，断言路由结果。
 * 桩实现放在本文件里 —— 因为 net_dispatch.c 只依赖 net_api.h 的声明，
 * 链接时不会把真的 net_api.cpp 带进来。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "net_api.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (cond) {                                                           \
            g_pass++;                                                         \
        } else {                                                              \
            g_fail++;                                                         \
            printf("  FAIL: %s (%s:%d)\n", (msg), __FILE__, __LINE__);        \
        }                                                                     \
    } while (0)

/* ---------- 桩：记录被调用的端点 ---------- */

typedef enum {
    CALL_NONE = 0,
    CALL_SOLVE,
    CALL_VOICE,
    CALL_BOOTSTRAP,
    CALL_PROFILE,
    CALL_REGISTER,
    CALL_ENQUEUE,
    CALL_ENQUEUE_VOICE,
    CALL_CITY,
    CALL_IDENTIFY,
} call_t;

static call_t g_last_call = CALL_NONE;
static int g_last_biz = 0;
static char g_last_session[32];
static char g_last_page[16];
static char g_last_pack[24];
static char g_last_card[24];
static char g_last_media[72];   /* 媒体路径（TF 卡路径上限 72） */
static char g_last_context[64]; /* 语音上下文三元组（PAGE|pack|card） */
static char g_last_stage[16];
static char g_last_city[32];
static int g_last_year = 0;
static int g_last_quota = 0;
static int g_last_hint = 0;
static size_t g_last_jpg_len = 0;
static size_t g_last_pcm_len = 0;
static char g_last_pack_id[24] = { 0 };
static char g_last_card_id[24] = { 0 };
static int g_cleanup_count = 0;
static bool g_solve_ok = true;   /* 桩的拍题结果：默认成功，测试里可改成失败 */
static bool g_voice_ok = true;   /* 桩的语音结果：默认成功，测试里可改成失败 */

/* 桩返回的应答明文（net_dispatch 会把所有权交给调用方） */
static char *make_resp(void)
{
    char *p = (char *)malloc(8);
    if (p != NULL) {
        memcpy(p, "{\"ok\":1}", 8);
    }
    return p;
}

bool net_study_identify(const uint8_t *jpg_data, size_t jpg_len,
                        int *out_biz_code, char **out_resp_json)
{
    (void)jpg_data;
    g_last_call = CALL_IDENTIFY;
    g_last_jpg_len = jpg_len;
    if (out_biz_code != NULL) {
        *out_biz_code = 0;
    }
    if (out_resp_json != NULL) {
        *out_resp_json = make_resp();
    }
    return g_solve_ok;
}
bool net_study_solve(const char *session_id, const char *pack_id, const char *card_id,
                     const uint8_t *jpg_data, size_t jpg_len,
                     uint8_t hint_level, int *out_biz_code, char **out_resp_json)
{
    (void)jpg_data;
    g_last_call = CALL_SOLVE;
    snprintf(g_last_session, sizeof g_last_session, "%s", session_id ? session_id : "");
    /* 当前卡片上下文（doc/05 §5.1）：原样带到 net 层 */
    snprintf(g_last_pack_id, sizeof g_last_pack_id, "%s", pack_id ? pack_id : "");
    snprintf(g_last_card_id, sizeof g_last_card_id, "%s", card_id ? card_id : "");
    g_last_jpg_len = jpg_len;
    g_last_pcm_len = 0; /* 边说边拍已废弃：solve 不再带 pcm */
    g_last_hint = hint_level;
    g_last_biz = 0;
    if (out_biz_code != NULL) {
        *out_biz_code = 0;
    }
    if (out_resp_json != NULL) {
        *out_resp_json = make_resp();
    }
    /* g_solve_ok 用来模拟「传输失败」（断网 / 未登记）——
       调度层看到失败就该把这条入队，而不是丢掉用户的拍照。 */
    return g_solve_ok;
}

bool net_study_voice(const char *context_page, const char *pack_id, const char *card_id,
                     const uint8_t *pcm_data, size_t pcm_len,
                     const char *history,
                     int *out_biz_code, char **out_resp_json)
{
    (void)pcm_data;
    (void)history;
    g_last_call = CALL_VOICE;
    snprintf(g_last_page, sizeof g_last_page, "%s", context_page ? context_page : "");
    snprintf(g_last_pack, sizeof g_last_pack, "%s", pack_id ? pack_id : "");
    snprintf(g_last_card, sizeof g_last_card, "%s", card_id ? card_id : "");
    g_last_pcm_len = pcm_len;
    g_last_biz = 0;
    if (out_biz_code != NULL) {
        *out_biz_code = 0;
    }
    if (out_resp_json != NULL) {
        *out_resp_json = make_resp();
    }
    return g_voice_ok;
}

bool net_sync_bootstrap_auto(int *out_biz_code, char **out_resp_json)
{
    g_last_call = CALL_BOOTSTRAP;
    g_last_biz = 0;
    if (out_biz_code != NULL) {
        *out_biz_code = 0;
    }
    if (out_resp_json != NULL) {
        *out_resp_json = make_resp();
    }
    return true;
}

bool net_auto_register(void)
{
    g_last_call = CALL_REGISTER;
    return true;
}

/* 离线队列：入队与媒体清理（块 B 新增） */
bool net_outbox_enqueue_solve(const char *session_id, const char *media_path,
                               uint8_t hint_level)
{
    (void)session_id;
    (void)hint_level;
    g_last_call = CALL_ENQUEUE;
    snprintf(g_last_media, sizeof g_last_media, "%s", media_path ? media_path : "");
    return true;
}

/* 离线队列：语音入队（补传链路的第二段） */
bool net_outbox_enqueue_voice(const char *session_id, const char *pcm_path,
                               const char *context_page, const char *pack_id,
                               const char *card_id)
{
    (void)session_id;
    g_last_call = CALL_ENQUEUE_VOICE;
    snprintf(g_last_media, sizeof g_last_media, "%s", pcm_path ? pcm_path : "");
    snprintf(g_last_context, sizeof g_last_context, "%s|%s|%s",
             context_page ? context_page : "",
             pack_id ? pack_id : "",
             card_id ? card_id : "");
    return true;
}

void net_media_cleanup(const char *media_path)
{
    g_cleanup_count++;
    snprintf(g_last_media, sizeof g_last_media, "%s", media_path ? media_path : "");
}

/* 净调度层会拉待下载清单（真实现会调 TF 卡下载）—— 路由测试里只需要它能链上。 */
bool net_sync_pending_assets(const char *bootstrap_json, size_t len)
{
    (void)bootstrap_json;
    (void)len;
    return true;
}

/* 直连 Open-Meteo 天气：路由测试里不发外网请求 → 固定“没取到” */
bool net_weather_direct(char **out_json)
{
    if (out_json != NULL) {
        *out_json = NULL;
    }
    return false;
}

bool net_profile_set(const char *edu_stage, int enrollment_year, int remaining_quota)
{
    g_last_call = CALL_PROFILE;
    snprintf(g_last_stage, sizeof g_last_stage, "%s", edu_stage ? edu_stage : "");
    g_last_year = enrollment_year;
    g_last_quota = remaining_quota;
    return true;
}

/* 城市缓存（心跳时带上上报的城市） */
void net_set_city(const char *city)
{
    g_last_call = CALL_CITY;
    snprintf(g_last_city, sizeof g_last_city, "%s", city ? city : "");
}

const char *net_get_city(void)
{
    return g_last_city;
}

/* 城市行政区划码缓存（L-4b）—— net_set_city_code 定义在 net_api.cpp，
 * 但 CI 的 dispatch 测试只链接 net_dispatch.c → 这里必须给一份桩，否则链接失败。 */
static char g_last_city_code[16];

void net_set_city_code(const char *code)
{
    snprintf(g_last_city_code, sizeof g_last_city_code, "%s", code ? code : "");
}

const char *net_get_city_code(void)
{
    return g_last_city_code;
}

/* ---------- 用例 ---------- */

static void reset(void)
{
    g_last_call = CALL_NONE;
    g_last_session[0] = '\0';
    g_last_page[0] = '\0';
    g_last_pack[0] = '\0';
    g_last_card[0] = '\0';
    g_last_stage[0] = '\0';
    g_last_city[0] = '\0';
    g_last_city_code[0] = '\0';
    g_last_year = 0;
    g_last_quota = 0;
    g_last_hint = 0;
    g_last_jpg_len = 0;
    g_last_pcm_len = 0;
    g_cleanup_count = 0;
    g_last_media[0] = '\0';
}

int main(void)
{
    printf("=== 网络请求调度路由测试（net_dispatch）===\n");

    net_request_t req;
    char *resp = NULL;

    /* 1. 拍题 */
    reset();
    memset(&req, 0, sizeof req);
    req.op = NET_OP_SOLVE;
    snprintf(req.session_id, sizeof req.session_id, "sess_1795412000");
    req.jpg = (uint8_t *)"JPEGDATA";
    req.jpg_len = 8;
    req.hint_level = 2;
    snprintf(req.pack_id, sizeof req.pack_id, "m7_geo");
    snprintf(req.card_id, sizeof req.card_id, "card_03");
    int rc = net_dispatch(&req, &resp);
    CHECK(g_last_call == CALL_SOLVE, "op=拍题 路由到 study/solve");
    CHECK(rc == 0, "拍题返回业务码 0");
    CHECK(strcmp(g_last_session, "sess_1795412000") == 0, "session_id 原样传下去");
    CHECK(strcmp(g_last_pack_id, "m7_geo") == 0, "pack_id 原样传下去");
    CHECK(strcmp(g_last_card_id, "card_03") == 0, "card_id 原样传下去");
    CHECK(g_last_jpg_len == 8, "图片长度原样传下去");
    CHECK(g_last_hint == 2, "hint_level 原样传下去");
    CHECK(resp != NULL && strcmp(resp, "{\"ok\":1}") == 0, "业务明文原样返回");
    free(resp);
    resp = NULL;

    /* 1b. 识物：走同一个拍照入口，但路由到 study/identify */
    reset();
    memset(&req, 0, sizeof req);
    req.op = NET_OP_IDENTIFY;
    req.jpg = (uint8_t *)"JPEGDATA";
    req.jpg_len = 8;
    rc = net_dispatch(&req, &resp);
    CHECK(g_last_call == CALL_IDENTIFY, "op=识物 路由到 study/identify");
    CHECK(rc == 0, "识物返回业务码 0");
    CHECK(g_last_jpg_len == 8, "识物图片长度原样传下去");
    free(resp);
    resp = NULL;

    /* 2. 语音 */
    reset();
    memset(&req, 0, sizeof req);
    req.op = NET_OP_VOICE;
    snprintf(req.context_page, sizeof req.context_page, "READER");
    snprintf(req.pack_id, sizeof req.pack_id, "m7_geo");
    snprintf(req.card_id, sizeof req.card_id, "card_03");
    req.pcm = (const int16_t *)"PCMDATA";
    req.pcm_bytes = 7;
    rc = net_dispatch(&req, &resp);
    CHECK(g_last_call == CALL_VOICE, "op=语音 路由到 study/voice");
    CHECK(strcmp(g_last_page, "READER") == 0, "context_page 原样传下去");
    CHECK(strcmp(g_last_pack, "m7_geo") == 0, "pack_id 原样传下去");
    CHECK(strcmp(g_last_card, "card_03") == 0, "card_id 原样传下去");
    CHECK(g_last_pcm_len == 7, "PCM 长度原样传下去");
    free(resp);
    resp = NULL;

    /* 3. 心跳同步 */
    reset();
    memset(&req, 0, sizeof req);
    req.op = NET_OP_BOOTSTRAP;
    rc = net_dispatch(&req, &resp);
    CHECK(g_last_call == CALL_BOOTSTRAP, "op=心跳 路由到 sync/bootstrap");
    CHECK(rc == 0, "心跳返回业务码 0");
    free(resp);
    resp = NULL;

    free(resp);
    resp = NULL;

    /* 5. 自动登记（零码） */
    reset();
    memset(&req, 0, sizeof req);
    req.op = NET_OP_REGISTER;
    rc = net_dispatch(&req, &resp);
    CHECK(g_last_call == CALL_REGISTER, "op=自动登记 路由到 net_auto_register");
    CHECK(rc == 0, "自动登记成功返回 0");
    CHECK(resp == NULL, "自动登记不产生业务明文");
    free(resp);
    resp = NULL;

    /* 5b. 拍题失败（断网/未登记）-> 直接失败返回，不入队、不补传。
     * 失败后由 UI 提示「目前无网络」，用户重拍一次即可（2026-11-26 定）。 */
    reset();
    memset(&req, 0, sizeof req);
    req.op = NET_OP_SOLVE;
    snprintf(req.session_id, sizeof req.session_id, "sess_1");
    g_solve_ok = false;          /* 模拟传输失败（断网/未登记） */
    rc = net_dispatch(&req, &resp);
    CHECK(rc == -1, "失败返回 -1");
    free(resp);
    resp = NULL;

    /* 6. 档案同步 */
    reset();
    memset(&req, 0, sizeof req);
    req.op = NET_OP_PROFILE;
    snprintf(req.edu_stage, sizeof req.edu_stage, "JUNIOR");
    req.enrollment_year = 2026;
    req.remaining_quota = 8;
    rc = net_dispatch(&req, &resp);
    CHECK(g_last_call == CALL_PROFILE, "op=档案 路由到 profile_set");
    CHECK(strcmp(g_last_stage, "JUNIOR") == 0, "学段原样传下去");
    CHECK(g_last_year == 2026, "入学年原样传下去");
    CHECK(g_last_quota == 8, "剩余配额原样传下去");
    CHECK(rc == 0, "档案同步成功返回 0");
    free(resp);
    resp = NULL;

    /* 6b. 设置城市：写进 net 层缓存（随下一次心跳上报） */
    reset();
    memset(&req, 0, sizeof req);
    req.op = NET_OP_CITY;
    snprintf(req.city, sizeof req.city, "Shanghai");
    rc = net_dispatch(&req, &resp);
    CHECK(g_last_call == CALL_CITY, "op=设置城市 路由到 net_set_city");
    CHECK(strcmp(g_last_city, "Shanghai") == 0, "城市名原样传下去");
    /* L-4b：城市码也一起传下去（老卡没这个字段 → 空串） */
    snprintf(req.city_code, sizeof req.city_code, "%s", "3101");
    rc = net_dispatch(&req, &resp);
    CHECK(strcmp(g_last_city_code, "3101") == 0, "城市行政区划码原样传下去");
    CHECK(rc == 0, "带码设置城市成功返回 0");
    free(resp);
    resp = NULL;
    reset();
    CHECK(rc == 0, "设置城市成功返回 0");
    CHECK(resp == NULL, "设置城市不产生业务明文");
    free(resp);
    resp = NULL;

    /* 6. 未知 op 必须失败，且不产生明文 */
    reset();
    memset(&req, 0, sizeof req);
    req.op = 99;
    rc = net_dispatch(&req, &resp);
    CHECK(g_last_call == CALL_NONE, "未知 op 不调任何端点");
    CHECK(rc == -1, "未知 op 返回 -1");
    CHECK(resp == NULL, "未知 op 不产生业务明文");

    /* 7. 空指针保护 */
    rc = net_dispatch(NULL, &resp);
    CHECK(rc == -1, "空请求返回 -1");

    printf("\n=== %d PASS / %d FAIL ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
