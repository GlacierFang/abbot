/**
 * test_net_req.c —— 设备端请求组装 / 响应解析的主机侧单元测试
 *
 * 与 `test_net_client.c` 同构：**纯主机编译**（gcc + mbedtls），不碰 PlatformIO。
 * 固件编译仍在 GitHub Actions 上做（硬线），本测试只验证纯 C 的协议形状逻辑。
 *
 * 覆盖：
 *   1. URL 拼装（挂载前缀 / OTA query）；
 *   2. `study/solve` 明文组装 —— 三个注入字段是否自动带上（doc/05 §5.1）；
 *   3. `study/voice` 明文组装；
 *   4. `pair` 明文组装；
 *   5. JSON 取值（string / int / bool，含转义与 \uXXXX）；
 *   6. HTTP 响应解析（Content-Length 与 chunked 两种收包）。
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "net_req.h"
#include "net_client.h"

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

#define CHECK_STR(actual, expect, msg)                                        \
    do {                                                                      \
        const char *a_ = (actual);                                            \
        if (a_ != NULL && strcmp(a_, (expect)) == 0) {                        \
            g_pass++;                                                         \
        } else {                                                              \
            g_fail++;                                                         \
            printf("  FAIL: %s\n    期望: %s\n    实际: %s\n", (msg),         \
                   (expect), a_ ? a_ : "(null)");                             \
        }                                                                     \
    } while (0)

static void test_url(void)
{
    printf("[1] URL 拼装\n");
    char buf[160];

    int need = nr_build_url("ruohan.site", "/abbot", NR_PATH_SOLVE, NULL, 0);
    CHECK(need > 0, "需要长度应为正");

    int rc = nr_build_url("ruohan.site", "/abbot", NR_PATH_SOLVE, buf, sizeof buf);
    CHECK(rc == need, "返回长度应与预测量一致");
    CHECK_STR(buf, "http://ruohan.site/abbot/api/v1/study/solve", "带挂载前缀的 URL");

    rc = nr_build_url("ruohan.site", "", NR_PATH_PING, buf, sizeof buf);
    CHECK_STR(buf, "http://ruohan.site/api/v1/ping", "无挂载前缀的 URL");

    rc = nr_build_url("ruohan.site", "/abbot", NR_PATH_OTA_CHECK, buf, sizeof buf);
    CHECK_STR(buf, "http://ruohan.site/abbot/api/v1/ota/check", "OTA 基础路径");

    rc = nr_build_ota_url("ruohan.site", "/abbot", "esp32s3_a1b2", "1.0.3", buf, sizeof buf);
    CHECK(rc > 0, "OTA URL 应拼出");
    CHECK_STR(buf, "http://ruohan.site/abbot/api/v1/ota/check?device_id=esp32s3_a1b2&current_ver=1.0.3",
              "OTA URL 带 query");

    /* 缓冲区不足必须报错而不是截断 */
    char small[10];
    rc = nr_build_url("ruohan.site", "/abbot", NR_PATH_SOLVE, small, sizeof small);
    CHECK(rc == -2, "缓冲区不足应返回 -2");
}

static void test_solve_plain(void)
{
    printf("[2] study/solve 明文组装（含三字段自动注入）\n");
    nr_profile_t prof;
    memset(&prof, 0, sizeof prof);
    snprintf(prof.edu_stage, sizeof prof.edu_stage, "JUNIOR");
    prof.enrollment_year = 2026;
    prof.device_remaining_quota = 8;

    const uint8_t jpg[] = { 0xFF, 0xD8, 0xFF, 0xE0, 0x01, 0x02, 0x03 };

    int need = nr_build_solve_plain(&prof, "sess_1795412000", "m7_geo", "card_03",
                                    jpg, sizeof jpg, 1, NULL, 0);
    CHECK(need > 0, "需要长度应为正");

    char *buf = (char *)malloc((size_t)need);
    CHECK(buf != NULL, "分配缓冲区");
    if (buf == NULL) {
        return;
    }
    int rc = nr_build_solve_plain(&prof, "sess_1795412000", "m7_geo", "card_03",
                                  jpg, sizeof jpg, 1, buf, (size_t)need);
    CHECK(rc == need, "返回长度应与预测量一致");

    printf("    明文: %s\n", buf);

    char val[64];
    CHECK(nr_json_get_string(buf, strlen(buf), "solve_session_id", val, sizeof val) > 0,
          "solve_session_id 可取");
    CHECK_STR(val, "sess_1795412000", "solve_session_id 值");

    /* 当前卡片上下文（doc/05 §5.1）：键名与语音链路一致 */
    CHECK(nr_json_get_string(buf, strlen(buf), "pack_id", val, sizeof val) > 0,
          "pack_id 可取");
    CHECK_STR(val, "m7_geo", "pack_id 值");
    CHECK(nr_json_get_string(buf, strlen(buf), "card_id", val, sizeof val) > 0,
          "card_id 可取");
    CHECK_STR(val, "card_03", "card_id 值");

    /* edu_stage / enrollment_year / device_remaining_quota 必须由 net 层自动注入 */
    CHECK(nr_json_get_string(buf, strlen(buf), "edu_stage", val, sizeof val) > 0,
          "edu_stage 已注入");
    CHECK_STR(val, "JUNIOR", "edu_stage 值");
    CHECK(nr_json_get_int(buf, strlen(buf), "enrollment_year", -1) == 2026,
          "enrollment_year 已注入");
    CHECK(nr_json_get_int(buf, strlen(buf), "device_remaining_quota", -1) == 8,
          "device_remaining_quota 已注入");
    CHECK(nr_json_get_int(buf, strlen(buf), "hint_level", -1) == 1, "hint_level 已写入");

    /* image_b64 = Base64(FFD8FFE0010203) */
    CHECK(nr_json_get_string(buf, strlen(buf), "image_b64", val, sizeof val) > 0,
          "image_b64 存在");
    CHECK_STR(val, "/9j/4AECAw==", "image_b64 是标准 Base64");

    /* 分块编码必须与一次性编码逐字节一致（sb_base64 的正确性由这条兜住） */
    {
        char one_shot[64];
        size_t one_len = 0;
        CHECK(nc_base64_encode(jpg, sizeof jpg, one_shot, sizeof one_shot, &one_len) == NC_OK,
              "一次性 Base64 可算");
        char got[64];
        size_t got_len = 0;
        CHECK(nr_json_get_string(buf, strlen(buf), "image_b64", got, sizeof got) > 0,
              "image_b64 可取");
        got_len = strlen(got);
        CHECK(got_len == one_len && memcmp(got, one_shot, one_len) == 0,
              "分块 Base64 与一次性编码逐字节一致");
    }

    /* 边说边拍已砍：solve 明文不再带 pcm_base64 */
    CHECK(strstr(buf, "pcm_base64") == NULL, "solve 明文不应带 pcm_base64");

    free(buf);
}

