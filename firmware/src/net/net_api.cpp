/**
 * net_api.cpp —— 设备端云业务请求层（Arduino / ESP32 侧实现）
 *
 * 对齐 abbot/doc/04-无线网络OTA与本地存储契约.md §六 与
 * abbot/doc/05-云端接口与AI推理引擎契约.md §3.2 / §5.1。
 *
 * 分工：
 *   - `net_client.c`（纯 C）：SHA-256 / HMAC / AES-128-CTR / Base64 / 签名 / 验签 / 解密；
 *   - `net_req.c`（纯 C）：业务明文 JSON 组装、URL 拼装、HTTP 响应解析；
 *   - 本文件（Arduino）：Wi-Fi、NTP、NVS 密钥、HTTP 收发，把上面两层串起来。
 *
 * 铁律：
 *   - 签名 PATH 恒为**纯 API 路径**（不含域名 / query / `/abbot` 挂载前缀），
 *     而实际请求 URL 带挂载前缀 —— 两端口径必须一致（doc/05 §3.2）；
 *   - `edu_stage` / `enrollment_year` / `device_remaining_quota` 由本层自动注入，
 *     调用方（UI 状态机）不感知、也不得自行拼装（doc/05 §5.1）；
 *   - 响应必须先验签再解密，验签用**原始响应体字节**；
 *   - Core 1 严禁执行阻塞式网络 —— 本文件只被 `task_net_worker`（Core 0）调用。
 */

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>

#include <stdlib.h>

#include <sys/time.h>

#include "clock_guard.h"

#include <esp_heap_caps.h>
#include <esp_system.h>
#include <time.h>

#include <stdlib.h>
#include <strings.h>
#include <mbedtls/sha256.h>
#include <mbedtls/version.h>
#include <string.h>

/* configTime 在 core 2.x 里由 esp32-hal-time.h 声明；该头文件不一定在 include 路径上，
 * 所以先探测再决定要不要自己声明（签名与 IDF 一致，重复声明合法）。 */
#if defined(__has_include)
#  if __has_include("esp32-hal-time.h")
#    include "esp32-hal-time.h"
#    define ABBOT_HAVE_ESP32_HAL_TIME 1
#  endif
#endif
#ifndef ABBOT_HAVE_ESP32_HAL_TIME
extern "C" void configTime(long gmtOffset_sec, int daylightOffset_sec,
                            const char *server1, const char *server2, const char *server3);
#endif

#include "net_api.h"
#include "wifi_model.h"
#include "net_client.h"
#include "audio_retry.h"
#include "net_req.h"
#include "cards.h"
#include "ui_data.h"
#include "ui_router.h"  /* UI_VOICE_STATE_PLAYING：流式起播时通知 UI 状态行 */
#include "hal_interfaces.h"
#include "hal_shared.h"

/* ===================== 常量 ===================== */

#define NET_TAG "abbot_net"

#define NVS_NS_AUTH   "auth_cfg"   /* 设备密钥 + 网关地址（doc/04 §1） */
#define NVS_NS_WIFI   "wifi_cfg"   /* 已保存热点 */

/* 时钟基线与上次校时（doc/04 §1.3）。 */
#define NVS_NS_CLOCK       "sys_clock"
#define NVS_KEY_CLOCK_BASE "clock_base" /* 整点检查点：最近一次可信时钟基线 */
#define NVS_KEY_LAST_NTP   "last_ntp"   /* 最近一次成功校时（UTC Unix 秒） */
#define NVS_KEY_SECRET   "device_secret"
#define NVS_KEY_BOOTSTRAP "bootstrap_key"  /* 引导密钥：只用于登记时证明「是我」 */
#define NVS_KEY_HOST     "gateway_host"
#define NVS_KEY_MOUNT    "gateway_mount"
#define NVS_KEY_DEVICE   "device_id"

#define DEFAULT_GATEWAY_HOST  "ruohan.site"
#define DEFAULT_GATEWAY_MOUNT "/abbot"
#define GATEWAY_PORT          80

#define NET_RESP_BUF_SIZE 12288

/* 网络层临时大缓冲：优先放 PSRAM —— 内部 RAM 要留给摄像头 30KB 连续 DMA 块 */
static void *net_tmp_alloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = malloc(n);
    }
    return p;
}
#define NET_HTTP_TIMEOUT_MS 20000

/* 单次资产下载的体积上限。
 * 语音音频正常 1~3 秒（约 30~100KB），给到 2MB 已经很宽松；
 * 没有上限时会照着 Content-Length 去 malloc —— 一个异常的响应头
 * 就能把 PSRAM 一次吃光，连累预览缓冲和录音缓冲。 */
#define NET_ASSET_MAX_BYTES (2 * 1024 * 1024)

/* ===================== 内部状态 ===================== */

static WifiConnState g_wifi_state = WIFI_STATE_DISCONNECTED;
static char g_device_id[40] = { 0 };

/** HTTP 往返的静态声明（实现见文件后半段，自动登记要先用到）。 */
static bool net_http_exchange(const char *host, const char *method, const char *url,
                              const char *timestamp, const char *signature,
                              const char *body, size_t body_len,
                              bool need_sign, size_t *resp_len, nr_http_response_t *parsed);

static nr_profile_t g_profile;
static int  g_remaining_quota = -1;   /* 网关下发的剩余配额；-1 = 尚未联网同步过 */
static bool g_profile_loaded = false;

/* 上报用的城市名（doc/05 §5.2）。空串 = 没设置过，心跳明文里不带这个字段。 */
static char g_city[32] = { 0 };
static char g_city_code[16] = { 0 };

/* 共享响应缓冲：只由 net 任务串行使用，不做重入保护。
 *
 * 2026-12-16：从 12KB 静态 .bss 改成**第一次使用时在 PSRAM 分配**。
 * 内部 RAM 要留给摄像头 DMA（见 hal_camera.cpp 的 guard 说明）——
 * 静态数组在 .bss 里直接吃掉的是内部 RAM，搬去 PSRAM 后内部堆多出 12KB。
 * 用宏包一层：原来的 g_resp[...] 写法一行都不用改。 */
static char *s_resp_buf = NULL;
static char *net_resp_buf(void)
{
    if (s_resp_buf == NULL) {
        s_resp_buf = (char *)heap_caps_malloc(NET_RESP_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_resp_buf == NULL) {
            s_resp_buf = (char *)malloc(NET_RESP_BUF_SIZE); /* PSRAM 不可用就退回内部堆 */
        }
    }
    return s_resp_buf;
}
#define g_resp net_resp_buf()
/* 服务端返回 4002「设备未登记」时置位（见 net_post_encrypted_json） */
static bool s_unregistered_seen = false;

/* ===================== 小工具 ===================== */

/**
 * 安全字符串拷贝。
 * 不用 `snprintf(dst, cap, "%s", src)` —— 目标定长时 GCC 会因为「源长度未知」
 * 报 -Wformat-truncation，-Werror 下直接编译失败。
 */