static void test_solve_plain_no_pcm(void)
{
    printf("[3] study/solve 纯拍照（无 pcm）\n");
    nr_profile_t prof;
    memset(&prof, 0, sizeof prof);
    snprintf(prof.edu_stage, sizeof prof.edu_stage, "PRIMARY");
    prof.enrollment_year = 2025;
    prof.device_remaining_quota = 0;

    const uint8_t jpg[] = { 0xFF, 0xD8 };
    int need = nr_build_solve_plain(&prof, "s1", NULL, NULL, jpg, sizeof jpg,
                                    0, NULL, 0);
    char *buf = (char *)malloc((size_t)need);
    if (buf == NULL) {
        CHECK(0, "分配缓冲区");
        return;
    }
    nr_build_solve_plain(&prof, "s1", NULL, NULL, jpg, sizeof jpg,
                         0, buf, (size_t)need);
    CHECK(strstr(buf, "pcm_base64") == NULL, "无音频时不应出现 pcm_base64");
    /* 没有卡片上下文时也要带这两个键（值为空）—— 服务端据此区分「无上下文」 */
    CHECK(strstr(buf, "\"context\":{\"pack_id\":\"\",\"card_id\":\"\"}") != NULL,
          "无卡片上下文时仍带 context 键（空值）");
    CHECK(strstr(buf, "\"edu_stage\":\"PRIMARY\"") != NULL, "edu_stage 仍然注入");
    CHECK(nr_json_get_int(buf, strlen(buf), "hint_level", -1) == 0, "hint_level=0");
    free(buf);
}

static void test_voice_plain(void)
{
    printf("[4] study/voice 明文组装\n");
    nr_profile_t prof;
    memset(&prof, 0, sizeof prof);
    snprintf(prof.edu_stage, sizeof prof.edu_stage, "SENIOR");
    prof.enrollment_year = 2024;
    prof.device_remaining_quota = 3;

    const uint8_t pcm[] = { 0x0A, 0x0B, 0x0C };
    int need = nr_build_voice_plain(&prof, "READER", "m7_geo", "card_03",
                                    pcm, sizeof pcm, "2026-11-25T09:00:00",
                                    NULL, NULL, 0);
    char *buf = (char *)malloc((size_t)need);
    if (buf == NULL) {
        CHECK(0, "分配缓冲区");
        return;
    }
    nr_build_voice_plain(&prof, "READER", "m7_geo", "card_03",
                         pcm, sizeof pcm, "2026-11-25T09:00:00",
                         NULL, buf, (size_t)need);
    printf("    明文: %s\n", buf);

    /* 多轮上下文：设备端攒的历史要随请求发给服务端。
       带 history 的请求体必须多出 history 字段（服务端据此注入 prompt）。 */
    {
        const char *hist = "学生：鸡兔同笼怎么算？\n小虾：设鸡有 x 只、兔有 y 只\n";
        int hneed = nr_build_voice_plain(&prof, "VOICE", "m7_geo", "",
                                         pcm, sizeof pcm, "2026-11-25T09:00:00",
                                         hist, NULL, 0);
        char *hbuf = (char *)malloc((size_t)hneed);
        CHECK(hbuf != NULL, "分配历史请求缓冲区");
        if (hbuf != NULL) {
            nr_build_voice_plain(&prof, "VOICE", "m7_geo", "",
                                 pcm, sizeof pcm, "2026-11-25T09:00:00",
                                 hist, hbuf, (size_t)hneed);
            char hval[128];
            CHECK(nr_json_get_string(hbuf, strlen(hbuf), "history", hval, sizeof hval) > 0,
                  "history 字段可取");
            CHECK(strstr(hval, "鸡兔同笼") != NULL, "history 带上一轮问句");
            /* 不带历史时不该有 history 字段（省带宽，也不给服务端添乱） */
            CHECK(nr_json_get_string(buf, strlen(buf), "history", hval, sizeof hval) <= 0,
                  "无历史时不带 history 字段");
            free(hbuf);
        }
    }

    char val[64];
    CHECK(nr_json_get_string(buf, strlen(buf), "context_page", val, sizeof val) > 0,
          "context_page 可取");
    CHECK_STR(val, "READER", "context_page 值");
    CHECK(nr_json_get_string(buf, strlen(buf), "pack_id", val, sizeof val) > 0,
          "pack_id 可取");
    CHECK_STR(val, "m7_geo", "pack_id 值");
    CHECK(nr_json_get_string(buf, strlen(buf), "card_id", val, sizeof val) > 0,
          "card_id 可取");
    CHECK_STR(val, "card_03", "card_id 值");
    CHECK(nr_json_get_string(buf, strlen(buf), "pcm_base64", val, sizeof val) > 0,
          "pcm_base64 存在");
    CHECK(nr_json_get_int(buf, strlen(buf), "enrollment_year", -1) == 2024,
          "enrollment_year 已注入");
    /*
     * F5-2 走查：**卡片上下文的真实形状**（服务端按这个读，别再改漂了）。
     *
     * 设备端只带 **id**：pack_id / card_id 在 `context` **对象里**；
     * 正文（question/answer）设备端没有、也不重传 —— 服务端按 id 反查学科包。
     *
     * context_page 用**大写页名**（CARD / HOME / RESULT）——
     * 服务端已改成小写归一后比对，但设备端这一侧的值也一并锁住。
     */
    {
        int need2 = nr_build_voice_plain(&prof, "CARD", "zb_m7_math", "c001",
                                         pcm, sizeof pcm, "2026-11-25T09:00:00",
                                         NULL, NULL, 0);
        char *buf2 = (char *)malloc((size_t)need2);
        if (buf2 != NULL) {
            nr_build_voice_plain(&prof, "CARD", "zb_m7_math", "c001",
                                 pcm, sizeof pcm, "2026-11-25T09:00:00",
                                 NULL, buf2, (size_t)need2);
            const char *body = NULL;
            size_t body_len = 0;
            CHECK(nr_json_get_object(buf2, strlen(buf2), "context", &body, &body_len) == 0,
                  "context 是嵌套对象");
            if (body != NULL) {
                char cval[64];
                CHECK(nr_json_get_string(body, body_len, "pack_id", cval, sizeof cval) > 0,
                      "context.pack_id 在 context 对象里");
                CHECK_STR(cval, "zb_m7_math", "context.pack_id 值");
                CHECK(nr_json_get_string(body, body_len, "card_id", cval, sizeof cval) > 0,
                      "context.card_id 在 context 对象里");
                CHECK_STR(cval, "c001", "context.card_id 值");
                /* 正文不在设备端 —— 服务端按 id 反查，设备端不发 question/answer */
                CHECK(nr_json_get_string(body, body_len, "question", cval, sizeof cval) <= 0,
                      "设备端不发 question（正文由服务端反查）");
            }
            char page[32];
            CHECK(nr_json_get_string(buf2, strlen(buf2), "context_page", page, sizeof page) > 0,
                  "context_page 可取");
            CHECK_STR(page, "CARD", "context_page 保持大写页名");
            free(buf2);
        }
    }
    free(buf);
}

static void test_register_plain(void)
{
    printf("[5b] register 明文组装（自动登记）\n");
    int need = nr_build_register_plain("esp32s3_a1b2c3d4", "1.0.0", NULL, 0);
    char *buf = (char *)malloc((size_t)need);
    if (buf == NULL) {
        CHECK(0, "分配缓冲区");
        return;
    }
    nr_build_register_plain("esp32s3_a1b2c3d4", "1.0.0", buf, (size_t)need);
    CHECK_STR(buf, "{\"device_id\":\"esp32s3_a1b2c3d4\",\"fw_version\":\"1.0.0\"}",
              "register 明文");
    free(buf);

    /* fw_version 传 NULL 时不该带上这个字段 */
    need = nr_build_register_plain("esp32s3_a1b2c3d4", NULL, NULL, 0);
    buf = (char *)malloc((size_t)need);
    if (buf == NULL) {
        CHECK(0, "分配缓冲区（无版本号）");
        return;
    }
    nr_build_register_plain("esp32s3_a1b2c3d4", NULL, buf, (size_t)need);
    CHECK_STR(buf, "{\"device_id\":\"esp32s3_a1b2c3d4\"}", "register 明文（无 fw_version）");
    free(buf);

    /* device_id 为空 -> 拒绝 */
    CHECK(nr_build_register_plain("", "1.0.0", NULL, 0) < 0, "空 device_id 被拒");
}