static void net_str_copy(char *dst, size_t dst_cap, const char *src)
{
    if (dst == NULL || dst_cap == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= dst_cap) {
        n = dst_cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/** 写两位十进制（不依赖 printf 家族，避免 -Wformat-truncation）。 */
static void net_put2(char *p, unsigned v)
{
    p[0] = (char)('0' + ((v / 10) % 10));
    p[1] = (char)('0' + (v % 10));
}

/** 写四位十进制。 */
static void net_put4(char *p, unsigned v)
{
    p[0] = (char)('0' + ((v / 1000) % 10));
    p[1] = (char)('0' + ((v / 100) % 10));
    p[2] = (char)('0' + ((v / 10) % 10));
    p[3] = (char)('0' + (v % 10));
}

/**
 * 把 Unix 时间戳格式化成 UTC+8 的 `YYYY-MM-DDTHH:MM:SS`。
 * 固定偏移 +8，不走 gmtime/localtime（不依赖时区数据），也不用 printf。
 */
static void net_local_time_utc8(time_t epoch, char *out, size_t cap)
{
    if (out == NULL || cap < 20) {
        if (out != NULL && cap > 0) {
            out[0] = '\0';
        }
        return;
    }
    long long local = (long long)epoch + 28800LL;   /* UTC+8 = 28800 秒 */
    long long days = local / 86400LL;
    long long secs = local % 86400LL;
    if (secs < 0) {
        secs += 86400LL;
        days -= 1;
    }
    /* civil_from_days（Howard Hinnant 算法）：days since 1970-01-01 -> 年月日 */
    long long z = days + 719468;
    long long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned long long doe = (unsigned long long)(z - era * 146097);
    unsigned long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long y = (long long)yoe + era * 400;
    unsigned long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned long long mp = (5 * doy + 2) / 153;
    unsigned long long d = doy - (153 * mp + 2) / 5 + 1;
    unsigned long long m = mp + (mp < 10 ? 3 : -9);
    if (m <= 2) {
        y += 1;
    }
    net_put4(out, (unsigned)y);
    out[4] = '-';
    net_put2(out + 5, (unsigned)m);
    out[7] = '-';
    net_put2(out + 8, (unsigned)d);
    out[10] = 'T';
    net_put2(out + 11, (unsigned)(secs / 3600));
    out[13] = ':';
    net_put2(out + 14, (unsigned)((secs % 3600) / 60));
    out[16] = ':';
    net_put2(out + 17, (unsigned)(secs % 60));
    out[19] = '\0';
}

static bool hex_decode(const char *hex, uint8_t *out, size_t out_len)
{
    size_t n = strlen(hex);
    if (n != out_len * 2) {
        return false;
    }
    for (size_t i = 0; i < out_len; i++) {
        int hi = -1;
        int lo = -1;
        char a = hex[i * 2];
        char b = hex[i * 2 + 1];
        if (a >= '0' && a <= '9') { hi = a - '0'; }
        else if (a >= 'a' && a <= 'f') { hi = a - 'a' + 10; }
        else if (a >= 'A' && a <= 'F') { hi = a - 'A' + 10; }
        if (b >= '0' && b <= '9') { lo = b - '0'; }
        else if (b >= 'a' && b <= 'f') { lo = b - 'a' + 10; }
        else if (b >= 'A' && b <= 'F') { lo = b - 'A' + 10; }
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

/** 设备唯一标识：取芯片 eFuse MAC，形如 `esp32s3_a1b2c3d4`。 */
const char *net_device_id(void)
{
    if (g_device_id[0] == '\0') {
        uint64_t mac = ESP.getEfuseMac();
        snprintf(g_device_id, sizeof g_device_id, "esp32s3_%04x%04x",
                 (unsigned)((mac >> 32) & 0xFFFF), (unsigned)(mac & 0xFFFF));
    }
    return g_device_id;
}

static void nvs_get_str(const char *ns, const char *key, char *out, size_t cap, const char *fallback)
{
    Preferences prefs;
    if (!prefs.begin(ns, false)) {
        net_str_copy(out, cap, fallback);
        return;
    }
    String v = prefs.isKey(key) ? prefs.getString(key, fallback) : String(fallback);
    prefs.end();
    net_str_copy(out, cap, v.c_str());
}

static void nvs_set_str(const char *ns, const char *key, const char *value)
{
    Preferences prefs;
    if (!prefs.begin(ns, false)) {
        return;
    }
    prefs.putString(key, value);
    prefs.end();
}

static void nvs_remove_key(const char *ns, const char *key)
{
    Preferences prefs;
    if (!prefs.begin(ns, false)) {
        return;
    }
    prefs.remove(key);
    prefs.end();
}
static uint64_t nvs_get_u64(const char *ns, const char *key, uint64_t fallback)
{
    char buf[32];
    nvs_get_str(ns, key, buf, sizeof buf, "");
    if (buf[0] == '\0') {
        return fallback;
    }
    return (uint64_t)strtoull(buf, NULL, 10);
}

static void nvs_set_u64(const char *ns, const char *key, uint64_t value)
{
    char buf[32];
    snprintf(buf, sizeof buf, "%llu", (unsigned long long)value);
    nvs_set_str(ns, key, buf);
}

/* ===================== 时钟熔断与低磨损检查点（doc/04 §1.3） ===================== */

bool net_clock_is_unverified(void)
{
    return clock_guard_is_unverified();
}

bool net_clock_boot_init(void)
{
    uint64_t last_ntp = nvs_get_u64(NVS_NS_CLOCK, NVS_KEY_LAST_NTP, 0);

    time_t now = 0;
    time(&now);
    clock_guard_boot((uint64_t)now, last_ntp, CLOCK_GUARD_UNVERIFIED_DAYS);

    if (clock_guard_is_unverified()) {
        /* 熔断：离线功能照常，只暂缓加密端云业务请求。
         * 注意 —— 这里不从 NVS 恢复 RTC：恢复一个陈旧基线会造出
         * 「看起来正常但偏移几小时」的时钟，那正是 4001 验签死锁的成因。 */
        Serial.printf("[%s] clock unverified (last_ntp=%llu)\n", NET_TAG,
                      (unsigned long long)last_ntp);
    }
    return !clock_guard_is_unverified();
}

void net_clock_note_verified(void)
{
    time_t now = 0;
    time(&now);
    uint64_t e = (uint64_t)now;
    clock_guard_mark_verified(e);
    nvs_set_u64(NVS_NS_CLOCK, NVS_KEY_LAST_NTP, e);
    nvs_set_u64(NVS_NS_CLOCK, NVS_KEY_CLOCK_BASE, e);
}

bool net_clock_checkpoint_if_due(void)
{
    time_t now = 0;
    time(&now);
    uint64_t e = (uint64_t)now;
    if (e < CLOCK_GUARD_MIN_VALID_EPOCH) {
        return false; /* 时钟不可信时不写基线，避免把坏值写进 NVS */
    }
    if (!clock_guard_checkpoint_due(e)) {
        return false;
    }
    clock_guard_mark_checkpoint(e);
    nvs_set_u64(NVS_NS_CLOCK, NVS_KEY_CLOCK_BASE, e);
    return true;
}

/* ===================== 校时上报（doc/05 §5.3） =====================
 *
 * 设备自己的 RTC + NVS 才是时钟权威（doc/04 §1.3）；服务端只存一份**副本**
 * 用于对账与排查时钟漂移，不参与熔断判定、也不改写服务端自己的时钟。
 *
 * 上报**必须**走 net worker（Core 0）—— 这里面是阻塞式 HTTP，Core 1 严禁执行。
 * 待补报标记只放内存：设备重启后连 RTC 基线都不恢复（doc/04 §1.3 不从 NVS
 * 恢复 RTC），标记与设备自身时钟同生命周期，不另占 NVS 写入预算。
 *
 * 标记只用 **bool**（不存 epoch）：标记在 Core 1 写、Core 0 读，64 位量跨核读
 * 可能撕裂；上报的 epoch 直接取设备**当前**墙钟（time()）—— 那才是设备此刻
 * 认为的几点，也是对账要的语义。
 */
static volatile bool s_clock_report_pending = false;  /* true = 有校时待上报 */

/* 挂起一次服务端校时上报（doc/05 §5.3）。 */
static void net_clock_report_mark(void)
{
    s_clock_report_pending = true;
}

bool net_clock_report_pending(void)
{
    if (!s_clock_report_pending) {
        return false;
    }
    if (!net_is_paired()) {
        return false;   /* 没密钥签不了名 */
    }
    if (WiFi.status() != WL_CONNECTED) {
        return false;   /* 没联网：留着标记，下轮再试 */
    }

    time_t now = 0;
    time(&now);
    uint64_t epoch = (uint64_t)now;
    if (epoch < CLOCK_GUARD_MIN_VALID_EPOCH) {
        return false;   /* 时钟还不可信，不报脏数据 */
    }

    char local_time[32];
    net_local_time_utc8(now, local_time, sizeof local_time);
    /* 设备端已移除「手动校时」入口（F9-1），校时来源恒为 NTP。 */
    const char *source = "ntp";

    int need = nr_build_clock_plain((long long)epoch, local_time, source, NULL, 0);
    if (need <= 0) {
        return false;
    }
    char *plain = (char *)net_tmp_alloc((size_t)need);
    if (plain == NULL) {
        return false;
    }
    if (nr_build_clock_plain((long long)epoch, local_time, source, plain, (size_t)need) < 0) {
        free(plain);
        return false;
    }

    int biz = -1;
    char *resp = NULL;
    bool ok = net_post_encrypted_json(NR_PATH_CLOCK, plain, &biz, &resp);
    free(plain);
    if (resp != NULL) {
        free(resp);
    }
    if (!ok || biz != 0) {
        Serial.printf("[%s] clock report failed (biz=%d)\n", NET_TAG, biz);
        return false;   /* 留着标记，下次再报 */
    }
    s_clock_report_pending = false;
    return true;
}

bool net_clock_gate_user_request(const char *tag)
{
    if (!net_clock_is_unverified()) {
        return true;
    }
    Serial.printf("[%s] clock unverified, blocked %s\n", NET_TAG, tag ? tag : "-");
    return false;
}


static bool net_load_secret(uint8_t secret[NC_SECRET_LEN])
{
    char hex[NC_SECRET_LEN * 2 + 1] = { 0 };
    nvs_get_str(NVS_NS_AUTH, NVS_KEY_SECRET, hex, sizeof hex, "");
    if (hex[0] == '\0') {
        return false;
    }
    return hex_decode(hex, secret, NC_SECRET_LEN);
}

/*
 * 引导密钥（bootstrap key）：设备自己生成、只存在 NVS 里，**明文永不上网**。
 *
 * 用途：登记接口是无鉴权的（设备开机自报身份）。服务端要能区分
 * 「真设备在重试登记」和「外人拿着 device_id 来冒领密钥」——
 * 就靠这个密钥算出来的 HMAC（proof）。
 * 设备丢了密钥（NVS 被清）→ proof 变了 → 服务端拒绝回吐密钥 →
 * 需要管理台「解绑」后重新登记（这是合理的：清 NVS 等于换了一台设备）。
 */
/* 本地已装书单（JSON 数组，书名去掉后缀）：上报服务端，已在本地的书不再下发。 */
/* 本地已装学科包清单（JSON 数组）：/subjects 下有 meta.json 的子目录就是包。
 * net 任务不直接扫盘，走 ui_data_list_files / ui_data_file_exists（存储队列）。 */
static const char *net_local_packs_json(void)
{
    static char j[512];
    static ui_data_file_t files[UI_DATA_MAX_FILES];
    uint32_t n = 0;
    size_t off = 1;
    j[0] = 91;
    if (ui_data_list_files("/subjects", files, UI_DATA_MAX_FILES, &n) == UI_DATA_OK) {
        for (uint32_t i = 0; i < n; i++) {
            const char *name = files[i].name;
            size_t len = strlen(name);
            if (len == 0 || len >= 56) {
                continue;
            }
            if (len > 5 && strcasecmp(name + len - 5, ".json") == 0) {
                continue;
            }
            char meta[96];
            snprintf(meta, sizeof meta, "/subjects/%s/meta.json", name);
            if (ui_data_file_exists(meta) != UI_DATA_OK) {
                continue;
            }
            if (off + len + 8 >= sizeof j) {
                break;
            }
            if (off > 1) {
                j[off++] = 44;
            }
            j[off++] = 34;
            memcpy(j + off, name, len);
            off += len;
            j[off++] = 34;
        }
    }
    j[off++] = 93;
    j[off] = 0;
    return j;
}

/* 本地已装学科包清单（JSON 数组）：/subjects 下有 meta.json 的子目录就是包。 */

static const char *net_local_books_json(void)
{
    static char j[768];
    static ui_data_file_t files[UI_DATA_MAX_FILES];
    uint32_t n = 0;
    size_t off = 1;
    j[0] = 91;
    if (ui_data_list_files(UI_DATA_DIR_BOOKS, files, UI_DATA_MAX_FILES, &n) == UI_DATA_OK) {
        for (uint32_t i = 0; i < n; i++) {
            const char *name = files[i].name;
            size_t len = strlen(name);
            size_t blen = 0;
            if (len > 5 && strcmp(name + len - 4, ".txt") == 0) {
                blen = len - 4;
            } else if (len > 6 && strcmp(name + len - 5, ".epub") == 0) {
                blen = len - 5;
            } else {
                continue;
            }
            if (blen >= 56 || off + blen + 8 >= sizeof j) {
                continue;
            }
            if (off > 1) {
                j[off++] = 44;
            }
            j[off++] = 34;
            memcpy(j + off, name, blen);
            off += blen;
            j[off++] = 34;
        }
    }
    j[off++] = 93;
    j[off] = 0;
    return j;
}

static bool net_bootstrap_key(uint8_t key[NC_SECRET_LEN])
{
    char hex[NC_SECRET_LEN * 2 + 1] = { 0 };
    nvs_get_str(NVS_NS_AUTH, NVS_KEY_BOOTSTRAP, hex, sizeof hex, "");
    if (hex[0] != '\0' && hex_decode(hex, key, NC_SECRET_LEN)) {
        return true;
    }
    /* 第一次开机（或 NVS 被清）→ 生成一把新的并落盘。
     * 用 IDF 的硬件随机源（esp_random），不用 LCG 的 random() ——
     * 这把密钥是「持有证明」的根，必须不可预测。 */
    uint8_t raw[NC_SECRET_LEN];
    for (size_t i = 0; i < sizeof raw; i += 4) {
        uint32_t v = esp_random();
        for (size_t k = 0; k < 4 && (i + k) < sizeof raw; k++) {
            raw[i + k] = (uint8_t)((v >> (k * 8)) & 0xFF);
        }
    }
    /* 本文件只有 hex_decode，这里就地编码一次 */
    static const char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof raw; i++) {
        hex[i * 2] = kHex[(raw[i] >> 4) & 0x0F];
        hex[i * 2 + 1] = kHex[raw[i] & 0x0F];
    }
    hex[sizeof raw * 2] = '\0';
    nvs_set_str(NVS_NS_AUTH, NVS_KEY_BOOTSTRAP, hex);
    memcpy(key, raw, sizeof raw);
    return true;
}

/* proof = HMAC-SHA256(引导密钥, device_id) 的十六进制 */
static bool net_register_proof(const char *device_id, char out[NC_SIGNATURE_HEX_LEN + 1])
{
    uint8_t key[NC_SECRET_LEN];
    if (device_id == NULL || device_id[0] == '\0') {
        return false;
    }
    if (!net_bootstrap_key(key)) {
        return false;
    }
    return nc_hmac_sha256_hex(key, NC_SECRET_LEN, (const uint8_t *)device_id,
                              strlen(device_id), out) == NC_OK;
}

static void net_gateway(char *host, size_t host_cap, char *mount, size_t mount_cap)
{
    nvs_get_str(NVS_NS_AUTH, NVS_KEY_HOST, host, host_cap, DEFAULT_GATEWAY_HOST);
    nvs_get_str(NVS_NS_AUTH, NVS_KEY_MOUNT, mount, mount_cap, DEFAULT_GATEWAY_MOUNT);
}

/* ===================== Wi-Fi =====================
 *
 * 分核（doc/02 §4.1）：Wi-Fi 的驱动调用一律在**网络任务（Core 0）**里做；
 * UI 核（Core 1）只提交请求、读状态，绝不阻塞。
 *
 * 跨核数据用「双槽 + 序号」搬运：写方写一个槽位再翻序号，
 * 读方读当前槽位 —— 避免读到写了一半的数据（不引裸共享变量乱写）。
 */

/* 扫描缓存：最多记 16 个热点 */
#define WIFI_SCAN_CACHE_MAX 16
/* 全量暂存：驱动扫到的热点可能超过缓存上限 —— 先全量拉下来去重排序，再裁到上限。
 * （旧做法是「读满 16 条就截断，再排序」—— 环境下热点一多，最强 / 可连的热点
 *   反而可能被提前切掉。） */
#define WIFI_SCAN_RAW_MAX 24
/* 连接超时（doc/03 §三：连接热点 12 秒） */
#define WIFI_CONNECT_TIMEOUT_MS 12000
/* 扫描最短时长（毫秒）：WiFi.scanComplete() 在核心刚启动扫描时可能先回 0，
 * 这里用一个下限把它挡掉（真扫描一般 2~4 秒），免得把「还没扫完」当成「一个都没扫到」。 */
#define WIFI_SCAN_MIN_MS 1200

static volatile bool g_scan_requested = false;  /* UI 请求扫描 */
static bool g_scan_running = false;             /* 网络任务：正在扫 */
static struct WifiApInfo g_scan_stage[WIFI_SCAN_CACHE_MAX];  /* 暂存（静态，不占栈） */
static struct WifiApInfo g_scan_raw[WIFI_SCAN_RAW_MAX];    /* 全量暂存（去重排序前） */
static struct WifiApInfo g_scan_slots[2][WIFI_SCAN_CACHE_MAX];
static int g_scan_count_slots[2] = { 0, 0 };
static bool g_scan_valid_slots[2] = { false, false };
static volatile uint32_t g_scan_published = 0;  /* 当前发布的槽位号 */
static volatile uint32_t g_scan_seq = 0;       /* 每完成一次扫描 +1（UI 靠它判新结果） */
static uint32_t g_scan_started_ms = 0;         /* 本次扫描开始时刻 */

/* 连接请求：双槽 + 提交序号 */
static char g_conn_ssid_slots[2][33];
static char g_conn_pass_slots[2][65];
static volatile uint32_t g_conn_submitted = 0;  /* UI 提交了几次 */
static uint32_t g_conn_taken = 0;               /* 网络任务取走了几次 */

/* 连接过程 */
static bool g_conn_active = false;
static uint32_t g_conn_deadline = 0;
static char g_conn_ssid_cur[33];
static char g_conn_pass_cur[65];
static volatile uint32_t g_conn_result_seq = 0;  /* 每次出结果 +1 */
static volatile int g_conn_result = 0;          /* 1 = 连上，-1 = 没连上 */

/** 发起连接（不阻塞）：只在后台启动连接，结果由 net_wifi_connect_poll 读。 */
static bool net_wifi_connect_begin(const char *ssid, const char *password);

void net_wifi_init_auto_connect()
{
    /* 诊断（2026-12-17）：WiFi 起不来（Expected to init 4 rx buffer, actual is 3 /
     * esp_wifi_init 257=NO_MEM）就是内部 RAM 不够 —— 把起步前的余量打出来。 */
    Serial.printf("[%s] wifi init begin: internal_free=%u largest=%u\n", NET_TAG,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    WiFi.mode(WIFI_STA);
    Serial.printf("[%s] wifi init done: internal_free=%u largest=%u\n", NET_TAG,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    WiFi.setAutoReconnect(true);
    WiFi.setSleep(false);   /* 交互设备要低延迟，别为了省电把连接打盹 */

    char ssid[33] = { 0 };
    char pass[65] = { 0 };
    nvs_get_str(NVS_NS_WIFI, "ssid", ssid, sizeof ssid, "");
    nvs_get_str(NVS_NS_WIFI, "pass", pass, sizeof pass, "");
    if (ssid[0] != '\0') {
        /* 不阻塞：只发起连接，后续由 net_wifi_connect_poll 推进 */
        net_wifi_connect_begin(ssid, pass);
    } else {
        g_wifi_state = WIFI_STATE_DISCONNECTED;
    }
}

void net_wifi_start_async_scan()
{
    g_wifi_state = WIFI_STATE_SCANNING;
    g_scan_started_ms = millis();
    WiFi.scanNetworks(true, false);   /* 异步扫描，不阻塞调用方 */
}

int net_wifi_get_scan_results(WifiApInfo *out_list, int max_count)
{
    if (out_list == NULL || max_count <= 0) {
        return 0;
    }
    int n = WiFi.scanComplete();
    if (n < 0) {
        return -1;  /* 还在扫 */
    }
    if ((uint32_t)(millis() - g_scan_started_ms) < WIFI_SCAN_MIN_MS) {
        return -1;  /* 核心刚启动扫描时会先回 0，还没真扫完 */
    }
    int raw = (n < WIFI_SCAN_RAW_MAX) ? n : WIFI_SCAN_RAW_MAX;
    for (int i = 0; i < raw; i++) {
        uint8_t idx = (uint8_t)i;
        net_str_copy(g_scan_raw[i].ssid, sizeof g_scan_raw[i].ssid, WiFi.SSID(idx).c_str());
        g_scan_raw[i].rssi = WiFi.RSSI(idx);
        uint8_t enc = (uint8_t)WiFi.encryptionType(idx);
        g_scan_raw[i].is_encrypted = (enc != (uint8_t)WIFI_AUTH_OPEN);
        g_scan_raw[i].is_saved = false;
    }
    WiFi.scanDelete();
    /* 先全量去重 + 按信号排序，再裁到上限：
     * 同名 SSID 只留信号最强的一个，整体信号强的在前。
     * （排序去重在 wifi_model —— 纯逻辑，主机侧有单测守着。） */
    int kept = wifi_model_sort_aps(g_scan_raw, raw);
    int count = (kept < max_count) ? kept : max_count;
    if (count > 0) {
        memcpy(out_list, g_scan_raw, (size_t)count * sizeof(struct WifiApInfo));
    }
    if (g_wifi_state == WIFI_STATE_SCANNING) {
        g_wifi_state = (WiFi.status() == WL_CONNECTED) ? WIFI_STATE_CONNECTED : WIFI_STATE_DISCONNECTED;
    }
    return count;
}

/* ---------- 跨核请求 / 缓存（UI 核 ↔ 网络任务） ---------- */

void net_wifi_request_scan(void)
{
    g_scan_requested = true;
}

int net_wifi_service_scan(void)
{
    if (g_scan_requested) {
        g_scan_requested = false;
        g_scan_running = true;
        net_wifi_start_async_scan();
    }
    if (!g_scan_running) {
        return g_scan_count_slots[g_scan_published];
    }
    int n = net_wifi_get_scan_results(g_scan_stage, WIFI_SCAN_CACHE_MAX);
    if (n < 0) {
        return -1;   /* 还在扫 */
    }
    uint32_t slot = (g_scan_published + 1) % 2;
    memcpy(g_scan_slots[slot], g_scan_stage, (size_t)n * sizeof(struct WifiApInfo));
    g_scan_count_slots[slot] = n;
    g_scan_valid_slots[slot] = true;
    g_scan_published = slot;   /* 发布 */
    g_scan_seq++;
    g_scan_running = false;
    return n;
}

int net_wifi_get_cached_scan(WifiApInfo *out, int max_count)
{
    if (out == NULL || max_count <= 0) {
        return 0;
    }
    uint32_t slot = g_scan_published;
    int n = g_scan_count_slots[slot];
    if (n > max_count) {
        n = max_count;
    }
    memcpy(out, g_scan_slots[slot], (size_t)n * sizeof(struct WifiApInfo));
    return n;
}

bool net_wifi_scan_cache_ready(void)
{
    return g_scan_valid_slots[g_scan_published];
}

uint32_t net_wifi_scan_seq(void)
{
    return g_scan_seq;
}

bool net_wifi_submit_connect(const char *ssid, const char *password)
{
    if (ssid == NULL || ssid[0] == '\0') {
        return false;
    }
    uint32_t n = g_conn_submitted + 1;
    uint32_t slot = n % 2;
    net_str_copy(g_conn_ssid_slots[slot], sizeof g_conn_ssid_slots[slot], ssid);
    net_str_copy(g_conn_pass_slots[slot], sizeof g_conn_pass_slots[slot],
                 password ? password : "");
    g_conn_submitted = n;   /* 发布 */
    return true;
}

bool net_wifi_service_connect(void)
{
    if (g_conn_submitted == g_conn_taken) {
        return false;   /* 没有新请求 */
    }
    uint32_t n = g_conn_submitted;
    uint32_t slot = n % 2;
    net_str_copy(g_conn_ssid_cur, sizeof g_conn_ssid_cur, g_conn_ssid_slots[slot]);
    net_str_copy(g_conn_pass_cur, sizeof g_conn_pass_cur, g_conn_pass_slots[slot]);
    g_conn_taken = n;
    net_wifi_connect_begin(g_conn_ssid_cur, g_conn_pass_cur);
    return true;
}

/** 发起连接（不阻塞）：只在后台启动连接，结果由 net_wifi_connect_poll 读。 */
static bool net_wifi_connect_begin(const char *ssid, const char *password)
{    if (ssid == NULL || ssid[0] == '\0') {
        return false;
    }
    net_str_copy(g_conn_ssid_cur, sizeof g_conn_ssid_cur, ssid);
    net_str_copy(g_conn_pass_cur, sizeof g_conn_pass_cur, password ? password : "");
    g_wifi_state = WIFI_STATE_CONNECTING;
    g_conn_active = true;
    g_conn_deadline = millis() + WIFI_CONNECT_TIMEOUT_MS;
    WiFi.begin(ssid, password ? password : "");
    return true;
}

int net_wifi_connect_poll(void)
{
    if (!g_conn_active) {
        return (g_wifi_state == WIFI_STATE_CONNECTED) ? 1 : 0;
    }
    if (WiFi.status() == WL_CONNECTED) {
        g_conn_active = false;
        g_wifi_state = WIFI_STATE_CONNECTED;
        /* 连上了才落盘凭据：密码不写日志 */
        nvs_set_str(NVS_NS_WIFI, "ssid", g_conn_ssid_cur);
        nvs_set_str(NVS_NS_WIFI, "pass", g_conn_pass_cur);
        g_conn_result = 1;
        g_conn_result_seq++;
        return 1;
    }
    if ((int32_t)(millis() - g_conn_deadline) >= 0) {
        /* 超时了，但驱动此刻说「已连上」→ 按连上处理（DHCP 慢 / 弱网边缘）。 */
        if (WiFi.status() == WL_CONNECTED) {
            g_conn_active = false;
            g_wifi_state = WIFI_STATE_CONNECTED;
            nvs_set_str(NVS_NS_WIFI, "ssid", g_conn_ssid_cur);
            nvs_set_str(NVS_NS_WIFI, "pass", g_conn_pass_cur);
            g_conn_result = 1;
            g_conn_result_seq++;
            return 1;
        }
        g_conn_active = false;
        /* 只有驱动明确说「认证失败」才标 AUTH_FAILED —— 那是终态，要用户换密码。
         * 其余（还在连 / 说不清原因）标未连接：这样慢网后来连上了，
         * wifi_model_link_state 能把它回正，不会永远卡在「认证失败」。 */
        g_wifi_state = (WiFi.status() == WL_CONNECT_FAILED)
                           ? WIFI_STATE_AUTH_FAILED
                           : WIFI_STATE_DISCONNECTED;
        g_conn_result = -1;
        g_conn_result_seq++;
        return -1;
    }
    return 0;
}

uint32_t net_wifi_connect_result_seq(void)
{
    return g_conn_result_seq;
}

int net_wifi_connect_result(void)
{
    return g_conn_result;
}

bool net_wifi_get_saved_ssid(char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return false;
    }
    out[0] = '\0';
    char ssid[33] = { 0 };
    nvs_get_str(NVS_NS_WIFI, "ssid", ssid, sizeof ssid, "");
    if (ssid[0] == '\0') {
        return false;
    }
    net_str_copy(out, cap, ssid);
    return true;
}

/* ===================== 设备状态快照（顶部状态栏用） ===================== */

/*
 * Core 0（网络任务）采集，Core 1（UI 核）只读副本。
 *
 * 电量读 MAX17043 走 I2C，**不能在 UI 核读**：MAX17043 与 OV5640 共享
 * I2C_NUM_0，拍照期间总线被占，hal_power_read_battery 拿不到锁就超时。
 * Wi-Fi 状态同理 —— 驱动只在网络任务里碰。
 *
 * 跨核拷贝用 seq 号做 seqlock：写方先 +1（奇数 = 正在写），写完再 +1（偶数）；
 * 读方读到奇数或前后 seq 不一致就重读一次。
 */
static net_device_status_t s_dev_status;
static volatile uint32_t s_dev_status_seq = 0;
static int s_battery_soc = -1;   /* 电量缓存：Core 0 私有 */

void net_poll_device_status(void)
{
    uint32_t now = millis();
    static uint32_t next_batt_ms = 0;
    net_device_status_t st;

    st.wifi_state = (int)net_wifi_get_state();
    st.ssid[0] = '\0';
    if (st.wifi_state == WIFI_STATE_CONNECTED) {
        /* 当前连接的 SSID = 本次连接请求里用的那个（连上时写进了 NVS）。 */
        net_str_copy(st.ssid, sizeof(st.ssid), g_conn_ssid_cur);
    }
    st.battery_soc = s_battery_soc;

    /* 电量读 I2C：60 秒一次 —— 够用，也别在总线上挤摄像头。 */
    if ((int32_t)(now - next_batt_ms) >= 0) {
        next_batt_ms = now + 60000;
        float volts = 0.0f;
        uint8_t soc = 0;
        if (hal_power_read_battery(&volts, &soc) == HAL_OK) {
            s_battery_soc = (int)soc;
            st.battery_soc = s_battery_soc;
        }
    }

    s_dev_status_seq++;            /* 奇数 = 正在写 */
    __sync_synchronize();
    s_dev_status = st;
    __sync_synchronize();
    s_dev_status_seq++;            /* 偶数 = 写完 */
}

bool net_get_device_status(net_device_status_t *out)
{
    if (out == NULL) {
        return false;
    }
    int i;
    for (i = 0; i < 3; i++) {
        uint32_t s1 = s_dev_status_seq;
        __sync_synchronize();
        if ((s1 & 1u) != 0u) {
            continue;              /* 写方正在写，重读 */
        }
        *out = s_dev_status;
        __sync_synchronize();
        if (s_dev_status_seq == s1) {
            return true;          /* 拷贝期间没被改过，有效 */
        }
    }
    /* 连续三次撞上写入：**不动 out** —— 半截快照比旧快照更糟
     * （SSID 可能被抄成半行乱码，直接上屏）。调用方应沿用自己上一次的副本。 */
    return false;
}

bool net_wifi_connect_and_save(const char *ssid, const char *password)
{
    if (ssid == NULL || ssid[0] == '\0') {
        return false;
    }
    if (!net_wifi_connect_begin(ssid, password)) {
        return false;
    }
    /* 兼容旧调用方：这里才阻塞（只在网络任务里用，UI 不用这个函数） */
    while (net_wifi_connect_poll() == 0) {
        delay(200);
    }
    return net_wifi_get_state() == WIFI_STATE_CONNECTED;
}

WifiConnState net_wifi_get_state()
{
    /* 与驱动实际状态对齐（F3-3 走查发现）：
     *   驱动开着 setAutoReconnect(true) —— 掉线后它会自己把连接建回来，
     *   但固件的状态变量原先不会跟着回正，一断就永远显示「未连接」。
     *   规则写在 wifi_model.c（纯逻辑，主机侧有单测），UI 与 net 共用同一口径。 */
    g_wifi_state = wifi_model_link_state(g_wifi_state, WiFi.status() == WL_CONNECTED);
    return g_wifi_state;
}

int8_t net_wifi_get_rssi()
{
    if (WiFi.status() != WL_CONNECTED) {
        return 0;
    }
    return (int8_t)WiFi.RSSI();
}

/* ===================== NTP 与登记 ===================== */

static bool net_sync_ntp_time_ms(uint32_t timeout_ms)
{
    /* doc/04 §1：连上 Wi-Fi 后自动向国内 NTP 校时（UTC+8） */
    configTime(8 * 3600, 0, "ntp.aliyun.com", "cn.pool.ntp.org");

    time_t now = 0;
    uint32_t start = millis();
    while ((millis() - start) < timeout_ms) {
        time(&now);
        if (now > 1700000000) {   /* 2023-11-14 之后才算校时成功 */
            net_clock_note_verified();
            /* NTP 校时也挂一次上报（doc/05 §5.3，source="ntp"）——
             * 服务端据此知道设备此刻认为几点，用于对账。 */
            net_clock_report_mark();
            return true;
        }
        delay(500);
    }
    Serial.printf("[%s] NTP 校时失败\n", NET_TAG);
    return false;
}

bool net_sync_ntp_time()
{
    return net_sync_ntp_time_ms(15000);
}

bool net_clock_retry_sync(uint32_t timeout_ms)
{
    return net_sync_ntp_time_ms(timeout_ms);
}

/**
 * 从「明文信封」应答里取出 `device_secret` 并写入 NVS。
 *
 * 自动登记的应答形状：payload 是明文 JSON 串，内含
 * `device_secret` 的 64 位 Hex），所以两条路径共用这一段解析。
 *
 * 返回 true = 密钥已落 NVS。
 */
static bool net_store_secret_from_plain_reply(size_t resp_len)
{
    char inner[384];
    int inner_len = nr_json_get_string(g_resp, resp_len, "payload", inner, sizeof inner);
    if (inner_len <= 0) {
        return false;
    }
    char secret_hex[NC_SECRET_LEN * 2 + 1] = { 0 };
    int slen = nr_json_get_string(inner, (size_t)inner_len, "device_secret",
                                 secret_hex, sizeof secret_hex);
    if (slen != (int)(NC_SECRET_LEN * 2)) {
        return false;
    }
    nvs_set_str(NVS_NS_AUTH, NVS_KEY_SECRET, secret_hex);
    nvs_set_str(NVS_NS_AUTH, NVS_KEY_DEVICE, net_device_id());
    return true;
}

/** 发一个明文 POST（不加签、不加密）并把应答交给调用方解析。 */
static bool net_post_plain(const char *api_path, const char *plain, size_t plain_len,
                           size_t *out_resp_len)
{
    char host[128];
    char mount[64];
    net_gateway(host, sizeof host, mount, sizeof mount);

    char url[256];
    if (nr_build_url(host, mount, api_path, url, sizeof url) < 0) {
        return false;
    }
    size_t resp_len = 0;
    nr_http_response_t parsed;
    /* 明文请求：不加签、不加密 */
    if (!net_http_exchange(host, "POST", url, NULL, NULL, plain, plain_len,
                           false, &resp_len, &parsed)) {
        return false;
    }
    if (out_resp_len != NULL) {
        *out_resp_len = resp_len;
    }
    return true;
}

bool net_is_paired(void)
{
    uint8_t secret[NC_SECRET_LEN];
    return net_load_secret(secret);
}

/* 管理台把设备删了以后：本机 NVS 里的旧密钥还在 → 以为已配对 →
 * 永远不再走登记接口 → 服务端一直回「设备未登记（4001）」死锁。
 * 收到 4001 时清掉旧密钥，让自动登记流程重新跑一遍（Wi-Fi 等其它 NVS 不动）。 */
void net_clear_secret(void)
{
    nvs_remove_key(NVS_NS_AUTH, NVS_KEY_SECRET);
    Serial.printf("[%s] 旧设备密钥已清除\n", NET_TAG);
}

bool net_take_unregistered(void)
{
    bool v = s_unregistered_seen;
    s_unregistered_seen = false;
    return v;
}

bool net_auto_register(void)
{
    /* 自动登记：设备自报身份，网关幂等签发密钥（doc/04 §1.2）。
     * 设备侧零输入 —— 不弹码、不进虚拟键盘。 */
    const char *dev_id = net_device_id();
    /* 持有证明：引导密钥对 device_id 的 HMAC。
     * 服务端只有看到对得上的 proof 才会把密钥回吐给它（防止外人冒领）。 */
    char proof[NC_SIGNATURE_HEX_LEN + 1] = { 0 };
    if (!net_register_proof(dev_id, proof)) {
        Serial.printf("[%s] 自动登记失败（生成持有证明失败）\n", NET_TAG);
        return false;
    }
    int need = nr_build_register_plain_ex(dev_id, NET_FW_VERSION, proof, NULL, 0);
    if (need <= 0) {
        return false;
    }
    char *plain = (char *)net_tmp_alloc((size_t)need);
    if (plain == NULL) {
        return false;
    }
    if (nr_build_register_plain_ex(dev_id, NET_FW_VERSION, proof, plain, (size_t)need) < 0) {
        free(plain);
        return false;
    }

    size_t resp_len = 0;
    bool ok = net_post_plain(NR_PATH_REGISTER, plain, strlen(plain), &resp_len) &&
              net_store_secret_from_plain_reply(resp_len);
    free(plain);
    if (ok) {
    } else {
        Serial.printf("[%s] 自动登记失败，稍后重试\n", NET_TAG);
    }
    return ok;
}

/* ===================== 档案上下文 ===================== */

bool net_profile_set(const char *edu_stage, int enrollment_year, int remaining_quota)
{
    if (edu_stage == NULL || edu_stage[0] == '\0') {
        return false;
    }
    net_str_copy(g_profile.edu_stage, sizeof g_profile.edu_stage, edu_stage);
    g_profile.enrollment_year = enrollment_year;
    g_profile.device_remaining_quota = remaining_quota;
    g_remaining_quota = remaining_quota;
    g_profile_loaded = true;
    return true;
}

void net_set_city(const char *city)
{
    if (city == NULL) {
        g_city[0] = '\0';
        return;
    }
    net_str_copy(g_city, sizeof g_city, city);
}

const char *net_get_city(void)
{
    return g_city;
}

void net_set_city_code(const char *code)
{
    if (code == NULL) {
        g_city_code[0] = '\0';
        return;
    }
    net_str_copy(g_city_code, sizeof g_city_code, code);
}

const char *net_get_city_code(void)
{
    return g_city_code;
}

bool net_profile_load(NetProfileContext *out)
{
    if (out == NULL) {
        return false;
    }
    if (!g_profile_loaded) {
        memset(&g_profile, 0, sizeof g_profile);
        g_remaining_quota = -1;
    }
    net_str_copy(out->edu_stage, sizeof out->edu_stage, g_profile.edu_stage);
    out->enrollment_year = g_profile.enrollment_year;
    out->device_remaining_quota = g_profile.device_remaining_quota;
    return g_profile_loaded;
}

bool net_profile_update_quota(int effective_remaining_quota)
{
    if (effective_remaining_quota < 0) {
        return false;
    }
    g_remaining_quota = effective_remaining_quota;
    g_profile.device_remaining_quota = effective_remaining_quota;
    return true;
}

int net_profile_remaining_quota(void)
{
    return g_remaining_quota;
}

/* ===================== HTTP 收发 ===================== */

/**
 * 阻塞式 HTTP 往返（只在 Core 0 的 `task_net_worker` 里调用）。
 * need_sign=true 时按 doc/05 §3.2 带设备签名头；timestamp/signature 由调用方给出，
 * **必须与组装信封时用的是同一份**，否则服务端复算的签名对不上。
 * 响应体落在共享缓冲 g_resp，返回原始字节（验签必须用它）。
 */
static bool net_http_exchange(const char *host, const char *method, const char *url,
                              const char *timestamp, const char *signature,
                              const char *body, size_t body_len,
                              bool need_sign, size_t *resp_len, nr_http_response_t *parsed)
{
    if (resp_len == NULL || parsed == NULL) {
        return false;
    }
    if (need_sign && (timestamp == NULL || signature == NULL ||
                      timestamp[0] == '\0' || signature[0] == '\0')) {
        Serial.printf("[%s] 缺少签名参数\n", NET_TAG);
        return false;
    }
    if (WiFi.status() != WL_CONNECTED) {
        return false;
    }

    WiFiClient client;
    if (!client.connect(host, GATEWAY_PORT, NET_HTTP_TIMEOUT_MS)) {
        Serial.printf("[%s] 连接网关失败\n", NET_TAG);
        return false;
    }
    /* ⚠️ WiFiClient::setTimeout 收的是**秒**（core 2.0.17 的实现是 seconds * 1000），
     * 传毫秒会被当成几小时 —— 这里显式换算。 */
    client.setTimeout((uint32_t)(NET_HTTP_TIMEOUT_MS / 1000));

    client.print(method);
    client.print(" ");
    client.print(url);
    client.print(" HTTP/1.1\r\n");
    client.print("Host: ");
    client.print(host);
    client.print("\r\n");
    client.print("X-Device-Id: ");
    client.print(net_device_id());
    client.print("\r\n");
    if (need_sign) {
        client.print("X-Timestamp: ");
        client.print(timestamp);
        client.print("\r\n");
        client.print("X-Signature: ");
        client.print(signature);
        client.print("\r\n");
    }
    client.print("Content-Type: application/json\r\n");
    client.print("Content-Length: ");
    client.print((unsigned long)body_len);
    client.print("\r\n");
    client.print("Connection: close\r\n\r\n");
    if (body != NULL && body_len > 0) {
        client.write((const uint8_t *)body, body_len);
    }

    size_t total = 0;
    int grace = 0;
    uint32_t start = millis();
    while ((millis() - start) < NET_HTTP_TIMEOUT_MS) {
        while (client.available() > 0) {
            int c = client.read();
            if (c < 0) {
                break;
            }
            if (total + 1 >= NET_RESP_BUF_SIZE) {
                client.stop();
                Serial.printf("[%s] 响应超出缓冲区\n", NET_TAG);
                return false;
            }
            g_resp[total++] = (char)c;
        }
        if (!client.connected()) {
            /* 服务端关连接不等于字节已收齐 —— 内核里可能还压着一段，
             * 空转一小段（内层循环已把 available 的字节抽干）再收工。 */
            if (++grace >= 20) {
                break;
            }
        } else {
            grace = 0;
        }
        delay(2);
    }
    client.stop();
    g_resp[total] = '\0';
    *resp_len = total;
    if (total == 0) {
        return false;
    }
    if (nr_parse_http_response(g_resp, total, parsed) != 0) {
        Serial.printf("[%s] 响应解析失败\n", NET_TAG);
        return false;
    }
    return true;
}


/**
 * 把一张拍题请求入队（断网 / 未登记 / 云端忙时用）。
 *
 * **关联的 JPG 已经在 TF 卡上了** —— 相机任务拍完就落盘（doc/04 §3.5 命名法），
 * 本函数只负责把「这张图待补传」记进索引，不重复写一遍图。
 *
 * 队列满了（>10 条）时淘汰**最旧**的一条，并把它的关联文件删掉
 * （doc/04 §3.5 的媒体垃圾文件清理铁律：索引里没有的条目，文件也不能留）。
 */
/**
 * 把一条语音请求入队（断网 / 未登记 / 云端忙时用）。
 *
 * 与拍题同构：**PCM 已经在 TF 卡上了**（录音端落盘后把路径带进来），
 * 本函数只负责把「这段音频待补传 + 当时的上下文」记进索引。
 */
/** 把一条队列条目发给网关。成功返回 true。 */
/* ===================== 学科卡片包（doc/04 §四） ===================== */

int net_cards_load(const char *pack_id, card_pack_t *out)
{
    if (pack_id == NULL || out == NULL) {
        return CARDS_ERR_INVALID;
    }
    /*
     * 设备密钥只存在 NVS —— 解密必须在这一层做（UI 层不碰密钥）。
     * AES-128 的密钥取 `device_secret` 的**前 16 字节**（doc/05 §3.1）。
     */
    uint8_t secret[NC_SECRET_LEN];
    if (!net_load_secret(secret)) {
        return CARDS_ERR_KEY;   /* 云端还没接上 */
    }
    return cards_load(pack_id, secret, out);
}

/* ===================== 资产下载 ===================== */

void net_gateway_base(char *out, size_t out_cap)
{
    char host[128];
    char mount[64];
    net_gateway(host, sizeof host, mount, sizeof mount);
    snprintf(out, out_cap, "http://%s%s", host, mount);
}

/** 在响应头里找某个头的值（大小写不敏感）。找不到返回 false。 */
static bool net_header_value(const char *head, size_t head_len, const char *name,
                              char *out, size_t out_cap)
{
    size_t nlen = strlen(name);
    size_t pos = 0;
    while (pos < head_len) {
        size_t line_end = pos;
        while (line_end < head_len && head[line_end] != '\n') {
            line_end++;
        }
        size_t line_len = line_end - pos;
        if (line_len > nlen) {
            bool match = true;
            for (size_t i = 0; i < nlen; i++) {
                char a = head[pos + i];
                char b = name[i];
                if (a >= 'A' && a <= 'Z') { a = (char)(a - 'A' + 'a'); }
                if (b >= 'A' && b <= 'Z') { b = (char)(b - 'A' + 'a'); }
                if (a != b) { match = false; break; }
            }
            if (match && head[pos + nlen] == ':') {
                size_t v = pos + nlen + 1;
                while (v < line_end && (head[v] == ' ' || head[v] == '\t')) {
                    v++;
                }
                size_t vend = line_end;
                while (vend > v && (head[vend - 1] == '\r' || head[vend - 1] == ' ' ||
                                    head[vend - 1] == '\t')) {
                    vend--;
                }
                size_t vlen = vend - v;
                if (vlen + 1 > out_cap) {
                    return false;
                }
                memcpy(out, head + v, vlen);
                out[vlen] = '\0';
                return true;
            }
        }
        pos = line_end + 1;
    }
    return false;
}

/**
 * 明文 GET（token 在 query 里，不加签不加密）。
 * 响应体落 PSRAM 缓冲；`X-File-Sha256` 头一并带出。
 */
static bool net_http_get(const char *url, uint8_t **out_body, uint32_t *out_len,
                          char *out_sha_hex, size_t sha_cap)
{
    *out_body = NULL;
    *out_len = 0;
    out_sha_hex[0] = '\0';

    const char *scheme = strstr(url, "://");
    if (scheme == NULL) {
        return false;
    }
    const char *host_start = scheme + 3;
    const char *slash = strchr(host_start, '/');
    if (slash == NULL) {
        return false;
    }
    char host[128];
    size_t host_len = (size_t)(slash - host_start);
    uint16_t port = 80;
    const char *colon = (const char *)memchr(host_start, ':', host_len);
    if (colon != NULL) {
        host_len = (size_t)(colon - host_start);
        port = (uint16_t)atoi(colon + 1);
    }
    if (host_len == 0 || host_len >= sizeof(host)) {
        return false;
    }
    memcpy(host, host_start, host_len);
    host[host_len] = '\0';
    const char *path = slash;

    WiFiClient client;
    if (!client.connect(host, port, NET_HTTP_TIMEOUT_MS)) {
        return false;
    }
    client.setTimeout(NET_HTTP_TIMEOUT_MS);
    client.print("GET ");
    client.print(path);
    client.print(" HTTP/1.1\r\n");
    client.print("Host: ");
    client.print(host);
    client.print("\r\n");
    client.print("X-Device-Id: ");
    client.print(net_device_id());
    client.print("\r\n");
    client.print("Connection: close\r\n\r\n");

    /* 读响应头（到空行为止） */
    char head[512];
    size_t head_len = 0;
    bool head_done = false;
    while (!head_done) {
        int c = client.read();
        if (c < 0) {
            if (!client.connected()) {
                break;
            }
            delay(2);
            continue;
        }
        if (head_len + 1 >= sizeof(head)) {
            client.stop();
            return false;
        }
        head[head_len++] = (char)c;
        if (head_len >= 4 && memcmp(head + head_len - 4, "\r\n\r\n", 4) == 0) {
            head_done = true;
        }
    }
    head[head_len] = '\0';
    if (!head_done) {
        client.stop();
        return false;
    }
    if (strncmp(head, "HTTP/1.", 7) != 0) {
        client.stop();
        return false;
    }
    int status = atoi(head + 9);
    if (status != 200) {
        client.stop();
        return false;
    }
    char len_text[24];
    if (!net_header_value(head, head_len, "Content-Length", len_text, sizeof(len_text))) {
        client.stop();
        return false;
    }
    long content_length = atol(len_text);
    if (content_length <= 0) {
        client.stop();
        return false;
    }
    if (content_length > (long)NET_ASSET_MAX_BYTES) {
        client.stop();
        Serial.printf("[net] 资产过大 %ld 字节（上限 %u），放弃\n", content_length,
                      (unsigned)NET_ASSET_MAX_BYTES);
        return false;
    }
    net_header_value(head, head_len, "X-File-Sha256", out_sha_hex, sha_cap);

    /* 读响应体到 PSRAM */
    uint8_t *body = (uint8_t *)heap_caps_malloc((size_t)content_length, MALLOC_CAP_SPIRAM);
    if (body == NULL) {
        client.stop();
        return false;
    }
    /* 分块读：逐字节 client.read() 每个字节都要过一次库，
     * 几百 KB 的音频会慢到接近超时；按 1KB 批量读快一个数量级。 */
    uint32_t got = 0;
    while (got < (uint32_t)content_length) {
        uint32_t want = (uint32_t)content_length - got;
        if (want > 1024) {
            want = 1024;
        }
        int n = client.read(body + got, want);
        if (n <= 0) {
            if (!client.connected()) {
                break;
            }
            delay(2);
            continue;
        }
        got += (uint32_t)n;
    }
    client.stop();
    if (got != (uint32_t)content_length) {
        heap_caps_free(body);
        return false;
    }
    *out_body = body;
    *out_len = got;
    return true;
}

/**
 * 流式取音频并边收边送功放（「边下边播」，TTS 长句不整段等）。
 *
 * 语音链路只剩这一条：旧路径「整段 WAV 下到 PSRAM → 写 TF 卡 → 播文件」
 * 要等整段下完才出声，已退役。
 *
 * 服务端的 audio_url 指向 cache/tts/<sha>.wav（WAV 容器包着 PCM），
 * 这里一边收一边跳过容器头、把 data 区的裸 PCM 按 320 采样点分片
 * 投给音频任务（AUDIO_CHUNK_PCM_MAX），第一片到手就能出声。
 *
 * 返回 AUDIO_FETCH_OK = 播完；AUDIO_FETCH_ABORTED = 被用户抢占（正常让位）；
 *      AUDIO_FETCH_NET_FAIL = 网络层失败（可重试）；AUDIO_FETCH_LOCAL_FAIL = 参数非法。
 */
audio_fetch_result_t net_stream_audio_to_speaker(const char *audio_url, uint32_t voice_gen)
{
    if (audio_url == NULL || audio_url[0] == '\0') {
        return AUDIO_FETCH_LOCAL_FAIL;
    }
    const char *scheme = strstr(audio_url, "://");
    if (scheme == NULL || strncmp(scheme, "://", 3) != 0) {
        return AUDIO_FETCH_LOCAL_FAIL;
    }
    const char *host_start = scheme + 3;
    const char *slash = strchr(host_start, '/');
    if (slash == NULL) {
        return AUDIO_FETCH_LOCAL_FAIL;
    }
    char host[128];
    size_t host_len = (size_t)(slash - host_start);
    uint16_t port = 80;
    const char *colon = (const char *)memchr(host_start, ':', host_len);
    if (colon != NULL) {
        host_len = (size_t)(colon - host_start);
        port = (uint16_t)atoi(colon + 1);
    }
    if (host_len == 0 || host_len >= sizeof(host)) {
        return AUDIO_FETCH_LOCAL_FAIL;
    }
    memcpy(host, host_start, host_len);
    host[host_len] = '\0';
    const char *path = slash;

    WiFiClient client;
    if (!client.connect(host, port, NET_HTTP_TIMEOUT_MS)) {
        Serial.printf("[%s] 流式音频连接失败\n", NET_TAG);
        return AUDIO_FETCH_NET_FAIL;
    }
    client.setTimeout((uint32_t)(NET_HTTP_TIMEOUT_MS / 1000));
    client.print("GET ");
    client.print(path);
    client.print(" HTTP/1.1\r\n");
    client.print("Host: ");
    client.print(host);
    client.print("\r\n");
    client.print("X-Device-Id: ");
    client.print(net_device_id());
    client.print("\r\n");
    client.print("Connection: close\r\n\r\n");

    /* 读响应头到空行 */
    char head[512];
    size_t head_len = 0;
    bool head_done = false;
    uint32_t t_start = millis();
    while (!head_done && (millis() - t_start) < 30000) {
        int c = client.read();
        if (c < 0) {
            if (!client.connected()) {
                break;
            }
            delay(2);
            continue;
        }
        if (head_len + 1 >= sizeof(head)) {
            client.stop();
            return AUDIO_FETCH_NET_FAIL;
        }
        head[head_len++] = (char)c;
        if (head_len >= 4 && memcmp(head + head_len - 4, "\r\n\r\n", 4) == 0) {
            head_done = true;
        }
    }
    head[head_len] = '\0';
    if (!head_done || strncmp(head, "HTTP/1.", 7) != 0) {
        client.stop();
        return AUDIO_FETCH_NET_FAIL;
    }
    int status = atoi(head + 9);
    if (status != 200) {
        client.stop();
        Serial.printf("[%s] 流式音频 HTTP %d\n", NET_TAG, status);
        return AUDIO_FETCH_NET_FAIL;
    }

    /* 取 Content-Length：判断流是否被截断（截断要重试而不是当成功） */
    long content_len = -1;
    {
        static const char kKey[] = "content-length:";
        for (const char *p = head; *p != 0; p++) {
            int k2 = 0;
            for (; k2 < 15; k2++) {
                char c = p[k2];
                if (c == 0) break;
                if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
                if (c != kKey[k2]) break;
            }
            if (k2 == 15) {
                const char *q = p + 15;
                while (*q == ' ') q++;
                content_len = strtol(q, NULL, 10);
                break;
            }
        }
    }
    /* 告诉音频任务：接下来 op=1 的 PCM 分块按顺序播。 */
    if (hal_audio_request_stream_begin(voice_gen) != HAL_OK) {
        client.stop();
        return AUDIO_FETCH_LOCAL_FAIL;
    }
    /* 流式起播即「正在播报」：UI 状态行立刻切到 PLAYING（旧路径是投递 WAV 后才发）。 */
    {
        ui_command_t vst = {};
        vst.kind = UI_CMD_KIND_AUDIO_STATE;
        vst.biz_code = UI_VOICE_STATE_PLAYING;
        vst.voice_gen = voice_gen;
        xQueueSend(hal_ui_command_queue(), &vst, 0);
    }

    /* 响应体是 WAV 容器（头 + PCM）。先读容器头、定位 data 区起点，
     * 只把裸 PCM 送功放 —— 头字节当采样播出来会是一声「咔」。
     * 判定逻辑在 net_req.c 的 nr_wav_find_pcm（纯 C，主机侧可单测）。 */
    uint8_t pcm_head[64];
    size_t pcm_head_len = 0;
    size_t pcm_skip = 0;
    int hdr = 0;
    while ((hdr = nr_wav_find_pcm(pcm_head, pcm_head_len, &pcm_skip, NULL)) == 0 &&
           pcm_head_len < sizeof(pcm_head)) {
        int c = client.read();
        if (c < 0) {
            if (!client.connected()) {
                break;
            }
            delay(2);
            continue;
        }
        pcm_head[pcm_head_len++] = (uint8_t)c;
    }
    if (hdr == 0) {
        client.stop();
        return AUDIO_FETCH_NET_FAIL; /* 头没读全 / 连接断了 */
    }
    /* hdr == 1：pcm_head 前 pcm_skip 字节是容器头，丢掉；
     * hdr < 0：不是 WAV / 头异常 → 已读的字节全是数据，从 0 开始送。 */
    size_t pcm_feed = (hdr == 1) ? pcm_skip : 0;

    int16_t chunk[AUDIO_CHUNK_PCM_MAX];
    uint32_t chunk_bytes = 0; /* 已攒的字节数（< AUDIO_CHUNK_PCM_MAX*2） */
    uint32_t total_bytes = 0;
    bool aborted = false;
    uint32_t last = millis();
    uint8_t pending = 0;
    bool have_pending = false;
    /* 已经读进内存的 pcm_head 里，pcm_feed 之后的字节是数据 */
    size_t head_pos = pcm_feed;
    /* 流式读：客户端没数据时 read 立即返回 -1（不等），
     * 所以这里用「连续 5s 没新字节」判网络超时，而不是依赖 read 阻塞。 */
    while ((millis() - last) < 5000) {
        if (voice_gen != 0 && hal_voice_gen_get() != voice_gen) {
            aborted = true;
            break;
        }
        int n;
        if (head_pos < pcm_head_len) {
            n = (int)pcm_head[head_pos++];
        } else {
            n = client.read();
            if (n < 0) {
                if (!client.connected()) {
                    break;
                }
                delay(2);
                continue;
            }
        }
        last = millis();
        uint8_t byte = (uint8_t)n;
        if (!have_pending) {
            pending = byte;
            have_pending = true;
            continue;
        }
        chunk[chunk_bytes / 2u] = (int16_t)((uint16_t)pending | ((uint16_t)byte << 8));
        have_pending = false;
        chunk_bytes += 2u;
        if (chunk_bytes >= AUDIO_CHUNK_PCM_MAX * 2u) {
            if (hal_audio_write_pcm(chunk, chunk_bytes / 2u) != HAL_OK) {
                aborted = true;
                break;
            }
            total_bytes += chunk_bytes;
            chunk_bytes = 0;
        }
    }
    if (!aborted && chunk_bytes >= 2) {
        hal_audio_write_pcm(chunk, chunk_bytes / 2u);
        total_bytes += chunk_bytes;
    }
    client.stop();
    bool incomplete = false;
    if (!aborted && content_len > 0) {
        uint32_t expect_pcm = (uint32_t)content_len;
        if (hdr == 1 && expect_pcm > pcm_skip) { expect_pcm -= (uint32_t)pcm_skip; }
        if (total_bytes + 8u < expect_pcm) { incomplete = true; }
    }
    hal_audio_request_stream_end(voice_gen, 1);
    Serial.printf("[%s] 流式音频结束：%u 字节%s%s\n", NET_TAG, (unsigned)total_bytes,
                  aborted ? "（被抢占）" : "", incomplete ? "（不完整，待重试）" : "");
    if (aborted) {
        return AUDIO_FETCH_ABORTED;
    }
    if (total_bytes == 0 || incomplete) {
        return AUDIO_FETCH_NET_FAIL;
    }
    return AUDIO_FETCH_OK;
}

/** 下载并校验，产出 PSRAM 缓冲（内部用）。 */
static bool net_fetch_signed_asset(const char *signed_url, const char *expected_sha256,
                                   uint8_t **out_body, uint32_t *out_len)
{
    uint8_t *body = NULL;
    uint32_t len = 0;
    char sha_hex[NC_SHA256_HEX_LEN + 1];
    if (!net_http_get(signed_url, &body, &len, sha_hex, sizeof(sha_hex))) {
        return false;
    }
    char calc[NC_SHA256_HEX_LEN + 1];
    if (nc_sha256_hex(body, len, calc) != NC_OK) {
        heap_caps_free(body);
        return false;
    }
    const char *expect = (expected_sha256 != NULL && expected_sha256[0] != '\0')
                             ? expected_sha256
                             : sha_hex;
    if (expect[0] == '\0' || strcmp(calc, expect) != 0) {
        heap_caps_free(body);
        return false;
    }
    *out_body = body;
    *out_len = len;
    return true;
}

/* ---------- 语音音频通道（L-2） ---------- */

/** 旧路径「整段 WAV 下到 TF 卡再播」已退役：语音现在走
 *  net_stream_audio_to_speaker()（边下边播，不落盘）。
 *  net_fetch_signed_asset() / net_write_asset_to_card() 仍被内容包下载用着。 */

static bool net_write_asset_to_card(uint8_t *body, uint32_t len, const char *save_path)
{
    /* 作业对象与数据缓冲都由**本函数（网络任务）**释放：存储任务只写文件、
     * 回填 result、给信号，之后不再碰作业对象，避免网络任务醒来时作业已被释放。 */
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    storage_asset_job_t *job = (storage_asset_job_t *)malloc(sizeof(storage_asset_job_t));
    if (done == NULL || job == NULL) {
        if (done != NULL) {
            vSemaphoreDelete(done);
        }
        if (job != NULL) {
            free(job);
        }
        heap_caps_free(body);
        return false;
    }
    memset(job, 0, sizeof(*job));
    job->data = body;
    job->len = len;
    job->result = HAL_ERR_IO;
    job->done = done;

    storage_req_t req;
    memset(&req, 0, sizeof(req));
    req.op = 4;                /* 写资产文件 */
    snprintf(req.path, sizeof(req.path), "%s", save_path);
    req.asset = job;

    bool ok = false;
    if (xQueueSend(hal_storage_req_queue(), &req, 0) != pdTRUE) {
        goto cleanup;
    }
    if (xSemaphoreTake(done, pdMS_TO_TICKS(30000)) == pdTRUE) {
        ok = (job->result == HAL_OK);
    } else {
        /* 超时（存储任务被格式化/清空占住，几分钟都可能）：
         * **不能**在这里释放作业 —— 请求还在队列里，存储任务稍后还会用它写盘
         * （用已释放的 data = 把垃圾写进 TF 卡）并 give 一个我们已删除的信号量
         * （= FreeRTOS 断言）。
         * 正确做法：标记放弃，把回收责任交给存储任务（它看到 abandoned 会自己收）。 */
        job->abandoned = true;
        return false;
    }
cleanup:
    vSemaphoreDelete(done);
    if (job->data != NULL) {
        heap_caps_free(job->data);
    }
    free(job);
    return ok;
}

bool net_download_signed_asset(const char *signed_url, const char *save_path,
                               const char *expected_sha256)
{
    if (signed_url == NULL || save_path == NULL) {
        return false;
    }
    uint8_t *body = NULL;
    uint32_t len = 0;
    if (!net_fetch_signed_asset(signed_url, expected_sha256, &body, &len)) {
        return false;
    }
    return net_write_asset_to_card(body, len, save_path);
}

/* ---- 大文件流式落盘：HTTP 分块读 → 存储任务逐块追加写 ---- */
static bool net_storage_append_chunk_sync(const char *path, uint32_t offset, uint8_t *buf,
                                           uint32_t len)
{
    QueueHandle_t q = hal_storage_req_queue();
    if (q == NULL) {
        return false;
    }
    SemaphoreHandle_t sem = xSemaphoreCreateBinary();
    if (sem == NULL) {
        return false;
    }
    storage_io_t io;
    memset(&io, 0, sizeof io);
    io.buf = buf;
    io.buf_cap = len;
    io.result = (int32_t)HAL_ERR_IO;
    static storage_req_t req;
    memset(&req, 0, sizeof req);
    req.op = STORAGE_OP_APPEND_CHUNK;
    snprintf(req.path, sizeof req.path, "%.*s", (int)sizeof req.path - 1, path);
    req.offset = offset;
    req.len = len;
    req.io = &io;
    req.reply = sem;
    if (xQueueSend(q, &req, pdMS_TO_TICKS(200)) != pdTRUE) {
        vSemaphoreDelete(sem);
        return false;
    }
    bool got = (xSemaphoreTake(sem, pdMS_TO_TICKS(15000)) == pdTRUE);
    vSemaphoreDelete(sem);
    return got && io.result == (int32_t)HAL_OK;
}

#if MBEDTLS_VERSION_MAJOR >= 3
#define NET_SHA_STARTS(c) mbedtls_sha256_starts((c), 0)
#define NET_SHA_UPDATE(c, b, l) mbedtls_sha256_update((c), (b), (l))
#define NET_SHA_FINISH(c, o) mbedtls_sha256_finish((c), (o))
#else
#define NET_SHA_STARTS(c) mbedtls_sha256_starts_ret((c), 0)
#define NET_SHA_UPDATE(c, b, l) mbedtls_sha256_update_ret((c), (b), (l))
#define NET_SHA_FINISH(c, o) mbedtls_sha256_finish_ret((c), (o))
#endif

static bool net_is_epub_path(const char *rel_path)
{
    if (rel_path == NULL) {
        return false;
    }
    size_t n = strlen(rel_path);
    return n > 5 && strcasecmp(rel_path + n - 5, ".epub") == 0;
}

/* 大文件流式下载到 TF：HTTP 分块读 → 存储任务追加写；断线用 Range 从已收字节续传 */
static bool net_stream_download_to_card(const char *url, const char *dev_path)
{
    const char *scheme = strstr(url, "://");
    if (scheme == NULL) {
        return false;
    }
    const char *host_start = scheme + 3;
    const char *slash = strchr(host_start, 47);
    if (slash == NULL) {
        return false;
    }
    char host[128];
    size_t host_len = (size_t)(slash - host_start);
    uint16_t port = 80;
    const char *colon = (const char *)memchr(host_start, 58, host_len);
    if (colon != NULL) {
        host_len = (size_t)(colon - host_start);
        port = (uint16_t)atoi(colon + 1);
    }
    if (host_len == 0 || host_len >= sizeof(host)) {
        return false;
    }
    memcpy(host, host_start, host_len);
    host[host_len] = 0;
    const char *path = slash;
    const uint32_t kChunk = 32u * 1024u;
    uint8_t *buf = (uint8_t *)heap_caps_malloc(kChunk, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        return false;
    }
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    NET_SHA_STARTS(&sha);
    uint32_t total = 0;
    uint32_t file_total = 0;
    char sha_expect[NC_SHA256_HEX_LEN + 1];
    sha_expect[0] = 0;
    bool done = false;
    for (int attempt = 0; attempt < 20 && !done; attempt++) {
        WiFiClient client;
        if (!client.connect(host, port, NET_HTTP_TIMEOUT_MS)) {
            delay(300);
            continue;
        }
        client.setTimeout((uint32_t)(NET_HTTP_TIMEOUT_MS / 1000));
        client.print("GET ");
        client.print(path);
        client.println(" HTTP/1.1");
        client.print("Host: ");
        client.println(host);
        client.print("X-Device-Id: ");
        client.println(net_device_id());
        if (total > 0) {
            client.print("Range: bytes=");
            client.print((unsigned long)total);
            client.println("-");
        }
        client.println("Connection: close");
        client.println();
        char head[512];
        size_t head_len = 0;
        bool head_done = false;
        uint32_t t0 = millis();
        while (!head_done && (millis() - t0) < NET_HTTP_TIMEOUT_MS) {
            int c = client.read();
            if (c < 0) {
                if (!client.connected()) {
                    break;
                }
                delay(2);
                continue;
            }
            if (head_len + 1 >= sizeof(head)) {
                break;
            }
            head[head_len++] = (char)c;
            if (head_len >= 4 && head[head_len - 4] == 13 && head[head_len - 3] == 10 && head[head_len - 2] == 13 && head[head_len - 1] == 10) {
                head_done = true;
            }
        }
        head[head_len] = 0;
        if (!head_done || strncmp(head, "HTTP/1.", 7) != 0) {
            client.stop();
            delay(200);
            continue;
        }
        int status = atoi(head + 9);
        if (status != 200 && status != 206) {
            client.stop();
            break;
        }
        char len_text[24];
        if (!net_header_value(head, head_len, "Content-Length", len_text, sizeof len_text)) {
            client.stop();
            break;
        }
        uint32_t resp_len = (uint32_t)strtoul(len_text, NULL, 10);
        if (sha_expect[0] == 0) {
            net_header_value(head, head_len, "X-File-Sha256", sha_expect, sizeof sha_expect);
        }
        char crange[64];
        if (net_header_value(head, head_len, "Content-Range", crange, sizeof crange)) {
            const char *sl2 = strchr(crange, 47);
            if (sl2 != NULL) {
                file_total = (uint32_t)strtoul(sl2 + 1, NULL, 10);
            }
        } else if (status == 200) {
            file_total = resp_len;
        }
        if (status == 200 && total > 0) {
            /* 服务端没按 Range 回（返回整份）：从头来 */
            total = 0;
            mbedtls_sha256_free(&sha);
            mbedtls_sha256_init(&sha);
            NET_SHA_STARTS(&sha);
        }
        uint32_t got_resp = 0;
        while (got_resp < resp_len) {
            uint32_t want = resp_len - got_resp;
            if (want > kChunk) want = kChunk;
            uint32_t got = 0;
            while (got < want) {
                int n = client.read(buf + got, (int)(want - got));
                if (n > 0) {
                    got += (uint32_t)n;
                    continue;
                }
                if (!client.connected()) {
                    break;
                }
                delay(2);
            }
            if (got == 0) {
                break;
            }
            NET_SHA_UPDATE(&sha, buf, got);
            if (!net_storage_append_chunk_sync(dev_path, total, buf, got)) {
                client.stop();
                mbedtls_sha256_free(&sha);
                heap_caps_free(buf);
                return false;
            }
            total += got;
            got_resp += got;
        }
        client.stop();
        if (file_total > 0 && total >= file_total) {
            done = true;
        }
        delay(100);
    }
    bool ok = done && file_total > 0 && total == file_total;
    if (ok && sha_expect[0] != 0) {
        unsigned char digest[32];
        NET_SHA_FINISH(&sha, digest);
        static const char kHex[] = "0123456789abcdef";
        char calc[65];
        for (int i = 0; i < 32; i++) {
            calc[i * 2] = kHex[(digest[i] >> 4) & 0x0F];
            calc[i * 2 + 1] = kHex[digest[i] & 0x0F];
        }
        calc[64] = 0;
        if (strcasecmp(calc, sha_expect) != 0) {
            ok = false;
        }
    }
    mbedtls_sha256_free(&sha);
    heap_caps_free(buf);
    if (!ok) {
        Serial.printf("[%s] 流式下载失败：%s（已收 %u / %u）\n", NET_TAG, dev_path,
                      (unsigned)total, (unsigned)file_total);
        storage_req_t dreq;
        memset(&dreq, 0, sizeof dreq);
        dreq.op = STORAGE_OP_DELETE;
        snprintf(dreq.path, sizeof dreq.path, "%.*s", (int)sizeof dreq.path - 1, dev_path);
        QueueHandle_t q = hal_storage_req_queue();
        if (q != NULL) {
            xQueueSend(q, &dreq, 0);
        }
    }
    return ok;
}

/* ===================== 待同步资产 ===================== */

/** 下载单个资产：服务端相对路径 -> 设备路径 -> 下载落盘。 */
static bool net_download_one(const char *rel_path, const char *token, const char *abs_url)
{
    if (rel_path == NULL) {
        return false;
    }
    char dev_path[128];
    if (nr_map_rel_path(rel_path, dev_path, sizeof(dev_path)) != 0) {
        Serial.printf("[%s] 未知资源路径：%s\n", NET_TAG, rel_path);
        return false;
    }
    char url[384];
    if (abs_url != NULL && abs_url[0] != '\0') {
        /* 服务端给了完整地址（与 TTS audio_url 同一套）—— 直接用，
           不再靠本机 NVS 里的 host 拼，避免 host 对不上时请求发不出去。 */
        snprintf(url, sizeof(url), "%s", abs_url);
    } else {
        char base[200];
        net_gateway_base(base, sizeof(base));
        if (token == NULL || nr_build_download_url(base, token, url, sizeof(url)) != 0) {
            Serial.printf("[%s] 下载地址构造失败：%s\n", NET_TAG, rel_path);
            return false;
        }
    }
    bool dl_ok = net_is_epub_path(rel_path) ? net_stream_download_to_card(url, dev_path) : net_download_signed_asset(url, dev_path, NULL);
    if (!dl_ok) {
        Serial.printf("[%s] 下载失败：%s\n", NET_TAG, dev_path);
        net_net_note_result(false);
        return false;
    }
    net_net_note_result(true);
    return true;
}

/* 服务端下发的阅读护栏（reading_guard）合并进 /config/profile.json：
 * 把新字段插到对象最前面（解析器取第一个同名键），已有其它档案字段原样保留。 */
static void net_apply_reading_guard(const char *json, size_t len)
{
    const char *obj = NULL;
    size_t obj_len = 0;
    if (nr_json_get_object(json, len, "reading_guard", &obj, &obj_len) != 0) {
        return;
    }
    char cs[16] = { 0 };
    char ce[16] = { 0 };
    nr_json_get_string(obj, obj_len, "curfew_start", cs, sizeof cs);
    nr_json_get_string(obj, obj_len, "curfew_end", ce, sizeof ce);
    int lim = nr_json_get_int(obj, obj_len, "daily_limit_min", 45);
    char snippet[128];
    if (cs[0] != 0 && ce[0] != 0) {
        snprintf(snippet, sizeof snippet, "\"curfew_window\":[\"%s\",\"%s\"],\"daily_book_limit_min\":%d", cs, ce, lim);
    } else {
        snprintf(snippet, sizeof snippet, "\"curfew_window\":[],\"daily_book_limit_min\":%d", lim);
    }
    static char old[1024];
    uint32_t n = 0;
    int prc = ui_data_read_text(UI_DATA_PATH_PROFILE, old, sizeof old, &n);   /* 返回字节数，不是 UI_DATA_OK */
    if (prc <= 0 || n < 2) {
        return;
    }
    if (strstr(old, snippet) != NULL) {
        return;   /* 已是最新，不重复写卡 */
    }
    const char *brace = strchr(old, 123);
    if (brace == NULL) {
        return;
    }
    static char out[1280];
    size_t head = (size_t)(brace - old) + 1;
    snprintf(out, sizeof out, "%.*s%s,%s", (int)head, old, snippet, brace + 1);
    ui_data_write_text(UI_DATA_PATH_PROFILE, out, (uint32_t)strlen(out));
}

/* ===================== 设备端直连 Open-Meteo 天气（不经过服务端） ===================== *
 * 免费免 Key：
 *   geocoding: https://geocoding-api.open-meteo.com/v1/search?name=<city>&count=1&language=zh&format=json
 *   forecast : https://api.open-meteo.com/v1/forecast?latitude=&longitude=&current=temperature_2m,weather_code&timezone=Asia%2FShanghai
 * 输出 {"weather":{"temp":N,"text":"阴"}}，直接喂 UI 的 weather 处理路径（文本不带城市）。
 */
static bool net_https_get_json(const char *host, const char *path, char *out, size_t cap)
{
    if (host == NULL || path == NULL || out == NULL || cap < 2) {
        return false;
    }
    if (WiFi.status() != WL_CONNECTED) {
        return false;
    }
    WiFiClientSecure client;
    client.setInsecure();
    if (!client.connect(host, 443, 15000)) {
        Serial.printf("[%s] https connect %s failed\n", NET_TAG, host);
        return false;
    }
    client.setTimeout(15);
    client.print("GET ");
    client.print(path);
    client.println(" HTTP/1.1");
    client.print("Host: ");
    client.println(host);
    client.println("Accept: application/json");
    client.println("Connection: close");
    client.println();
    char hist[4] = { 0, 0, 0, 0 };
    bool in_body = false;
    size_t n = 0;
    uint32_t t0 = millis();
    while ((millis() - t0) < 15000u) {
        int c = client.read();
        if (c < 0) {
            if (!client.connected()) {
                break;
            }
            delay(2);
            continue;
        }
        if (!in_body) {
            hist[3] = hist[2];
            hist[2] = hist[1];
            hist[1] = hist[0];
            hist[0] = (char)c;
            if (hist[0] == '\n' && hist[1] == '\r' && hist[2] == '\n' && hist[3] == '\r') {
                in_body = true;
                t0 = millis();
            }
            continue;
        }
        if (n + 1u >= cap) {
            break;
        }
        out[n++] = (char)c;
        t0 = millis();
    }
    client.stop();
    out[n] = '\0';
    return n > 0;
}

static const char *net_wmo_text(int code)
{
    if (code == 0) return "晴";
    if (code == 1) return "晴间多云";
    if (code == 2) return "多云";
    if (code == 3) return "阴";
    if (code == 45 || code == 48) return "雾";
    if (code >= 51 && code <= 57) return "毛毛雨";
    if (code >= 61 && code <= 67) return "雨";
    if (code >= 71 && code <= 77) return "雪";
    if (code >= 80 && code <= 82) return "阵雨";
    if (code >= 85 && code <= 86) return "阵雪";
    if (code >= 95) return "雷雨";
    return "多云";
}

static bool net_json_num_after(const char *json, const char *from, const char *key, double *out)
{
    char pat[40];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(from != NULL ? from : json, pat);
    if (p == NULL) {
        return false;
    }
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    char *end = NULL;
    double v = strtod(p, &end);
    if (end == p) {
        return false;
    }
    *out = v;
    return true;
}

bool net_weather_direct(char **out_json)
{
    if (out_json == NULL) {
        return false;
    }
    *out_json = NULL;
    const char *city = net_get_city();
    if (city == NULL || city[0] == '\0') {
        return false;
    }
    static bool s_tried = false;
    static uint32_t s_last_ms = 0;
    static char s_last_city[32];
    uint32_t now = (uint32_t)millis();
    if (s_tried && strcmp(city, s_last_city) == 0 && (now - s_last_ms) < 10u * 60u * 1000u) {
        return false; /* 10 分钟内不重复打外部接口 */
    }
    snprintf(s_last_city, sizeof(s_last_city), "%s", city);
    s_tried = true;
    s_last_ms = now;

    char *buf = (char *)net_tmp_alloc(2048);
    char *buf2 = (char *)net_tmp_alloc(2048);
    if (buf == NULL || buf2 == NULL) {
        free(buf);
        free(buf2);
        return false;
    }

    /* 1) 城市名 → 经纬度 */
    char enc[96];
    size_t eo = 0;
    for (const unsigned char *p = (const unsigned char *)city; *p != 0 && eo + 4 < sizeof(enc); p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
            *p == '-' || *p == '_') {
            enc[eo++] = (char)*p;
        } else {
            snprintf(enc + eo, 4, "%%%02X", (unsigned)*p);
            eo += 3;
        }
    }
    enc[eo] = 0;
    char path[256];
    snprintf(path, sizeof(path), "/v1/search?name=%s&count=1&language=zh&format=json", enc);
    double lat = 0.0, lon = 0.0;
    bool got_geo = net_https_get_json("geocoding-api.open-meteo.com", path, buf, 2048) &&
                   net_json_num_after(buf, NULL, "latitude", &lat) &&
                   net_json_num_after(buf, NULL, "longitude", &lon);
    if (!got_geo) {
        Serial.printf("[%s] weather geocode failed for %s\n", NET_TAG, city);
        free(buf);
        free(buf2);
        return false;
    }

    /* 2) 实时天气（时区固定 Asia/Shanghai） */
    snprintf(path, sizeof(path),
             "/v1/forecast?latitude=%.4f&longitude=%.4f&current=temperature_2m,weather_code"
             "&timezone=Asia%%2FShanghai", lat, lon);
    if (!net_https_get_json("api.open-meteo.com", path, buf2, 2048)) {
        Serial.printf("[%s] weather forecast failed\n", NET_TAG);
        free(buf);
        free(buf2);
        return false;
    }
    const char *cur = strstr(buf2, "\"current\":{");
    const char *search_from = cur != NULL ? cur : buf2;
    double temp = 0.0;
    double code = 0.0;
    if (!net_json_num_after(buf2, search_from, "temperature_2m", &temp) ||
        !net_json_num_after(buf2, search_from, "weather_code", &code)) {
        Serial.printf("[%s] weather parse failed\n", NET_TAG);
        free(buf);
        free(buf2);
        return false;
    }
    int t = (int)(temp >= 0 ? temp + 0.5 : temp - 0.5);
    char *out = (char *)malloc(128);
    if (out == NULL) {
        free(buf);
        free(buf2);
        return false;
    }
    snprintf(out, 128, "{\"weather\":{\"temp\":%d,\"text\":\"%s\"}}", t, net_wmo_text((int)code));
    free(buf);
    free(buf2);
    *out_json = out;
    Serial.printf("[%s] weather direct: %s %dC code=%d\n", NET_TAG, net_wmo_text((int)code), t, (int)code);
    return true;
}

bool net_sync_pending_assets(const char *bootstrap_json, size_t len)
{
    if (bootstrap_json == NULL || len == 0) {
        return false;
    }
    bool parsed = false;
    net_apply_reading_guard(bootstrap_json, len);

    /* 课表是对象，不是数组。本地化：先读本地 /config/schedule.json 的 updated_at，
     * 与服务端一致就不重下了（之前每次 bootstrap 都下一遍，开机要等）。 */
    const char *obj = NULL;
    size_t obj_len = 0;
    if (nr_json_get_object(bootstrap_json, len, "schedule_download", &obj, &obj_len) == 0) {
        char rel[128];
        char token[256];
        char url[384];
        url[0] = '\0';
        if (nr_json_get_string(obj, obj_len, "rel_path", rel, sizeof(rel)) > 0 &&
            nr_json_get_string(obj, obj_len, "token", token, sizeof(token)) > 0) {
            parsed = true;
            if (nr_json_get_string(obj, obj_len, "url", url, sizeof(url)) > 0) {
                /* 有完整地址优先用 */
            }
            int remote_upd = nr_json_get_int(obj, obj_len, "updated_at", -1);
            bool same = false;
            if (remote_upd > 0) {
                char *local = (char *)net_tmp_alloc(1024);
                uint32_t llen = 0;
                if (local != NULL &&
                    ui_data_read_text("/config/schedule.json", local, 1024, &llen) > 0 && llen > 0) {
                    int local_upd = nr_json_get_int(local, (size_t)llen, "updated_at", -2);
                    same = (local_upd == remote_upd);
                }
                free(local);
            }
            if (same) {
                Serial.printf("[%s] schedule unchanged (updated_at=%d), use local\n", NET_TAG, remote_upd);
            } else {
                net_download_one(rel, token, url);
            }
        } else {
            Serial.printf("[%s] schedule_download 字段解析失败\n", NET_TAG);
        }
    } else {
        Serial.printf("[%s] 无 schedule_download 字段\n", NET_TAG);
    }

    /* 学科包与电子书是数组 */
    /*
     * 清理服务端已删除的书。
     *
     * bootstrap 应答带 books_manifest（服务端**完整**书目清单）。
     * 设备上的书是平铺的 /books/<书名>.txt + /books/<书名>.toc；
     * 清单里没有的书 = 服务端已经删了 —— 设备端要跟着删，
     * 否则管理台删了书、设备书架上那份还在。
     *
     * 判据要严，但**「没拿到」和「拿到但是空的」是两回事**：
     *   - 键不存在（老服务端 / 协议出错）→ 什么都不删（宁可留着，也别误删）
     *   - 键存在但数组是空的 → 服务端确实一本书都没有了 → **全删**
     *     （不删的话，服务端把书全删光后，设备上那些书会永远留着）
     */
    {
        static char manifest[16][64];
        int mcount = 0;
        /* 先看键在不在：-1 = 没有这个键（老服务端）→ 不删 */
        int arr_n = nr_array_count(bootstrap_json, len, "books_manifest");
        if (arr_n >= 0 &&
            nr_parse_str_array(bootstrap_json, len, "books_manifest",
                               &manifest[0][0], (int)sizeof(manifest[0]),
                               (int)(sizeof(manifest) / sizeof(manifest[0])),
                               &mcount) == 0) {
            ui_data_file_t files[UI_DATA_MAX_FILES];
            uint32_t fcount = 0;
            if (ui_data_list_files(UI_DATA_DIR_BOOKS, files, UI_DATA_MAX_FILES,
                                  &fcount) == UI_DATA_OK) {
                for (uint32_t i = 0; i < fcount; i++) {
                    const char *name = files[i].name;
                    size_t n = strlen(name);
                    if (n < 5) {
                        continue;
                    }
                    const char *ext = name + n - 4;
                    size_t blen = 0;
                    if (strcmp(ext, ".txt") == 0 || strcmp(ext, ".toc") == 0) {
                        blen = n - 4;
                    } else if (n > 5 && strcmp(name + n - 5, ".epub") == 0) {
                        blen = n - 5;   /* 漫画 EPUB：/books/<书名>.epub */
                    } else {
                        continue;   /* 只认正文、配套目录与 epub */
                    }
                    /* 书名 = 文件名去掉后缀 */
                    char book[64];
                    if (blen >= sizeof(book)) {
                        continue;
                    }
                    memcpy(book, name, blen);
                    book[blen] = '\0';
                    bool keep = false;
                    for (int m = 0; m < mcount; m++) {
                        if (strcmp(manifest[m], book) == 0) {
                            keep = true;
                            break;
                        }
                    }
                    if (keep) {
                        continue;
                    }
                    char path[96];
                    snprintf(path, sizeof(path), "%s/%s", UI_DATA_DIR_BOOKS, name);
                    ui_data_delete_file(path);
                }
            }
        }
    }

    /*
     * 清理服务端已删除的学科包。
     *
     * bootstrap 应答带 packs_manifest（服务端**完整**学科包清单）。
     * 设备上的包是目录 /subjects/<pack_id>/（里面有 meta.json / index.idx /
     * cards.enc / source.json）；清单里没有的包 = 服务端已经删了 ——
     * 设备端要跟着删，否则管理台删了包、设备学科包列表里那份还在。
     *
     * 判据要严：清单没拿到或为空 → **什么都不删**（宁可留着，也别误删）。
     */
    {
        static char manifest[16][64];
        int mcount = 0;
        /* 同上：键不存在 → 不删；键存在但为空 → 全删 */
        int arr_n = nr_array_count(bootstrap_json, len, "packs_manifest");
        if (arr_n >= 0 &&
            nr_parse_str_array(bootstrap_json, len, "packs_manifest",
                               &manifest[0][0], (int)sizeof(manifest[0]),
                               (int)(sizeof(manifest) / sizeof(manifest[0])),
                               &mcount) == 0) {
            ui_data_file_t files[UI_DATA_MAX_FILES];
            uint32_t fcount = 0;
            if (ui_data_list_files(UI_DATA_DIR_SUBJECTS, files, UI_DATA_MAX_FILES,
                                  &fcount) == UI_DATA_OK) {
                for (uint32_t i = 0; i < fcount; i++) {
                    const char *name = files[i].name;
                    size_t n = strlen(name);
                    if (n == 0 || n >= 60) {
                        continue;
                    }
                    /* /subjects 下只有两种东西：学科包目录，和播种用的 manifest.json。
                       怎么区分「包目录」与「普通文件」？
                       **靠包里有没有 meta.json** —— 每个学科包必定有 meta.json
                       （打包时写入），而 manifest.json 是平铺的文件、没有子目录。
                       这个判据比「名字带不带点」准：包 id 允许带点，manifest.json 才是例外。 */
                    /* 播种用的 manifest.json 是普通文件；拿它当目录去探
                     * <name>/meta.json 会让 VFS 打两条 E 日志，纯噪声。
                     * 包目录不会是 .json 结尾，先按后缀排除。 */
                    if (n > 5 && strcasecmp(name + n - 5, ".json") == 0) {
                        continue;
                    }
                    char meta[96];
                    snprintf(meta, sizeof(meta), "%s/%s/meta.json",
                             UI_DATA_DIR_SUBJECTS, name);
                    if (ui_data_file_exists(meta) != UI_DATA_OK) {
                        continue;
                    }
                    bool keep = false;
                    for (int m = 0; m < mcount; m++) {
                        if (strcmp(manifest[m], name) == 0) {
                            keep = true;
                            break;
                        }
                    }
                    if (keep) {
                        continue;
                    }
                    char path[96];
                    snprintf(path, sizeof(path), "%s/%s", UI_DATA_DIR_SUBJECTS, name);
                    ui_data_delete_dir(path);
                }
            }
        }
    }

    static const char *kArrays[2] = { "pending_packs", "pending_books" };
    for (int a = 0; a < 2; a++) {
        /* 流式取：**不建数组**。
           原来用 `nr_pending_t items[NR_MAX_PENDING]`（栈上 16×312 ≈ 5KB），
           结果 pending 最多只能带 16 项 —— 3 个学科包（每个 4 个文件）就装满了，
           第 4 个包的文件**永远下发不到设备**（用户反馈「学科包显示不全」）。
           现在一次只解析一项、用完就扔 —— 上限只受服务端清单长度约束，
           栈上也不再压 5KB。 */
        int total = nr_array_count(bootstrap_json, len, kArrays[a]);
        if (total <= 0) {
            continue;
        }
        for (int i = 0; i < total; i++) {
            const char *item = NULL;
            size_t item_len = 0;
            if (nr_array_item(bootstrap_json, len, kArrays[a], i, &item, &item_len) != 0) {
                continue;
            }
            char rel[128];
            char token[256];
            char url[384];
            url[0] = '\0';
            if (nr_json_get_string(item, item_len, "rel_path", rel, sizeof(rel)) <= 0 ||
                nr_json_get_string(item, item_len, "token", token, sizeof(token)) <= 0) {
                Serial.printf("[%s] pending[%d] 字段解析失败（rel/token 超长？）\n", NET_TAG, i);
                continue;
            }
            if (nr_json_get_string(item, item_len, "url", url, sizeof(url)) > 0) {
                /* 有完整地址优先用 */
            }
            parsed = true;
            net_download_one(rel, token, url);
        }
    }
    return parsed;
}

/* ===================== 端云加密通信 ===================== */

bool net_post_encrypted_json(const char *api_path, const char *plain_req_json,
                             int *out_biz_code, char **out_resp_plain_json)
{
    if (api_path == NULL || plain_req_json == NULL) {
        return false;
    }
    uint8_t secret[NC_SECRET_LEN];
    if (!net_load_secret(secret)) {
        return false;
    }
    char host[128];
    char mount[64];
    net_gateway(host, sizeof host, mount, sizeof mount);

    char url[256];
    if (nr_build_url(host, mount, api_path, url, sizeof url) < 0) {
        return false;
    }

    size_t plain_len = strlen(plain_req_json);
    /* 信封长度上界：Base64(IV 16B + 明文) + JSON 包装 */
    size_t body_cap = ((plain_len + NC_IV_LEN + 2) / 3) * 4 + 64;
    char *body = (char *)net_tmp_alloc(body_cap);
    if (body == NULL) {
        return false;
    }
    size_t body_len = 0;
    char sig[NC_SIGNATURE_HEX_LEN + 1];
    char ts[24];
    time_t now = 0;
    time(&now);
    snprintf(ts, sizeof ts, "%ld", (long)now);

    if (nc_build_request("POST", api_path, ts, (const uint8_t *)plain_req_json, plain_len,
                         secret, body, body_cap, &body_len, sig) != NC_OK) {
        free(body);
        return false;
    }

    size_t resp_len = 0;
    nr_http_response_t parsed;
    bool ok = false;
    int biz_code = -1;
    char *resp_plain = NULL;

    if (net_http_exchange(host, "POST", url, ts, sig, body, body_len, true,
                          &resp_len, &parsed)) {
        biz_code = nr_json_get_int(parsed.body, parsed.body_len, "code", -1);
        if (parsed.resp_signature[0] == '\0') {
            /* 没签名头 = 网关在鉴权阶段就拒了（那时 payload 必为空，不解密） */
            Serial.printf("[%s] 响应无签名（鉴权阶段被拒？）code=%d\n", NET_TAG, biz_code);
            /* 4002 = 服务端「设备未登记」（管理台把设备删了）。
             * 这个码要传给上层：本机还留着旧密钥 → 以为已配对 → 永不重新登记。
             * 置个标志，由任务循环清密钥 + 重新走自动登记。 */
            if (biz_code == 4002) {
                s_unregistered_seen = true;
            }
        } else if (nc_verify_response(ts, (const uint8_t *)parsed.body, parsed.body_len,
                                      parsed.resp_signature, secret) != NC_OK) {
            Serial.printf("[%s] 响应验签失败\n", NET_TAG);
            biz_code = -1;
        } else {
            char *payload_b64 = (char *)net_tmp_alloc(NET_RESP_BUF_SIZE);
            /* nc_extract_payload_field 返回的是状态码，长度要看 payload_b64 本身 */
            nc_status_t pst = (payload_b64 == NULL)
                                  ? NC_ERR_INVALID
                                  : nc_extract_payload_field(parsed.body, parsed.body_len,
                                                             payload_b64, NET_RESP_BUF_SIZE);
            size_t plen = (pst == NC_OK) ? strlen(payload_b64) : 0;
            if (plen > 0) {
                size_t out_cap = plen * 2 + 64;
                resp_plain = (char *)net_tmp_alloc(out_cap);
                if (resp_plain != NULL) {
                    size_t out_len = 0;
                    if (nc_decrypt_envelope(payload_b64, secret, (uint8_t *)resp_plain,
                                            out_cap, &out_len) == NC_OK) {
                        resp_plain[out_len] = '\0';
                        ok = true;
                    } else {
                        free(resp_plain);
                        resp_plain = NULL;
                    }
                }
                free(payload_b64);
            } else {
                /* 无业务数据（如错误响应）也属正常返回 */
                ok = true;
                free(payload_b64);
            }
        }
    }
    free(body);

    if (out_biz_code != NULL) {
        *out_biz_code = ok ? biz_code : -1;
    }
    if (out_resp_plain_json != NULL) {
        if (resp_plain == NULL && ok && biz_code != 0) {
            /* 错误应答没有业务明文（payload 为空），但**服务端的 msg 有准确文案**。
             *
             * 为什么必须带回来（F1-3 首次引导走查发现）：
             *   同一个业务码可能对应多种原因 —— 4004 可能是「学段没设置」，
             *   也可能是「没拍到题目」「设备时间格式不对」。服务端已经在 msg 里
             *   给了与真实原因相符的温和文案（doc/05 §5.1），而设备端原来把它
             *   丢了，UI 只能自己硬编码一句 —— 于是把用户引向错误的操作
             *   （提示去「设置」选学段，可设置里根本没有学段这一项）。
             *
             * 这里把 msg 原样带给 UI：UI 优先用它，取不到才退回自己的兜底文案。 */
            char msg[128] = { 0 };
            if (nr_json_get_string_trunc(parsed.body, parsed.body_len, "msg",
                                         msg, sizeof(msg)) > 0) {
                resp_plain = (char *)malloc(256);
                if (resp_plain != NULL) {
                    snprintf(resp_plain, 256, "{\"server_msg\":\"%s\"}", msg);
                }
            }
        }
        *out_resp_plain_json = resp_plain;
    } else if (resp_plain != NULL) {
        free(resp_plain);
    }
    return ok;
}

/* ===================== OTA 检查（doc/04 固件升级章节） ===================== */

/**
 * `GET /api/v1/ota/check?device_id=&current_ver=` —— 走标准设备签名 Header。
 *
 * GET 没有请求体，签名串里的 `SHA256(raw_body)` 就是**空串**的摘要
 * （e3b0c442…，与 doc/05 §3.4 的空 body 向量同一组）。
 * 签名 PATH 恒为纯 API 路径 `/api/v1/ota/check`（doc/05 §3.2 铁律）。
 */
bool net_ota_check(nr_ota_t *out)
{
    if (out == NULL) {
        return false;
    }
    if (!net_clock_gate_user_request("ota_check")) {
        return false;
    }
    memset(out, 0, sizeof(*out));

    uint8_t secret[NC_SECRET_LEN];
    if (!net_load_secret(secret)) {
        return false;
    }
    char host[128];
    char mount[64];
    net_gateway(host, sizeof host, mount, sizeof mount);

    char url[384];
    if (nr_build_ota_url(host, mount, net_device_id(), NET_FW_VERSION, url, sizeof url) < 0) {
        return false;
    }

    char ts[24];
    time_t now = 0;
    time(&now);
    snprintf(ts, sizeof ts, "%ld", (long)now);

    /* 签名：METHOD\nPATH\nX-Timestamp\nSHA256(raw_body) */
    char body_sha[NC_SHA256_HEX_LEN + 1];
    if (nc_sha256_hex((const uint8_t *)"", 0, body_sha) != NC_OK) {
        return false;
    }
    char sign_str[256];
    int sn = snprintf(sign_str, sizeof sign_str, "GET\n%s\n%s\n%s",
                      NR_PATH_OTA_CHECK, ts, body_sha);
    if (sn <= 0 || (size_t)sn >= sizeof sign_str) {
        return false;
    }
    char sig[NC_SIGNATURE_HEX_LEN + 1];
    if (nc_hmac_sha256_hex(secret, NC_SECRET_LEN, (const uint8_t *)sign_str,
                           (size_t)sn, sig) != NC_OK) {
        return false;
    }

    size_t resp_len = 0;
    nr_http_response_t parsed;
    /* GET 无请求体 */
    if (!net_http_exchange(host, "GET", url, ts, sig, NULL, 0, true,
                           &resp_len, &parsed)) {
        return false;
    }

    int biz_code = nr_json_get_int(parsed.body, parsed.body_len, "code", -1);
    if (parsed.resp_signature[0] == '\0') {
        /* 没签名头 = 网关在鉴权阶段就拒了 */
        Serial.printf("[%s] OTA 应答无签名（未接入？）code=%d\n", NET_TAG, biz_code);
        return false;
    }
    if (nc_verify_response(ts, (const uint8_t *)parsed.body, parsed.body_len,
                           parsed.resp_signature, secret) != NC_OK) {
        Serial.printf("[%s] OTA 应答验签失败\n", NET_TAG);
        return false;
    }
    if (biz_code != 0) {
        Serial.printf("[%s] OTA 检查业务码 %d\n", NET_TAG, biz_code);
        return false;
    }

    char *payload_b64 = (char *)net_tmp_alloc(NET_RESP_BUF_SIZE);
    if (payload_b64 == NULL) {
        return false;
    }
    nc_status_t pst = nc_extract_payload_field(parsed.body, parsed.body_len,
                                               payload_b64, NET_RESP_BUF_SIZE);
    size_t plen = (pst == NC_OK) ? strlen(payload_b64) : 0;
    bool ok = false;
    if (plen > 0) {
        size_t out_cap = plen * 2 + 64;
        char *plain = (char *)net_tmp_alloc(out_cap);
        if (plain != NULL) {
            size_t out_len = 0;
            if (nc_decrypt_envelope(payload_b64, secret, (uint8_t *)plain,
                                    out_cap, &out_len) == NC_OK) {
                plain[out_len] = '\0';
                ok = (nr_parse_ota(plain, out_len, out) == 0);
            }
            free(plain);
        }
    }
    free(payload_b64);
    return ok;
}

/* ===================== 业务高级封装 ===================== */

bool net_sync_bootstrap(const char *bootstrap_req_json, int *out_biz_code, char **out_resp_json)
{
    return net_post_encrypted_json(NR_PATH_BOOTSTRAP, bootstrap_req_json, out_biz_code, out_resp_json);
}

bool net_sync_bootstrap_auto(int *out_biz_code, char **out_resp_json)
{
    /* 电量来自 HAL（MAX17043）—— 读不到就报 0，不因此中断心跳 */
    float volts = 0.0f;
    uint8_t soc = 0;
    if (hal_power_read_battery(&volts, &soc) != HAL_OK) {
        soc = 0;
    }
    /* 本地已装学科包 / 电子书清单：TF 卡目录树归 task_storage 独占串行化访问，
     * net 任务不得直接扫盘（doc/02 §4.2），故这里报空数组 ——
     * 服务端据此下发全部待同步项，语义正确。 */
    /* 上报城市（doc/05 §5.2）：取 net 层缓存（由 UI 侧写卡后投递）。
     * 没设置过就不带这个字段，服务端不会因此清掉已有城市。 */
    const char *city = net_get_city();
    const char *city_code = net_get_city_code();
    int need = nr_build_bootstrap_plain_ex(net_device_id(), NET_FW_VERSION, (int)soc, 0,
                                           net_local_packs_json(), net_local_books_json(), city, city_code, NULL, 0);
    if (need <= 0) {
        return false;
    }
    char *plain = (char *)net_tmp_alloc((size_t)need);
    if (plain == NULL) {
        return false;
    }
    if (nr_build_bootstrap_plain_ex(net_device_id(), NET_FW_VERSION, (int)soc, 0,
                                    net_local_packs_json(), net_local_books_json(), city, city_code, plain, (size_t)need) < 0) {
        free(plain);
        return false;
    }
    bool ok = net_post_encrypted_json(NR_PATH_BOOTSTRAP, plain, out_biz_code, out_resp_json);
    free(plain);
    return ok;
}

bool net_study_solve(const char *session_id, const char *pack_id, const char *card_id,
                     const uint8_t *jpg_data, size_t jpg_len,
                     uint8_t hint_level,
                     int *out_biz_code, char **out_resp_json)
{
    if (!net_clock_gate_user_request("solve")) {
        return false;
    }
    NetProfileContext ctx;
    if (!net_profile_load(&ctx)) {
        /* 学段没设置 —— 网关会回 4004，但设备端先把字段按空值送出去，
         * 由服务端统一裁定；UI 层拿到业务码后映射成中文提示。 */
        memset(&ctx, 0, sizeof ctx);
        ctx.device_remaining_quota = 0;
    }
    nr_profile_t prof;
    memset(&prof, 0, sizeof prof);
    net_str_copy(prof.edu_stage, sizeof prof.edu_stage, ctx.edu_stage);
    prof.enrollment_year = ctx.enrollment_year;
    prof.device_remaining_quota = ctx.device_remaining_quota;

    int need = nr_build_solve_plain(&prof, session_id, pack_id, card_id,
                                    jpg_data, jpg_len, hint_level, NULL, 0);
    if (need <= 0) {
        return false;
    }
    char *plain = (char *)net_tmp_alloc((size_t)need);
    if (plain == NULL) {
        return false;
    }
    if (nr_build_solve_plain(&prof, session_id, pack_id, card_id,
                             jpg_data, jpg_len, hint_level, plain, (size_t)need) < 0) {
        free(plain);
        return false;
    }
    bool ok = net_post_encrypted_json(NR_PATH_SOLVE, plain, out_biz_code, out_resp_json);
    free(plain);
    return ok;
}

bool net_study_identify(const uint8_t *jpg_data, size_t jpg_len,
                        int *out_biz_code, char **out_resp_json)
{
    if (!net_clock_gate_user_request("identify")) {
        return false;
    }
    NetProfileContext ctx;
    if (!net_profile_load(&ctx)) {
        memset(&ctx, 0, sizeof ctx);
        ctx.device_remaining_quota = 0;
    }
    nr_profile_t prof;
    memset(&prof, 0, sizeof prof);
    net_str_copy(prof.edu_stage, sizeof prof.edu_stage, ctx.edu_stage);
    prof.enrollment_year = ctx.enrollment_year;
    prof.device_remaining_quota = ctx.device_remaining_quota;

    /* 明文复用 solve 的构造器：识物只用到 image_b64，
     * 多出来的字段服务端不读 —— 省得再维护一份 JSON 拼装。 */
    int need = nr_build_solve_plain(&prof, "", "", "", jpg_data, jpg_len,
                                    0, NULL, 0);
    if (need <= 0) {
        return false;
    }
    char *plain = (char *)net_tmp_alloc((size_t)need);
    if (plain == NULL) {
        return false;
    }
    if (nr_build_solve_plain(&prof, "", "", "", jpg_data, jpg_len,
                             0, plain, (size_t)need) < 0) {
        free(plain);
        return false;
    }
    bool ok = net_post_encrypted_json(NR_PATH_IDENTIFY, plain, out_biz_code, out_resp_json);
    free(plain);
    return ok;
}

bool net_study_voice(const char *context_page, const char *pack_id, const char *card_id,
                     const uint8_t *pcm_data, size_t pcm_len,
                     const char *history,
                     int *out_biz_code, char **out_resp_json)
{
    if (!net_clock_gate_user_request("voice")) {
        return false;
    }
    NetProfileContext ctx;
    if (!net_profile_load(&ctx)) {
        memset(&ctx, 0, sizeof ctx);
        ctx.device_remaining_quota = 0;
    }
    nr_profile_t prof;
    memset(&prof, 0, sizeof prof);
    net_str_copy(prof.edu_stage, sizeof prof.edu_stage, ctx.edu_stage);
    prof.enrollment_year = ctx.enrollment_year;
    prof.device_remaining_quota = ctx.device_remaining_quota;

    char local_time[32];
    time_t now = 0;
    time(&now);
    net_local_time_utc8(now, local_time, sizeof local_time);

    int need = nr_build_voice_plain(&prof, context_page, pack_id, card_id,
                                    pcm_data, pcm_len, local_time, history, NULL, 0);
    if (need <= 0) {
        return false;
    }
    char *plain = (char *)net_tmp_alloc((size_t)need);
    if (plain == NULL) {
        return false;
    }
    if (nr_build_voice_plain(&prof, context_page, pack_id, card_id,
                             pcm_data, pcm_len, local_time, history, plain, (size_t)need) < 0) {
        free(plain);
        return false;
    }
    bool ok = net_post_encrypted_json(NR_PATH_VOICE, plain, out_biz_code, out_resp_json);
    free(plain);
    return ok;
}


/* ---------- 网络失败计数 + WiFi 自愈 ---------- */
static int g_net_fail_streak = 0;
static uint32_t g_last_wifi_reset_ms = 0;

void net_net_note_result(bool ok)
{
    if (ok) {
        g_net_fail_streak = 0;
        return;
    }
    g_net_fail_streak++;
    if (g_net_fail_streak >= 3 && (uint32_t)(millis() - g_last_wifi_reset_ms) > 30000u) {
        g_last_wifi_reset_ms = millis();
        g_net_fail_streak = 0;
        Serial.printf("[%s] 连续网络失败 -> 重连 WiFi\n", NET_TAG);
        WiFi.disconnect();
        delay(50);
        WiFi.reconnect();
    }
}

void net_wifi_watchdog(void)
{
    static uint32_t last_ms = 0;
    static bool was_down = false;
    uint32_t now = millis();
    if ((uint32_t)(now - last_ms) < 10000u) {
        return;
    }
    last_ms = now;
    if (WiFi.status() != WL_CONNECTED) {
        if (!was_down) {
            was_down = true;
            Serial.printf("[%s] WiFi 断开 -> 自动重连\n", NET_TAG);
        }
        net_wifi_init_auto_connect();
    } else if (was_down) {
        was_down = false;
        Serial.printf("[%s] WiFi 已恢复连接\n", NET_TAG);
    }
}