static void test_bootstrap_plain(void)
{
    printf("[5c] bootstrap 明文组装（心跳，doc/05 §5.2）\n");

    /* 不带城市：不应该出现 city 字段（服务端不会因此清掉已有城市） */
    int need = nr_build_bootstrap_plain("esp32s3_a1b2c3d4", "1.0.0", 80, 0,
                                        "[]", "[]", NULL, NULL, 0);
    CHECK(need > 0, "能算出所需长度");
    char *buf = (char *)malloc((size_t)need);
    if (buf == NULL) {
        CHECK(0, "分配缓冲区");
        return;
    }
    nr_build_bootstrap_plain("esp32s3_a1b2c3d4", "1.0.0", 80, 0,
                             "[]", "[]", NULL, buf, (size_t)need);
    CHECK_STR(buf,
              "{\"device_id\":\"esp32s3_a1b2c3d4\",\"fw_version\":\"1.0.0\","
              "\"battery_pct\":80,\"schedule_updated_at\":0,"
              "\"local_packs\":[],\"local_books\":[]}",
              "bootstrap 明文（无城市）");
    free(buf);

    /* 带城市：城市名要在心跳明文里（服务端解密后读 payload["city"]） */
    need = nr_build_bootstrap_plain("esp32s3_a1b2c3d4", "1.0.0", 80, 0,
                                    "[]", "[]", "Shanghai", NULL, 0);
    buf = (char *)malloc((size_t)need);
    if (buf == NULL) {
        CHECK(0, "分配缓冲区（带城市）");
        return;
    }
    nr_build_bootstrap_plain("esp32s3_a1b2c3d4", "1.0.0", 80, 0,
                             "[]", "[]", "Shanghai", buf, (size_t)need);
    CHECK(strstr(buf, "\"city\":\"Shanghai\"") != NULL, "心跳明文里应带上报城市");
    free(buf);

    /* 城市名为空串 = 不带这个字段 */
    need = nr_build_bootstrap_plain("esp32s3_a1b2c3d4", "1.0.0", 80, 0,
                                    "[]", "[]", "", NULL, 0);
    buf = (char *)malloc((size_t)need);
    if (buf == NULL) {
        CHECK(0, "分配缓冲区（空城市）");
        return;
    }
    nr_build_bootstrap_plain("esp32s3_a1b2c3d4", "1.0.0", 80, 0,
                             "[]", "[]", "", buf, (size_t)need);
    CHECK(strstr(buf, "city") == NULL, "空城市不应带上 city 字段");
    free(buf);
}

static void test_bootstrap_plain_city_code(void)
{
    printf("[5c-2] bootstrap 明文带城市行政区划码（L-4b）\n");

    /* 地级市：中文名 + 4 位码 */
    int need = nr_build_bootstrap_plain_ex("esp32s3_a1b2c3d4", "1.0.0", 80, 0,
                                           "[]", "[]", "石家庄", "1301", NULL, 0);
    CHECK(need > 0, "能算出所需长度（带城市码）");
    char *buf = (char *)malloc((size_t)need);
    if (buf == NULL) {
        CHECK(0, "分配缓冲区（带城市码）");
        return;
    }
    nr_build_bootstrap_plain_ex("esp32s3_a1b2c3d4", "1.0.0", 80, 0,
                              "[]", "[]", "石家庄", "1301", buf, (size_t)need);
    CHECK(strstr(buf, "\"city\":\"石家庄\"") != NULL, "心跳明文里应带上报城市名");
    CHECK(strstr(buf, "\"city_code\":\"1301\"") != NULL, "心跳明文里应带城市行政区划码");
    free(buf);

    /* 台湾条目：第三方 id（tw1665194）**原样上报** */
    need = nr_build_bootstrap_plain_ex("esp32s3_a1b2c3d4", "1.0.0", 80, 0,
                                      "[]", "[]", "云林县", "tw1665194", NULL, 0);
    buf = (char *)malloc((size_t)need);
    if (buf == NULL) {
        CHECK(0, "分配缓冲区（台湾码）");
        return;
    }
    nr_build_bootstrap_plain_ex("esp32s3_a1b2c3d4", "1.0.0", 80, 0,
                             "[]", "[]", "云林县", "tw1665194", buf, (size_t)need);
    CHECK(strstr(buf, "\"city_code\":\"tw1665194\"") != NULL, "台湾第三方 id 应原样上报");
    free(buf);

    /* 码为空 = **不带这个字段**（老固件行为，服务端仍走城市名路径） */
    need = nr_build_bootstrap_plain_ex("esp32s3_a1b2c3d4", "1.0.0", 80, 0,
                                      "[]", "[]", "石家庄", "", NULL, 0);
    buf = (char *)malloc((size_t)need);
    if (buf == NULL) {
        CHECK(0, "分配缓冲区（空城市码）");
        return;
    }
    nr_build_bootstrap_plain_ex("esp32s3_a1b2c3d4", "1.0.0", 80, 0,
                             "[]", "[]", "石家庄", "", buf, (size_t)need);
    CHECK(strstr(buf, "city_code") == NULL, "空城市码不应带 city_code 字段");
    CHECK(strstr(buf, "\"city\":\"石家庄\"") != NULL, "城市名仍应带上");
    free(buf);

    /* 老接口 nr_build_bootstrap_plain：明文里**不得**出现 city_code */
    need = nr_build_bootstrap_plain("esp32s3_a1b2c3d4", "1.0.0", 80, 0,
                                "[]", "[]", "石家庄", NULL, 0);
    buf = (char *)malloc((size_t)need);
    if (buf == NULL) {
        CHECK(0, "分配缓冲区（老接口）");
        return;
    }
    nr_build_bootstrap_plain("esp32s3_a1b2c3d4", "1.0.0", 80, 0,
                         "[]", "[]", "石家庄", buf, (size_t)need);
    CHECK(strstr(buf, "city_code") == NULL, "老接口不应带 city_code 字段");
    free(buf);
}

static void test_clock_plain(void)
{
    printf("[5d] 校时上报明文组装（doc/05 §5.3）\n");

    /* 手动校时：epoch + UTC+8 墙钟 + source="manual" */
    int need = nr_build_clock_plain(1795494600LL, "2026-11-24T20:30:00", "manual",
                                    NULL, 0);
    CHECK(need > 0, "能算出所需长度");
    char *buf = (char *)malloc((size_t)need);
    if (buf == NULL) {
        CHECK(0, "分配缓冲区");
        return;
    }
    int rc = nr_build_clock_plain(1795494600LL, "2026-11-24T20:30:00", "manual",
                                  buf, (size_t)need);
    CHECK(rc == need, "返回长度应与预测量一致");
    CHECK_STR(buf,
              "{\"epoch\":1795494600,\"local_time\":\"2026-11-24T20:30:00\","
              "\"source\":\"manual\"}",
              "校时上报明文");
    free(buf);

    /* NTP 校时：source="ntp" */
    need = nr_build_clock_plain(1795498200LL, "2026-11-24T21:30:00", "ntp", NULL, 0);
    buf = (char *)malloc((size_t)need);
    if (buf == NULL) {
        CHECK(0, "分配缓冲区（ntp）");
        return;
    }
    nr_build_clock_plain(1795498200LL, "2026-11-24T21:30:00", "ntp", buf, (size_t)need);
    CHECK_STR(buf,
              "{\"epoch\":1795498200,\"local_time\":\"2026-11-24T21:30:00\","
              "\"source\":\"ntp\"}",
              "校时上报明文（ntp）");
    free(buf);

    /* 参数缺失 -> 失败，不许静默拼出半截 JSON */
    CHECK(nr_build_clock_plain(1795494600LL, NULL, "manual", NULL, 0) < 0,
          "local_time 为空时返回失败");
    CHECK(nr_build_clock_plain(1795494600LL, "2026-11-24T20:30:00", NULL, NULL, 0) < 0,
          "source 为空时返回失败");

    /* 缓冲区不够 -> -2（溢出），不许静默截断 */
    char small[8];
    CHECK(nr_build_clock_plain(1795494600LL, "2026-11-24T20:30:00", "manual",
                               small, sizeof small) == -2,
          "缓冲区不足时返回溢出码");
}

static void test_json_get(void)
{
    printf("[6] JSON 取值\n");
    const char *json = "{\"status\":\"SOLVED\",\"has_audio\":true,\"quota\":9,"
                       "\"md\":\"第一行\\n第二行\",\"esc\":\"引号\\\"在内\","
                       "\"cn\":\"\\u4e2d\\u6587\"}";
    size_t len = strlen(json);

    char val[128];
    CHECK(nr_json_get_string(json, len, "status", val, sizeof val) > 0, "status 可取");
    CHECK_STR(val, "SOLVED", "status 值");
    CHECK(nr_json_get_bool(json, len, "has_audio", false) == true, "has_audio 为真");
    CHECK(nr_json_get_int(json, len, "quota", -1) == 9, "quota 为 9");
    CHECK(nr_json_get_string(json, len, "md", val, sizeof val) > 0, "md 可取");
    CHECK_STR(val, "第一行\n第二行", "\\n 转义被解开");
    CHECK(nr_json_get_string(json, len, "esc", val, sizeof val) > 0, "esc 可取");
    CHECK_STR(val, "引号\"在内", "\\\" 转义被解开");
    CHECK(nr_json_get_string(json, len, "cn", val, sizeof val) > 0, "cn 可取");
    CHECK_STR(val, "中文", "\\uXXXX 转成 UTF-8");
    CHECK(nr_json_get_int(json, len, "missing", 42) == 42, "缺字段返回兜底值");
    CHECK(nr_json_get_bool(json, len, "missing", true) == true, "缺字段布尔兜底");
}

/* F1-3 走查：错误应答里服务端的准确文案（server_msg）要能被解出来。
 *
 * 为什么要有它：同一个业务码可能对应多种原因（4004 可能是学段没设置、
 * 也可能是没拍到题、还可能是设备时间格式不对）—— 服务端已经在 msg 里给了
 * 与真实原因相符的温和文案，设备端必须把它带给 UI，而不是自己猜一句。
 */
static void test_server_msg(void)
{
    printf("[6b] 服务端文案（server_msg）\n");
    const char *json = "{\"server_msg\":\"还没拍到题目，再拍一次试试\"}";
    size_t len = strlen(json);

    char val[128];
    CHECK(nr_json_get_string_trunc(json, len, "server_msg", val, sizeof val) > 0,
          "server_msg 可取");
    CHECK_STR(val, "还没拍到题目，再拍一次试试", "server_msg 值");

    /* 老服务端不带这个字段 → 取不到，UI 走自己的兜底文案 */
    const char *old = "{\"status\":\"ERROR\"}";
    CHECK(nr_json_get_string_trunc(old, strlen(old), "server_msg", val, sizeof val) < 0,
          "老服务端无 server_msg 时取不到");

    /* 超长要截断而不是失败（文案再长也不能把缓冲撑爆） */
    char long_msg[300];
    memset(long_msg, 'A', sizeof(long_msg) - 1);
    long_msg[sizeof(long_msg) - 1] = '\0';
    char small[32];
    CHECK(nr_json_get_string_trunc(json, len, "server_msg", small, sizeof small) > 0,
          "超长仍可取");
}
static void test_http_response(void)
{
    printf("[7] HTTP 响应解析\n");

    /* Content-Length 收包 */
    {
        char raw[] =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/json\r\n"
            "X-Resp-Signature: abc123\r\n"
            "Content-Length: 10\r\n"
            "\r\n"
            "{\"code\":0}\r\n";
        nr_http_response_t r;
        int rc = nr_parse_http_response(raw, strlen(raw), &r);
        CHECK(rc == 0, "Content-Length 响应解析成功");
        CHECK(r.status_code == 200, "状态码 200");
        CHECK_STR(r.resp_signature, "abc123", "取出 X-Resp-Signature");
        CHECK(r.body_len == 10, "按 Content-Length 截断");
        CHECK(memcmp(r.body, "{\"code\":0}", 10) == 0, "响应体内容正确");
        CHECK(r.chunked == false, "不是 chunked");
    }

    /* chunked 收包 */
    {
        char raw[] =
            "HTTP/1.1 200 OK\r\n"
            "Transfer-Encoding: chunked\r\n"
            "X-Resp-Signature: deadbeef\r\n"
            "\r\n"
            "6\r\n{\"a\":1\r\n"
            "2\r\nb}\r\n"
            "0\r\n\r\n";
        nr_http_response_t r;
        int rc = nr_parse_http_response(raw, strlen(raw), &r);
        CHECK(rc == 0, "chunked 响应解析成功");
        CHECK(r.chunked == true, "标记为 chunked");
        CHECK_STR(r.resp_signature, "deadbeef", "chunked 也能取出签名头");
        CHECK(r.body_len == 8, "chunked 解码后长度正确");
        CHECK(memcmp(r.body, "{\"a\":1b}", 8) == 0, "chunked 解码内容正确");
    }

    /* 坏数据必须报错而不是崩 */
    {
        char raw[] = "NOT-HTTP\r\n\r\nbody";
        nr_http_response_t r;
        CHECK(nr_parse_http_response(raw, strlen(raw), &r) < 0, "非 HTTP 响应报错");
    }
}

static void test_solve_result(void)
{
    printf("[8] 拍题应答解析\n");
    /* 云端真实应答形状（字段名见 doc/05 §5） */
    const char *json =
        "{\"status\":\"SOLVED\","
        "\"speech_text\":\"这道题用勾股定理\","
        "\"display_markdown\":\"1. 先圈出已知条件\\n2. 找出联系\\n3. 往下推\","
        "\"feynman_question\":\"为什么要这样想？\","
        "\"has_audio\":true,\"tts_cache_key\":\"abc\","
        "\"effective_remaining_quota\":9}";
    nr_solve_result_t r;
    int rc = nr_parse_solve_result(json, strlen(json), &r);
    CHECK(rc == 0, "拍题应答解析成功");
    CHECK(strcmp(r.status, "SOLVED") == 0, "status 正确");
    CHECK(strcmp(r.display_markdown, "1. 先圈出已知条件\n2. 找出联系\n3. 往下推") == 0,
          "display_markdown 正确（转义已解开）");
    CHECK(strcmp(r.feynman_question, "为什么要这样想？") == 0, "feynman_question 正确");
    CHECK(strcmp(r.speech_text, "这道题用勾股定理") == 0, "speech_text 正确");
    CHECK(r.has_audio == true, "has_audio 为真");
    CHECK(r.effective_remaining_quota == 9, "effective_remaining_quota 正确");
    CHECK(r.audio_url[0] == '\0', "无 audio_url 字段时为空串");

    /*
     * L-2 音频通道：audio_url 是服务端给的**完整 URL**（token 已在 query 里），
     * 设备端不抽 token、不重拼 —— 原样解析出来即可。
     */
    {
        const char *with_audio =
            "{\"status\":\"SOLVED\",\"display_markdown\":\"ok\","
            "\"has_audio\":true,"
            "\"audio_url\":\"http://ruohan.site/abbot/api/v1/content/download?token=tk-abc.def\"}";
        rc = nr_parse_solve_result(with_audio, strlen(with_audio), &r);
        CHECK(rc == 0, "带 audio_url 的应答解析成功");
        CHECK(r.has_audio == true, "带 audio_url 时 has_audio 为真");
        CHECK(strcmp(r.audio_url,
                       "http://ruohan.site/abbot/api/v1/content/download?token=tk-abc.def") == 0,
              "audio_url 完整保留（不抽 token、不重拼 URL）");
    }

    /* 超长 audio_url 必须判为无效，而不是给出一个被截断的坏 URL */
    {
        char big[1024];
        size_t n = 0;
        n += (size_t)snprintf(big + n, sizeof(big) - n, "{\"audio_url\":\"");
        for (size_t i = 0; i < 400; i++) {
            big[n++] = 'u';
        }
        big[n++] = '"';
        big[n++] = '}';
        big[n] = '\0';
        rc = nr_parse_solve_result(big, n, &r);
        CHECK(rc == 0, "超长 audio_url 仍解析成功");
        CHECK(r.audio_url[0] == '\0', "超长 audio_url 判为无效（不流坏 URL 下去）");
        CHECK(r.has_audio == false, "超长 audio_url 时 has_audio 一并清假");
    }

    /* 字段缺失时不得崩，应给空串 / 默认值 */
    const char *poor = "{\"status\":\"NEED_DRAFT\"}";
    rc = nr_parse_solve_result(poor, strlen(poor), &r);
    CHECK(rc == 0, "字段缺失时仍解析成功");
    CHECK(r.display_markdown[0] == '\0', "缺失字段为空串");
    CHECK(r.has_audio == false, "缺失 has_audio 为假");
    CHECK(r.effective_remaining_quota == -1, "缺失配额为 -1");

    /* 超长正文必须截断而不是失败 */
    {
        char big[4096];
        size_t n = 0;
        n += (size_t)snprintf(big + n, sizeof(big) - n, "{\"display_markdown\":\"");
        for (size_t i = 0; i < 3000; i++) {
            big[n++] = 'A';
        }
        big[n++] = '"';
        big[n++] = '}';
        big[n] = '\0';
        rc = nr_parse_solve_result(big, n, &r);
        CHECK(rc == 0, "超长正文解析成功");
        CHECK(strlen(r.display_markdown) == sizeof(r.display_markdown) - 1, "超长正文被截断");
    }
}

static void test_pending_assets(void)
{
    printf("[9] 待同步资产解析与路径映射\n");
    /* 心跳应答的真实形状（doc/05 §5） */
    const char *json =
        "{\"weather\":{},"
        "\"schedule_download\":{\"rel_path\":\"schedules/latest.json\","
        "\"updated_at\":1795400000,\"token\":\"tk-sched\"},"
        "\"pending_packs\":[{\"pack_id\":\"m7_geo\","
        "\"rel_path\":\"packs/m7_geo/cards.enc\",\"token\":\"tk-p1\"}],"
        "\"pending_books\":[{\"book_id\":\"xw\","
        "\"rel_path\":\"books/xw.txt\",\"token\":\"tk-b1\"}],"
        "\"effective_remaining_quota\":9,\"server_time\":1795412000}";
    size_t len = strlen(json);

    /* 数组遍历 */
    CHECK(nr_array_count(json, len, "pending_packs") == 1, "pending_packs 元素数正确");
    CHECK(nr_array_count(json, len, "pending_books") == 1, "pending_books 元素数正确");
    CHECK(nr_array_count(json, len, "nonexistent") == -1, "不存在的键返回 -1");

    /* 取数组元素 */
    const char *item = NULL;
    size_t item_len = 0;
    CHECK(nr_array_item(json, len, "pending_packs", 0, &item, &item_len) == 0, "取到 pending_packs[0]");
    char pid[16];
    CHECK(nr_json_get_string(item, item_len, "pack_id", pid, sizeof(pid)) > 0, "pack_id 存在");

    /* 待同步资产解析 */
    nr_pending_t items[NR_MAX_PENDING];
    int count = 0;
    CHECK(nr_parse_pending(json, len, "pending_packs", "pack_id", items, NR_MAX_PENDING, &count) == 0,
          "pending_packs 解析成功");
    CHECK(count == 1, "pending_packs 解析出 1 条");
    CHECK(strcmp(items[0].id, "m7_geo") == 0, "pack_id 正确");
    CHECK(strcmp(items[0].rel_path, "packs/m7_geo/cards.enc") == 0, "rel_path 正确");
    CHECK(strcmp(items[0].token, "tk-p1") == 0, "token 正确");

    count = 0;
    CHECK(nr_parse_pending(json, len, "pending_books", "book_id", items, NR_MAX_PENDING, &count) == 0,
          "pending_books 解析成功");
    CHECK(count == 1, "pending_books 解析出 1 条");
    CHECK(strcmp(items[0].id, "xw") == 0, "book_id 正确");

    /* 课表是对象 —— 平铺查找会拿错 pending_packs 里的 rel_path，所以必须按对象取 */
    const char *obj = NULL;
    size_t obj_len = 0;
    CHECK(nr_json_get_object(json, len, "schedule_download", &obj, &obj_len) == 0,
          "取到 schedule_download 对象");
    char rel[96];
    char token[256];
    CHECK(nr_json_get_string(obj, obj_len, "rel_path", rel, sizeof(rel)) > 0, "对象内 rel_path 正确");
    CHECK(strcmp(rel, "schedules/latest.json") == 0, "课表 rel_path 正确");
    CHECK(nr_json_get_string(obj, obj_len, "token", token, sizeof(token)) > 0, "对象内 token 存在");
    CHECK(strcmp(token, "tk-sched") == 0, "课表 token 正确");

    /* 服务端相对路径 -> 设备 TF 卡路径 */
    char dev[96];
    CHECK(nr_map_rel_path("packs/m7_geo/cards.enc", dev, sizeof(dev)) == 0, "学科包路径映射成功");
    CHECK(strcmp(dev, "/subjects/m7_geo/cards.enc") == 0, "学科包映射到 /subjects");
    CHECK(nr_map_rel_path("books/xw.txt", dev, sizeof(dev)) == 0, "电子书路径映射成功");
    CHECK(strcmp(dev, "/books/xw.txt") == 0, "电子书映射到 /books");
    /* 服务端按 book_id 分目录存 -> 设备端必须压平，否则真机书架是空的 */
    CHECK(nr_map_rel_path("books/小王子/小王子.txt", dev, sizeof(dev)) == 0,
          "子目录结构的电子书路径映射成功");
    CHECK(strcmp(dev, "/books/小王子.txt") == 0,
          "子目录结构压平到 /books/<书名>.txt");
    CHECK(nr_map_rel_path("books/小王子/小王子.toc", dev, sizeof(dev)) == 0,
          "配套 .toc 路径映射成功");
    CHECK(strcmp(dev, "/books/小王子.toc") == 0,
          "配套 .toc 压平到 /books/<书名>.toc");
    CHECK(nr_map_rel_path("schedules/latest.json", dev, sizeof(dev)) == 0, "课表路径映射成功");
    CHECK(strcmp(dev, "/config/schedule.json") == 0, "课表映射到 /config/schedule.json");
    CHECK(nr_map_rel_path("unknown/x.bin", dev, sizeof(dev)) == -1, "未知前缀映射失败");

    /* 下载链接拼装 */
    char url[320];
    int n = nr_build_download_url("http://host/abbot", "tk-p1", url, sizeof(url));
    CHECK(n > 0, "下载链接拼装成功");
    CHECK(strcmp(url, "http://host/abbot/api/v1/content/download?token=tk-p1") == 0, "下载链接正确");
    CHECK(nr_build_download_url("http://host/abbot", "tk", url, 8) == -1, "链接被截断时返回 -1");
}

/* 字符串数组（books_manifest）—— 设备端靠它清掉服务端已删的书。 */
static void test_str_array(void)
{
    const char *json = "{\"pending_books\":[],"
                    "\"books_manifest\":[\"小王子\",\"Alice in Wonderland\"],"
                    "\"server_time\":123}";
    static char out[8][64];
    int count = 0;
    int rc = nr_parse_str_array(json, strlen(json), "books_manifest",
                                &out[0][0], (int)sizeof(out[0]),
                                (int)(sizeof(out) / sizeof(out[0])), &count);
    CHECK(rc == 0, "字符串数组解析返回 0");
    CHECK(count == 2, "取到 2 项");
    CHECK(strcmp(out[0], "小王子") == 0, "中文书名正确");
    CHECK(strcmp(out[1], "Alice in Wonderland") == 0, "带空格的英文名正确");
    /* 没有该字段 -> 0 项（设备端据此「一个都不删」） */
    int c2 = -1;
    nr_parse_str_array(json, strlen(json), "nope", &out[0][0],
                        (int)sizeof(out[0]), 8, &c2);
    CHECK(c2 == 0, "缺字段时取到 0 项");
}

static void test_ota_reply(void)
{
    printf("[10] OTA 检查应答解析\n");
    const char *json =
        "{\"has_update\":true,\"latest_ver\":\"1.0.1\","
        "\"sha256\":\"00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff\","
        "\"size\":826368,\"bin_url\":\"http://host/abbot/api/v1/content/download?token=tk\"}";
    nr_ota_t ota;
    CHECK(nr_parse_ota(json, strlen(json), &ota) == 0, "OTA 应答解析成功");
    CHECK(ota.has_update == true, "has_update 为真");
    CHECK(strcmp(ota.latest_ver, "1.0.1") == 0, "latest_ver 正确");
    CHECK(strlen(ota.sha256) == 64, "sha256 长度正确");
    CHECK(ota.size == 826368, "size 正确");
    CHECK(strstr(ota.bin_url, "content/download") != NULL, "bin_url 正确");

    const char *none = "{\"has_update\":false}";
    CHECK(nr_parse_ota(none, strlen(none), &ota) == 0, "无更新时解析成功");
    CHECK(ota.has_update == false, "has_update 为假");
    CHECK(ota.size == 0, "无更新时 size 为 0");
}

/* ---------- WAV 容器头 → data 起点（边下边播） ---------- */
static void test_wav_find_pcm(void)
{
    /* 标准 44 字节 WAV 头：12 + "fmt " chunk(24) + "data"(8) = 44 */
    uint8_t wav[44];
    memset(wav, 0, sizeof wav);
    memcpy(wav, "RIFF", 4);
    memcpy(wav + 8, "WAVE", 4);
    memcpy(wav + 12, "fmt ", 4);
    wav[16] = 16; /* fmt chunk size */
    memcpy(wav + 36, "data", 4);

    size_t skip = 0, need = 0;
    CHECK(nr_wav_find_pcm(wav, 12, &skip, &need) == 0, "只有 12 字节：还没到 data");
    CHECK(need > 0, "需要再读");
    CHECK(nr_wav_find_pcm(wav, 44, &skip, &need) == 1, "44 字节：定位到 data");
    CHECK(skip == 44, "data 起点 = 44");

    /* data 不在标准位置（fmt 前还有别的 chunk）：也能扫到 */
    uint8_t wav2[48];
    memset(wav2, 0, sizeof wav2);
    memcpy(wav2, "RIFF", 4);
    memcpy(wav2 + 8, "WAVE", 4);
    memcpy(wav2 + 12, "JUNK", 4);
    wav2[16] = 8; /* JUNK 8 字节 → 下一个 chunk 在 12+8+8=28 */
    memcpy(wav2 + 28, "data", 4);
    CHECK(nr_wav_find_pcm(wav2, 48, &skip, &need) == 1, "跳过 JUNK 后找到 data");
    CHECK(skip == 36, "data 起点 = 28 + 8");

    /* 不是 WAV：整段裸 PCM */
    uint8_t raw[12] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
    CHECK(nr_wav_find_pcm(raw, 12, &skip, &need) == -1, "非 WAV → -1（按裸 PCM 播）");

    /* 头异常：chunk 长度越界 */
    uint8_t bad[44];
    memset(bad, 0, sizeof bad);
    memcpy(bad, "RIFF", 4);
    memcpy(bad + 8, "WAVE", 4);
    memcpy(bad + 12, "fmt ", 4);
    bad[16] = 0xFF; bad[17] = 0xFF; bad[18] = 0xFF; bad[19] = 0x7F;
    CHECK(nr_wav_find_pcm(bad, 44, &skip, &need) == -2, "异常 chunk 长度 → -2");
}

int main(void)
{
    printf("=== abbot 设备端请求层测试（net_req）===\n");
    test_url();
    test_solve_plain();
    test_solve_plain_no_pcm();
    test_voice_plain();
    test_register_plain();
    test_bootstrap_plain();
    test_bootstrap_plain_city_code();
    test_clock_plain();
    test_json_get();
    test_server_msg();
    test_http_response();
    test_solve_result();
    test_pending_assets();
    test_str_array();
    test_ota_reply();
    test_wav_find_pcm();
    printf("\n=== %d PASS / %d FAIL ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
