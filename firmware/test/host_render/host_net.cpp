/*
 * host_net.cpp —— 模拟设备的**网络任务**（真联网关）
 *
 * 模拟设备 = 一台有 Wi-Fi 的真设备。这里只补固件里没有的两样东西：
 *   1) HTTP 客户端（socket，最小实现）；
 *   2) 设备身份：走**真登记**（/api/v1/device/register）拿 device_secret，
 *      存本地文件（模拟 NVS），与真机同一条链路。
 *
 * 组包（net_req.c）、加签/加密/验签/解密（net_client.c）、
 * 应答分发（ui_router_handle_net_reply）**全部是固件自己的代码** ——
 * 模拟器不重写协议，只补传输。
 *
 * 服务器端**不新增任何端点**：它只做网关该做的事（验签、解密、给数据）。
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <atomic>
#include <thread>

#include "hal_shared.h"
#include "cards.h"
#include "ota_client.h"
#include "net_api.h"
#include "net_client.h"
#include "net_req.h"
#include "ui_data.h"
#include "ui_router.h"

/* ------------------------------------------------------------------ 配置 */
static const char *env_or(const char *name, const char *fallback)
{
    const char *v = getenv(name);
    return (v && v[0]) ? v : fallback;
}

static char s_host[128];
static int s_port = 18843;
static char s_device_id[64];
static char s_state_dir[256];

/* ------------------------------------------------------------------ 设备身份 */
static uint8_t s_secret[NC_SECRET_LEN];
static bool s_have_secret = false;
static char s_city[32] = { 0 };
static char s_city_code[16] = { 0 };

/* 是否要向 UI 上报「已接入」（UI 建好之后才能报） */
static bool s_pair_pending = false;

/* 待投给 UI 的卡片包（工作线程装载，主线程投递 —— LVGL 非线程安全） */
static card_pack_t *s_pending_pack = NULL;
static int s_pending_pack_rc = 0;

/* OTA 状态（host 真问网关的结果，给 UI 的 ota_get_status 读） */
static ota_status_t s_ota_status;

/* 异步：工作线程回包 + 主线程收 */
static std::atomic<bool> s_done(false);
static bool s_inflight = false;
static char s_reply[65536];
static int s_biz = -1;

static void secret_path(char *out, size_t cap)
{
    snprintf(out, cap, "%s/device_secret.txt", s_state_dir);
}

static bool hex_to_bytes(const char *hex, uint8_t *out, size_t n)
{
    size_t i = 0;
    while (i < n && hex[i * 2] && hex[i * 2 + 1]) {
        char b[3] = { hex[i * 2], hex[i * 2 + 1], 0 };
        char *end = NULL;
        long v = strtol(b, &end, 16);
        if (end == b || v < 0 || v > 255) {
            return false;
        }
        out[i] = (uint8_t)v;
        i++;
    }
    return i == n;
}

/*
 * 引导密钥与持有证明（模拟设备版的固件逻辑）。
 *
 * 服务端的登记接口现在要求 **proof**（= HMAC-SHA256(引导密钥, device_id)）
 * 才把密钥回吐给「已登记」的设备 —— 否则任何知道 device_id 的人都能冒领密钥。
 * 模拟设备也得走同一条路：引导密钥放在本地状态目录，明文永不上网。
 */
static void bootstrap_path(char *out, size_t cap)
{
    snprintf(out, cap, "%s/device_bootstrap.txt", s_state_dir);
}

static bool sim_bootstrap_proof(char out[NC_SIGNATURE_HEX_LEN + 1])
{
    char path[256];
    bootstrap_path(path, sizeof(path));
    char hex[NC_SECRET_LEN * 2 + 1] = { 0 };
    FILE *f = fopen(path, "rb");
    if (f != NULL) {
        char raw[256];
        size_t n = fread(raw, 1, sizeof(raw) - 1, f);
        fclose(f);
        raw[n] = '\0';
        /* 只留十六进制字符（文件里可能有换行） */
        size_t k = 0;
        for (size_t i = 0; i < n && k < sizeof(hex) - 1; i++) {
            char c = raw[i];
            if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                (c >= 'A' && c <= 'F')) {
                hex[k++] = (char)((c >= 'A' && c <= 'F') ? (c - 'A' + 'a') : c);
            }
        }
        hex[k] = '\0';
    }
    uint8_t key[NC_SECRET_LEN];
    if (hex[0] == '\0' || !hex_to_bytes(hex, key, NC_SECRET_LEN)) {
        /* 第一次 → 生成一把新的并落盘 */
        uint8_t raw[NC_SECRET_LEN];
        FILE *ur = fopen("/dev/urandom", "rb");
        if (ur == NULL) {
            return false;
        }
        size_t n = fread(raw, 1, sizeof(raw), ur);
        fclose(ur);
        if (n != sizeof(raw)) {
            return false;
        }
        static const char kHex[] = "0123456789abcdef";
        for (size_t i = 0; i < sizeof(raw); i++) {
            hex[i * 2] = kHex[(raw[i] >> 4) & 0x0F];
            hex[i * 2 + 1] = kHex[raw[i] & 0x0F];
        }
        hex[sizeof(raw) * 2] = '\0';
        mkdir(s_state_dir, 0755);
        f = fopen(path, "wb");
        if (f != NULL) {
            fwrite(hex, 1, strlen(hex), f);
            fclose(f);
        }
        memcpy(key, raw, sizeof(raw));
    }
    return nc_hmac_sha256_hex(key, NC_SECRET_LEN, (const uint8_t *)s_device_id,
                              strlen(s_device_id), out) == NC_OK;
}

/* 从登记应答里抠出 device_secret（应答的 payload 是明文 JSON 串）。 */
static bool extract_secret_hex(const char *body, size_t len, char *out, size_t cap)
{
    const char *key = (const char *)memmem(body, len, "device_secret", 13);
    if (key == NULL) {
        return false;
    }
    const char *p = key + 13;
    const char *end = body + len;
    while (p < end && *p != ':') { p++; }
    if (p >= end) { return false; }
    p++;
    while (p < end && (*p == ' ' || *p == '"' || *p == '\\')) { p++; }
    size_t n = 0;
    while (p < end && n + 1 < cap && isxdigit((unsigned char)*p)) {
        out[n++] = *p++;
    }
    out[n] = '\0';
    return n >= NC_SECRET_LEN * 2;
}

/* ------------------------------------------------------------------ HTTP 客户端 */
static bool http_post(const char *path, const char *body, size_t body_len,
                      const char *hdr_ts, const char *hdr_sig,
                      char *out, size_t out_cap, size_t *out_len)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { return false; }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)s_port);
    if (inet_pton(AF_INET, s_host, &addr.sin_addr) != 1) {
        close(fd);
        return false;
    }
    struct timeval tv;
    tv.tv_sec = 20;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return false;
    }

    char head[1024];
    int hn = snprintf(head, sizeof(head),
                      "POST %s HTTP/1.1\r\n"
                      "Host: %s:%d\r\n"
                      "Content-Type: application/json\r\n"
                      "Content-Length: %zu\r\n"
                      "X-Device-Id: %s\r\n",
                      path, s_host, s_port, body_len, s_device_id);
    if (hdr_ts && hdr_ts[0]) {
        hn += snprintf(head + hn, sizeof(head) - (size_t)hn,
                       "X-Timestamp: %s\r\n", hdr_ts);
    }
    if (hdr_sig && hdr_sig[0]) {
        hn += snprintf(head + hn, sizeof(head) - (size_t)hn,
                       "X-Signature: %s\r\n", hdr_sig);
    }
    hn += snprintf(head + hn, sizeof(head) - (size_t)hn, "Connection: close\r\n\r\n");

    size_t sent = 0;
    bool ok = true;
    while (sent < (size_t)hn) {
        ssize_t w = write(fd, head + sent, (size_t)hn - sent);
        if (w <= 0) { ok = false; break; }
        sent += (size_t)w;
    }
    size_t bsent = 0;
    while (ok && bsent < body_len) {
        ssize_t w = write(fd, body + bsent, body_len - bsent);
        if (w <= 0) { ok = false; break; }
        bsent += (size_t)w;
    }
    size_t total = 0;
    while (ok && total + 1 < out_cap) {
        ssize_t r = read(fd, out + total, out_cap - total - 1);
        if (r <= 0) { break; }
        total += (size_t)r;
    }
    close(fd);
    if (!ok) { return false; }
    out[total] = '\0';
    *out_len = total;
    return total > 0;
}

/* HTTP GET（下载资产用）。 */
static bool http_get(const char *url, char *out, size_t out_cap, size_t *out_len,
                     const char *hdr_ts = NULL, const char *hdr_sig = NULL)
{
    /* url 形如 http://host:port/path?query —— 只取 path?query */
    const char *p = strstr(url, "://");
    p = p ? strchr(p + 3, '/') : strchr(url, '/');
    if (p == NULL) { return false; }
    char path[512];
    snprintf(path, sizeof(path), "%s", p);

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { return false; }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)s_port);
    if (inet_pton(AF_INET, s_host, &addr.sin_addr) != 1) { close(fd); return false; }
    struct timeval tv;
    tv.tv_sec = 20;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) { close(fd); return false; }
    char head[512];
    int hn = snprintf(head, sizeof(head),
                      "GET %s HTTP/1.1\r\nHost: %s:%d\r\nX-Device-Id: %s\r\nX-Timestamp: %s\r\nX-Signature: %s\r\nConnection: close\r\n\r\n",
                      path, s_host, s_port, s_device_id,
                      hdr_ts ? hdr_ts : "", hdr_sig ? hdr_sig : "");
    size_t sent = 0;
    while (sent < (size_t)hn) {
        ssize_t w = write(fd, head + sent, (size_t)hn - sent);
        if (w <= 0) { close(fd); return false; }
        sent += (size_t)w;
    }
    size_t total = 0;
    while (total + 1 < out_cap) {
        ssize_t r = read(fd, out + total, out_cap - total - 1);
        if (r <= 0) { break; }
        total += (size_t)r;
    }
    close(fd);
    out[total] = '\0';
    *out_len = total;
    return total > 0;
}

/* ------------------------------------------------------------------ 登记 */
static bool ensure_secret(void)
{
    if (s_have_secret) { return true; }

    char path[512];
    secret_path(path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (f != NULL) {
        char hex[NC_SECRET_LEN * 2 + 1] = { 0 };
        size_t n = fread(hex, 1, sizeof(hex) - 1, f);
        fclose(f);
        hex[n] = '\0';
        if (hex_to_bytes(hex, s_secret, NC_SECRET_LEN)) {
            s_have_secret = true;
            /* 密钥已经在本地（上次登记过）—— 同样按真机方式上报「已接入」 */
            s_pair_pending = true;
            return true;
        }
    }

    /* 真登记：明文请求（此时还没有密钥，与真机同一条链路） */
    char plain[512];
    char proof[NC_SIGNATURE_HEX_LEN + 1] = { 0 };
    if (!sim_bootstrap_proof(proof)) {
        fprintf(stderr, "[net] 生成持有证明失败\n");
        return false;
    }
    int n = nr_build_register_plain_ex(s_device_id, NET_FW_VERSION, proof,
                                      plain, sizeof(plain));
    if (n <= 0) { return false; }
    char raw[8192];
    size_t raw_len = 0;
    if (!http_post(NR_PATH_REGISTER, plain, strlen(plain), NULL, NULL, raw, sizeof(raw), &raw_len)) {
        fprintf(stderr, "[net] 登记请求失败\n");
        return false;
    }
    /* 用固件自己的 HTTP 解析器解包（支持 chunked —— uvicorn 默认 chunked） */
    nr_http_response_t rresp;
    memset(&rresp, 0, sizeof(rresp));
    if (nr_parse_http_response(raw, raw_len, &rresp) != 0) {
        fprintf(stderr, "[net] 登记应答 HTTP 解析失败（%zu 字节）\n", raw_len);
        return false;
    }
    char hex[NC_SECRET_LEN * 2 + 1] = { 0 };
    if (!extract_secret_hex(rresp.body, rresp.body_len, hex, sizeof(hex))) {
        fprintf(stderr, "[net] 登记应答里没有 device_secret（body %zu 字节）: ", rresp.body_len);
        size_t show = rresp.body_len < 200 ? rresp.body_len : 200;
        fwrite(rresp.body, 1, show, stderr);
        fprintf(stderr, "\n");
        return false;
    }
    if (!hex_to_bytes(hex, s_secret, NC_SECRET_LEN)) {
        return false;
    }
    mkdir(s_state_dir, 0755);
    f = fopen(path, "wb");
    if (f != NULL) {
        fwrite(hex, 1, strlen(hex), f);
        fclose(f);
    }
    s_have_secret = true;
    fprintf(stderr, "[net] 登记成功：%s\n", s_device_id);
    /* 真机上：网关注册回执 → net 层置「已接入」→ UI 刷新「已登记」标志。
       这里按同一条路走 —— 不报的话设备永远判「未登记」，
       首页的端云入口就只会弹一句提示，功能点不到。
       ensure_secret 在主线程调用，这里可以直接碰 UI。 */
    s_pair_pending = true;
    return true;
}

/* ------------------------------------------------------------------ 请求队列 */
#define HOST_NET_QUEUE_LEN 16
static net_request_t s_q[HOST_NET_QUEUE_LEN];
static int s_q_head = 0;
static int s_q_tail = 0;
static int s_net_queue_marker = 0;

extern "C" QueueHandle_t host_net_queue(void) { return (QueueHandle_t)&s_net_queue_marker; }

extern "C" bool host_net_push(const net_request_t *req)
{
    if (req == NULL) { return false; }
    int next = (s_q_tail + 1) % HOST_NET_QUEUE_LEN;
    if (next == s_q_head) { return false; }
    s_q[s_q_tail] = *req;
    s_q_tail = next;
    return true;
}

static bool host_net_pop(net_request_t *out)
{
    if (s_q_head == s_q_tail) { return false; }
    *out = s_q[s_q_head];
    s_q_head = (s_q_head + 1) % HOST_NET_QUEUE_LEN;
    return true;
}

/* ------------------------------------------------------------------ 带签名的一次往返 */
/* 返回 0 = 成功（*out_biz = 业务码，out_plain = 解密后的业务明文）。 */
static int post_signed(const char *sign_path, const char *req_path,
                       const char *plain, size_t plain_len,
                       char *out_plain, size_t out_plain_cap, int *out_biz)
{
    char ts[32];
    snprintf(ts, sizeof(ts), "%lld", (long long)time(NULL));

    char body[262144];
    size_t body_len = 0;
    char sig[NC_SIGNATURE_HEX_LEN + 1];
    if (nc_build_request("POST", sign_path, ts, (const uint8_t *)plain, plain_len,
                         s_secret, body, sizeof(body), &body_len, sig) != NC_OK) {
        fprintf(stderr, "[net] 组信封失败\n");
        return -1;
    }

    char raw[262144];
    size_t raw_len = 0;
    if (!http_post(req_path ? req_path : sign_path, body, body_len, ts, sig,
                   raw, sizeof(raw), &raw_len)) {
        fprintf(stderr, "[net] HTTP 失败：%s\n", sign_path);
        return -1;
    }

    nr_http_response_t resp;
    memset(&resp, 0, sizeof(resp));
    if (nr_parse_http_response(raw, raw_len, &resp) != 0) {
        fprintf(stderr, "[net] 应答解析失败\n");
        return -1;
    }
    if (nc_verify_response(ts, (const uint8_t *)resp.body, resp.body_len,
                           resp.resp_signature, s_secret) != NC_OK) {
        fprintf(stderr, "[net] 响应验签失败\n");
        return -1;
    }
    int biz = nr_json_get_int(resp.body, resp.body_len, "code", -1);
    *out_biz = biz;

    char b64[262144];
    if (nc_extract_payload_field(resp.body, resp.body_len, b64, sizeof(b64)) != NC_OK) {
        return -2;
    }
    size_t plain_len_out = 0;
    if (nc_decrypt_envelope(b64, s_secret, (uint8_t *)out_plain,
                            out_plain_cap - 1, &plain_len_out) != NC_OK) {
        return -3;
    }
    out_plain[plain_len_out] = '\0';
    return 0;
}

/* ------------------------------------------------------------------ 档案上下文 */
static void load_profile(nr_profile_t *prof)
{
    memset(prof, 0, sizeof(*prof));
    char buf[1024];
    uint32_t n = 0;
    if (ui_data_read_text("/config/profile.json", buf, sizeof(buf), &n) != UI_DATA_OK || n == 0) {
        return;
    }
    char tmp[32] = { 0 };
    if (nr_json_get_string_trunc(buf, n, "edu_stage", tmp, sizeof(tmp)) > 0) {
        snprintf(prof->edu_stage, sizeof(prof->edu_stage), "%s", tmp);
    }
    prof->enrollment_year = nr_json_get_int(buf, n, "enrollment_year", 0);
    prof->device_remaining_quota = nr_json_get_int(buf, n, "device_remaining_quota", -1);
}

static void current_city(char *city, size_t city_cap, char *code, size_t code_cap)
{
    city[0] = '\0';
    code[0] = '\0';
    if (s_city[0]) {
        snprintf(city, city_cap, "%s", s_city);
        snprintf(code, code_cap, "%s", s_city_code);
        return;
    }
    /* 设备侧的权威值在 TF 卡（UI 选完就落盘）—— 与真机同源 */
    ui_data_city_get(city, city_cap);
    ui_data_city_code_get(code, code_cap);
}

/* ------------------------------------------------------------------ 学科包下载 */
/* 心跳应答里的 pending_packs → 真下载 → 存 TF 卡 → 固件的 cards_load 解密解析
   → ui_router_handle_cards() 渲染。（与真机同一条链路） */
static void download_pending_packs(const char *reply, size_t len)
{
    /* 流式取，不建数组 —— 数组上限 8 会让第 3 个包（12 项）装不下。 */
    int total = nr_array_count(reply, len, "pending_packs");
    fprintf(stderr, "[net] pending_packs 解析 rc=0 count=%d\n", total);
    if (total <= 0) {
        size_t show = len < 300 ? len : 300;
        fwrite(reply, 1, show, stderr);
        fprintf(stderr, "\n");
        return;
    }
    char base[128];
    snprintf(base, sizeof(base), "http://%s:%d", s_host, s_port);
    char last_pack[32] = { 0 };
    for (int i = 0; i < total; i++) {
        const char *item = NULL;
        size_t item_len = 0;
        if (nr_array_item(reply, len, "pending_packs", i, &item, &item_len) != 0) { continue; }
        char id[32] = { 0 };
        char rel_path[80] = { 0 };
        char token[200] = { 0 };
        if (nr_json_get_string(item, item_len, "pack_id", id, sizeof(id)) <= 0) { continue; }
        if (nr_json_get_string(item, item_len, "rel_path", rel_path, sizeof(rel_path)) <= 0) { continue; }
        if (nr_json_get_string(item, item_len, "token", token, sizeof(token)) <= 0) { continue; }
        char card_path[128];
        if (nr_map_rel_path(rel_path, card_path, sizeof(card_path)) != 0) { continue; }
        char url[512];
        if (nr_build_download_url(base, token, url, sizeof(url)) <= 0) { continue; }
        static char buf[1 << 21];
        size_t buf_len = 0;
        if (!http_get(url, buf, sizeof(buf), &buf_len)) {
            fprintf(stderr, "[net] 学科包下载失败：%s\n", id);
            continue;
        }
        /* 剥掉 HTTP 头，只留响应体 */
        nr_http_response_t resp;
        memset(&resp, 0, sizeof(resp));
        if (nr_parse_http_response(buf, buf_len, &resp) != 0) { continue; }
        /* 落盘：模拟 TF 卡就是磁盘上的目录 —— 直接建目录 + 写文件。
           （真机走存储任务的 atomic_write；host 侧等价即可。） */
        {
            const char *root = getenv("ABBOT_SIM_STORAGE");
            if (root == NULL || root[0] == '\0') {
                root = "/mnt/openclaw/.openclaw/workspace/abbot/server/storage/sim";
            }
            char full[512];
            snprintf(full, sizeof(full), "%s%s", root, card_path);
            /* 逐级建目录 */
            for (char *q = full + 1; *q; q++) {
                if (*q == '/') {
                    *q = '\0';
                    mkdir(full, 0755);
                    *q = '/';
                }
            }
            FILE *f = fopen(full, "wb");
            if (f == NULL) {
                fprintf(stderr, "[net] 学科包落盘失败（打不开）：%s\n", full);
                continue;
            }
            size_t wrote = fwrite(resp.body, 1, resp.body_len, f);
            fclose(f);
            if (wrote != resp.body_len) {
                fprintf(stderr, "[net] 学科包落盘不完整：%s\n", full);
                continue;
            }
        }
        fprintf(stderr, "[net] 学科包已下载：%s -> %s（%zu 字节）\n", id, card_path, resp.body_len);
        snprintf(last_pack, sizeof(last_pack), "%s", id);
    }
    /* 文件齐了再装载并交给 UI（真机：网络任务下完整个包 → cards_load → 投 UI） */
    if (last_pack[0]) {
        card_pack_t *pack = (card_pack_t *)calloc(1, sizeof(card_pack_t));
        if (pack != NULL) {
            int rc = cards_load(last_pack, s_secret, pack);
            fprintf(stderr, "[net] 卡片装载：%s rc=%d 张数=%d\n", last_pack, rc, (int)pack->count);
            if (rc >= 0) {
                s_pending_pack = pack;   /* 主线程投 UI（LVGL 非线程安全） */
                s_pending_pack_rc = rc;
            } else {
                free(pack);
            }
        }
    }
}

/* ------------------------------------------------------------------ 电子书下载 */
/*
 * 心跳应答里的 pending_books → 真下载 → 存 TF 卡 → 固件书架页就能列出这本书。
 *
 * 以前模拟器只实现了 pending_packs（学科包），电子书这条路是空的 ——
 * 于是面板「真机画面」那屏的模拟设备永远显示「还没有下载内容」，
 * 真机却能下到书，看着像固件 bug，其实是模拟器缺功能。
 *
 * .txt（正文）与 .toc（章节目录）都要下：固件靠同名 .toc 重建章节。
 */
static void download_pending_books(const char *reply, size_t len)
{
    int total = nr_array_count(reply, len, "pending_books");
    fprintf(stderr, "[net] pending_books 解析 rc=0 count=%d\n", total);
    if (total <= 0) {
        return;
    }
    char base[128];
    snprintf(base, sizeof(base), "http://%s:%d", s_host, s_port);
    for (int i = 0; i < total; i++) {
        const char *item = NULL;
        size_t item_len = 0;
        if (nr_array_item(reply, len, "pending_books", i, &item, &item_len) != 0) { continue; }
        char rel_path[80] = { 0 };
        char token[200] = { 0 };
        if (nr_json_get_string(item, item_len, "rel_path", rel_path, sizeof(rel_path)) <= 0) { continue; }
        if (nr_json_get_string(item, item_len, "token", token, sizeof(token)) <= 0) { continue; }
        char dev_path[160];
        if (nr_map_rel_path(rel_path, dev_path, sizeof(dev_path)) != 0) { continue; }
        char url[512];
        if (nr_build_download_url(base, token, url, sizeof(url)) <= 0) { continue; }
        static char buf[4 << 20];   /* 一本书正文最大 4MB，够用 */
        size_t buf_len = 0;
        if (!http_get(url, buf, sizeof(buf), &buf_len)) {
            fprintf(stderr, "[net] 电子书下载失败：%s\n", rel_path);
            continue;
        }
        nr_http_response_t resp;
        memset(&resp, 0, sizeof(resp));
        if (nr_parse_http_response(buf, buf_len, &resp) != 0) { continue; }
        /* 落盘：模拟 TF 卡就是磁盘上的目录 —— 建目录 + 写文件 */
        {
            const char *root = getenv("ABBOT_SIM_STORAGE");
            if (root == NULL || root[0] == '\0') {
                root = "/mnt/openclaw/.openclaw/workspace/abbot/server/storage/sim";
            }
            char full[512];
            snprintf(full, sizeof(full), "%s%s", root, dev_path);
            for (char *q = full + 1; *q; q++) {
                if (*q == '/') {
                    *q = '\0';
                    mkdir(full, 0755);
                    *q = '/';
                }
            }
            FILE *f = fopen(full, "wb");
            if (f == NULL) {
                fprintf(stderr, "[net] 电子书落盘失败（打不开）：%s\n", full);
                continue;
            }
            size_t wrote = fwrite(resp.body, 1, resp.body_len, f);
            fclose(f);
            if (wrote != resp.body_len) {
                fprintf(stderr, "[net] 电子书落盘不完整：%s\n", full);
                continue;
            }
        }
        fprintf(stderr, "[net] 电子书已下载：%s -> %s（%zu 字节）\n",
                rel_path, dev_path, resp.body_len);
    }
}

/*
 * 清理服务端已删除的书（与固件 net_api.cpp 的 books_manifest 清理同一套逻辑）。
 *
 * 模拟器有自己的一套下载实现（真机走 net_sync_pending_assets），
 * 所以这里也要按服务端清单清一遍 —— 否则面板上删了书，
 * 模拟设备的书架上那份还在。
 */
static void cleanup_removed_books(const char *reply, size_t len)
{
    static char manifest[16][64];
    int mcount = 0;
    /* 键不存在 → 一个都不删（老服务端）；键存在但为空 → 服务端确实清空了 → 全删 */
    if (nr_array_count(reply, len, "books_manifest") < 0) {
        return;
    }
    if (nr_parse_str_array(reply, len, "books_manifest", &manifest[0][0],
                           (int)sizeof(manifest[0]),
                           (int)(sizeof(manifest) / sizeof(manifest[0])),
                           &mcount) != 0) {
        return;
    }
    ui_data_file_t files[UI_DATA_MAX_FILES];
    uint32_t fcount = 0;
    if (ui_data_list_files(UI_DATA_DIR_BOOKS, files, UI_DATA_MAX_FILES, &fcount) != UI_DATA_OK) {
        return;
    }
    for (uint32_t i = 0; i < fcount; i++) {
        const char *name = files[i].name;
        size_t n = strlen(name);
        if (n < 5) {
            continue;
        }
        const char *ext = name + n - 4;
        if (strcmp(ext, ".txt") != 0 && strcmp(ext, ".toc") != 0) {
            continue;
        }
        char book[64];
        size_t blen = n - 4;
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
        if (ui_data_delete_file(path) == UI_DATA_OK) {
            fprintf(stderr, "[net] 删除已下架的书：%s\n", name);
        }
    }
}

/* ------------------------------------------------------------------ 对外接口 */
/*
 * 下载课表（schedule_download 是**对象**，不是数组 —— 与 pack/book 不同）。
 *
 * 之前 host 侧根本没处理它 —— 于是面板上改了课表，模拟设备永远不更新
 * /config/schedule.json，首页那块课表就一直不显示（用户反馈「课表一直
 * 没有正常显示」的一半原因；另一半是服务端存了中文星期键）。
 */
static void download_schedule(const char *reply, size_t len)
{
    /* schedule_download 是**对象** —— 必须用 nr_json_get_object 取它的片段，
       平铺查找 rel_path 会拿错 pending_packs[] 里的那一条。 */
    const char *obj = NULL;
    size_t obj_len = 0;
    if (nr_json_get_object(reply, len, "schedule_download", &obj, &obj_len) != 0) {
        return;   /* 服务端没有课表 → 不动设备上的 */
    }
    char rel[128] = { 0 };
    char token[512] = { 0 };
    if (nr_json_get_string(obj, obj_len, "rel_path", rel, sizeof(rel)) <= 0 ||
        nr_json_get_string(obj, obj_len, "token", token, sizeof(token)) <= 0) {
        return;
    }

    char dev_path[160];
    if (nr_map_rel_path(rel, dev_path, sizeof(dev_path)) != 0) {
        return;
    }
    char base[128];
    snprintf(base, sizeof(base), "http://%s:%d", s_host, s_port);
    char url[768];
    if (nr_build_download_url(base, token, url, sizeof(url)) <= 0) {
        return;
    }
    static char buf[256 * 1024];
    size_t buf_len = 0;
    if (!http_get(url, buf, sizeof(buf), &buf_len)) {
        fprintf(stderr, "[net] 课表下载失败：%s\n", rel);
        return;
    }
    nr_http_response_t resp;
    memset(&resp, 0, sizeof(resp));
    if (nr_parse_http_response(buf, buf_len, &resp) != 0) {
        return;
    }
    const char *root = getenv("ABBOT_SIM_STORAGE");
    if (root == NULL || root[0] == '\0') {
        root = "/mnt/openclaw/.openclaw/workspace/abbot/server/storage/sim";
    }
    char full[512];
    snprintf(full, sizeof(full), "%s%s", root, dev_path);
    for (char *q = full + 1; *q; q++) {
        if (*q == '/') {
            *q = '\0';
            mkdir(full, 0755);
            *q = '/';
        }
    }
    FILE *f = fopen(full, "wb");
    if (f == NULL) {
        fprintf(stderr, "[net] 课表落盘失败（打不开）：%s\n", full);
        return;
    }
    size_t wrote = fwrite(resp.body, 1, resp.body_len, f);
    fclose(f);
    if (wrote != resp.body_len) {
        fprintf(stderr, "[net] 课表落盘不完整：%s\n", full);
        return;
    }
    fprintf(stderr, "[net] 课表已下载：%s -> %s（%zu 字节）\n",
            rel, dev_path, resp.body_len);
}

/*
 * 清理服务端已删除的学科包（与固件 net_api.cpp 的 packs_manifest 清理同一套逻辑）。
 * 学科包是**目录** —— 要连里面所有文件一起删。
 */
static void cleanup_removed_packs(const char *reply, size_t len)
{
    static char manifest[16][64];
    int mcount = 0;
    /* 同上：键不存在 → 不删；键存在但为空 → 全删 */
    if (nr_array_count(reply, len, "packs_manifest") < 0) {
        return;
    }
    if (nr_parse_str_array(reply, len, "packs_manifest", &manifest[0][0],
                           (int)sizeof(manifest[0]),
                           (int)(sizeof(manifest) / sizeof(manifest[0])),
                           &mcount) != 0) {
        return;
    }
    ui_data_file_t files[UI_DATA_MAX_FILES];
    uint32_t fcount = 0;
    if (ui_data_list_files(UI_DATA_DIR_SUBJECTS, files, UI_DATA_MAX_FILES, &fcount) != UI_DATA_OK) {
        return;
    }
    for (uint32_t i = 0; i < fcount; i++) {
        const char *name = files[i].name;
        size_t n = strlen(name);
        if (n == 0 || n >= 60) {
            continue;
        }
        /* 只有**含 meta.json 的目录**才是学科包（manifest.json 是平铺文件）。 */
        char meta[96];
        snprintf(meta, sizeof(meta), "%s/%s/meta.json", UI_DATA_DIR_SUBJECTS, name);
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
        if (ui_data_delete_dir(path) == UI_DATA_OK) {
            fprintf(stderr, "[net] 删除已下架的学科包：%s\n", name);
        }
    }
}

extern "C" void host_net_ota_status(ota_status_t *out)
{
    if (out) { memcpy(out, &s_ota_status, sizeof(s_ota_status)); }
}

extern "C" void host_net_init(void)
{
    snprintf(s_host, sizeof(s_host), "%s", env_or("ABBOT_SIM_GATEWAY_HOST", "127.0.0.1"));
    s_port = atoi(env_or("ABBOT_SIM_GATEWAY_PORT", "18843"));
    snprintf(s_device_id, sizeof(s_device_id), "%s", env_or("ABBOT_SIM_DEVICE_ID", "sim_abbot"));
    snprintf(s_state_dir, sizeof(s_state_dir), "%s", env_or("ABBOT_SIM_STATE", "/tmp/abbot_sim_state"));
    fprintf(stderr, "[net] 模拟设备 %s → 网关 http://%s:%d\n", s_device_id, s_host, s_port);
    ensure_secret();
}

/* 工作线程：真正发一次请求（HTTP 可能要几十秒 —— 拍题要真调模型）。
   主线程不阻塞，UI 一直能动；结果回来后再投给 UI。 */
static void host_net_worker(net_request_t req)
{
    static char plain[262144];
    static char reply[262144];
    int biz = -1;

    switch (req.op) {
    case NET_OP_CITY:
        snprintf(s_city, sizeof(s_city), "%s", req.city);
        snprintf(s_city_code, sizeof(s_city_code), "%s", req.city_code);
        fprintf(stderr, "[net] 城市 = %s（码 %s）\n", s_city, s_city_code);
        s_done.store(true);
        return;

    case NET_OP_BOOTSTRAP: {
        char city[32] = { 0 };
        char code[16] = { 0 };
        current_city(city, sizeof(city), code, sizeof(code));
        uint8_t soc = 80;
        float volts = 0.0f;
        hal_power_read_battery(&volts, &soc);
        /* 本地已有的学科包要报上去（真机就是这样）——
           否则服务端每次都把包当「待同步」再发一遍，
           设备收到卡片就跳去翻卡页，把用户正在看的内容顶掉。 */
        char local_packs[1024] = "[]";
        {
            const char *root = getenv("ABBOT_SIM_STORAGE");
            if (root == NULL || root[0] == '\0') {
                root = "/mnt/openclaw/.openclaw/workspace/abbot/server/storage/sim";
            }
            char dir[512];
            snprintf(dir, sizeof(dir), "%s/subjects", root);
            DIR *d = opendir(dir);
            if (d != NULL) {
                char list[900] = { 0 };
                size_t used = 0;
                struct dirent *e;
                while ((e = readdir(d)) != NULL && used < 800) {
                    if (e->d_name[0] == '.') { continue; }
                    int n2 = snprintf(list + used, sizeof(list) - used, "%s\"%s\"",
                                      used ? "," : "", e->d_name);
                    if (n2 <= 0) { break; }
                    used += (size_t)n2;
                }
                closedir(d);
                snprintf(local_packs, sizeof(local_packs), "[%s]", list);
            }
        }
        int n = nr_build_bootstrap_plain_ex(s_device_id, NET_FW_VERSION, (int)soc, 0,
                                            local_packs, "[]", city, code,
                                            plain, sizeof(plain));
        if (n <= 0) { s_done.store(true); return; }
        if (post_signed(NR_PATH_BOOTSTRAP, NULL, plain, strlen(plain), reply, sizeof(reply), &biz) != 0) {
            s_done.store(true);
            return;
        }
        fprintf(stderr, "[net] 心跳应答：biz=%d len=%zu\n", biz, strlen(reply));
        download_pending_packs(reply, strlen(reply));
        download_pending_books(reply, strlen(reply));
        cleanup_removed_books(reply, strlen(reply));
        download_schedule(reply, strlen(reply));
        cleanup_removed_packs(reply, strlen(reply));
        break;
    }

    case NET_OP_SOLVE: {
        nr_profile_t prof;
        load_profile(&prof);
        int n = nr_build_solve_plain(&prof, req.session_id, req.pack_id, req.card_id,
                                     req.jpg, req.jpg_len,
                                     req.hint_level, plain, sizeof(plain));
        if (n <= 0) { s_done.store(true); return; }
        if (post_signed(NR_PATH_SOLVE, NULL, plain, strlen(plain), reply, sizeof(reply), &biz) != 0) {
            s_done.store(true);
            return;
        }
        fprintf(stderr, "[net] 拍题应答：biz=%d\n", biz);
        /* 应答原文转储（排查「方块字」用）：设 ABBOT_DUMP_REPLY=1 才打印。
         * 排字库缺字时需要原文做字符集差集，靠肉眼看渲染图猜不可靠。 */
        if (getenv("ABBOT_DUMP_REPLY") && getenv("ABBOT_DUMP_REPLY")[0] == '1') {
            fprintf(stderr, "[net] 拍题应答原文<<<%s>>>\n", reply);
        }
        break;
    }

    case NET_OP_VOICE: {
        nr_profile_t prof;
        load_profile(&prof);
        char local_time[32] = { 0 };
        time_t now = time(NULL);
        struct tm tmv;
        localtime_r(&now, &tmv);
        strftime(local_time, sizeof(local_time), "%Y-%m-%dT%H:%M:%S", &tmv);
        int n = nr_build_voice_plain(&prof, req.context_page, req.pack_id, req.card_id,
                                     (const uint8_t *)req.pcm, req.pcm_bytes, local_time,
                                     req.voice_history, plain, sizeof(plain));
        if (n <= 0) { s_done.store(true); return; }
        if (post_signed(NR_PATH_VOICE, NULL, plain, strlen(plain), reply, sizeof(reply), &biz) != 0) {
            s_done.store(true);
            return;
        }
        fprintf(stderr, "[net] 语音应答：biz=%d\n", biz);
        break;
    }

    case NET_OP_CARDS: {
        /* UI 短按「打开学科包」→ **本地**解密装载（与真机同一条路）。
         *
         * 真机：网络任务读 TF 卡上的 cards.enc → cards_load（设备密钥在 NVS）→ 投 UI。
         * 包在同步时就已经下到卡上了，**这里不需要再走网络**。
         *
         * 之前这个 op 落到 default → 「未支持的 op=7」→ 请求被丢掉，
         * 卡片永远装不上，点学科包毫无反应（真机没这问题，是 host 侧的缺口）。
         */
        if (req.pack_id[0] == '\0') { s_done.store(true); return; }
        card_pack_t *pack = (card_pack_t *)calloc(1, sizeof(card_pack_t));
        if (pack == NULL) { s_done.store(true); return; }
        int rc = cards_load(req.pack_id, s_secret, pack);
        fprintf(stderr, "[net] 卡片装载：%s rc=%d 张数=%d\n", req.pack_id, rc, (int)pack->count);
        if (rc >= 0) {
            s_pending_pack = pack;      /* 主线程投 UI（LVGL 非线程安全） */
            s_pending_pack_rc = rc;
        } else {
            /* 失败**也要**投给 UI：rc<0 时 router 会给出「不是这台设备下的」
               这类人话提示（它自己负责释放 pack）。
               直接 free 掉的话，UI 那边什么反馈都没有 —— 用户以为点了没反应。 */
            s_pending_pack = pack;
            s_pending_pack_rc = rc;
        }
        s_done.store(true);
        return;
    }

    case NET_OP_OTA_CHECK: {
        char url[512];
        int n = nr_build_ota_url(s_host, "", s_device_id, NET_FW_VERSION, url, sizeof(url));
        if (n <= 0) { s_done.store(true); return; }
        /* 实际请求带 query，签名仍用纯路径 */
        const char *path = strstr(url, "://");
        path = path ? strchr(path + 3, '/') : url;
        char ts[32];
        snprintf(ts, sizeof(ts), "%lld", (long long)time(NULL));
        char body[4096];
        size_t body_len = 0;
        char sig[NC_SIGNATURE_HEX_LEN + 1];
        if (nc_build_request("POST", NR_PATH_OTA_CHECK, ts, (const uint8_t *)"{}", 2,
                             s_secret, body, sizeof(body), &body_len, sig) != NC_OK) {
            s_done.store(true);
            return;
        }
        char raw[262144];
        size_t raw_len = 0;
        /* OTA 检查是 **GET**（服务端 @app.get("/api/v1/ota/check")），
           签名仍按纯路径 NR_PATH_OTA_CHECK 算。 */
        if (!http_get(url, raw, sizeof(raw), &raw_len, ts, sig)) {
            fprintf(stderr, "[net] OTA 检查请求失败\n");
            s_done.store(true);
            return;
        }
        nr_http_response_t resp;
        memset(&resp, 0, sizeof(resp));
        if (nr_parse_http_response(raw, raw_len, &resp) != 0) { s_done.store(true); return; }
        if (nc_verify_response(ts, (const uint8_t *)resp.body, resp.body_len,
                               resp.resp_signature, s_secret) != NC_OK) {
            fprintf(stderr, "[net] OTA 应答验签失败\n");
            s_done.store(true);
            return;
        }
        int biz_local = nr_json_get_int(resp.body, resp.body_len, "code", -1);
        char b64[262144];
        char plain_out[262144];
        size_t plain_len_out = 0;
        if (nc_extract_payload_field(resp.body, resp.body_len, b64, sizeof(b64)) == NC_OK &&
            nc_decrypt_envelope(b64, s_secret, (uint8_t *)plain_out,
                                sizeof(plain_out) - 1, &plain_len_out) == NC_OK) {
            plain_out[plain_len_out] = '\0';
            nr_ota_t info;
            memset(&info, 0, sizeof(info));
            if (nr_parse_ota(plain_out, plain_len_out, &info) == 0) {
                memset(&s_ota_status, 0, sizeof(s_ota_status));
                s_ota_status.has_update = info.has_update != 0;
                snprintf(s_ota_status.current_ver, sizeof(s_ota_status.current_ver), "%s", NET_FW_VERSION);
                snprintf(s_ota_status.latest_ver, sizeof(s_ota_status.latest_ver), "%s", info.latest_ver);
                snprintf(s_ota_status.changelog, sizeof(s_ota_status.changelog), "%s", info.changelog);
                s_ota_status.state = OTA_STATE_IDLE;
                s_ota_status.seq++;
                fprintf(stderr, "[net] OTA 检查：有更新=%d 最新=%s\n", s_ota_status.has_update, s_ota_status.latest_ver);
            }
        }
        (void)biz_local;
        break;
    }

    default:
        fprintf(stderr, "[net] 未支持的 op=%u（host 侧暂不处理）\n", (unsigned)req.op);
        s_done.store(true);
        return;
    }

    /* JPEG / PCM 的所有权随请求转移 —— 用完必须释放（否则内存一路涨） */
    if (req.jpg != NULL) { free((void *)req.jpg); }
    if (req.pcm != NULL) { free((void *)req.pcm); }

    s_biz = biz;
    snprintf(s_reply, sizeof(s_reply), "%s", reply);
    s_done.store(true);
}

/* 主线程调用：取一个请求丢给工作线程；有结果就交给 UI。返回 true = 画面变了。 */
extern "C" bool host_net_pump(void)
{
    if (s_pair_pending) {
        /* 真机上：网关注册回执 → net 层置「已接入」→ UI 刷新「已登记」标志。
           这里按同一条路走 —— 不报的话设备永远判「未登记」，
           首页的端云入口只会弹一句提示，功能点不到。
           必须在 UI 建好之后（host_net_init 早于 UI 初始化）。 */
        s_pair_pending = false;
        ui_router_set_pair_state(UI_PAIR_STATE_READY);
    }
    if (s_done.exchange(false)) {
        /* 收尾：把这一次的在途标记清掉 —— 否则后面所有请求都发不出去 */
        s_inflight = false;
        /* 投递必须在**主线程**（LVGL 不是线程安全的） */
        if (s_pending_pack != NULL) {
            card_pack_t *pack = s_pending_pack;
            int rc = s_pending_pack_rc;
            s_pending_pack = NULL;
            ui_router_handle_cards(pack, rc);
            /* 所有权**已转给 UI**（ui_router_handle_cards 会把它存进 s_cards，
             * 失败时它自己 heap_caps_free）。这里再 free() 就是 use-after-free：
             * UI 仍持有 s_cards 指针，下一帧点「翻面」解引用已释放内存 -> SIGSEGV
             * （2026-12-28 渲染学科卡时实测崩在 ui_pages_card_count()）。
             * 真机走 heap_caps_malloc，不受此影响；受影响的是管理台「真机画面」面板。 */
        } else if (s_biz >= 0 || s_reply[0]) {
            /*
             * 应答**所有权转给 UI 层**（真机也是这样：net 层 malloc，UI 负责 free）。
             * s_reply 是静态数组 —— 直接传进去，UI 第二次 free() 时就是
             * "free(): invalid pointer"，host 渲染器当场崩。
             * 这里复制一份 malloc 出来的副本交给 UI，契约才对得上。
             */
            size_t rlen = strlen(s_reply);
            char *owned = (char *)malloc(rlen + 1);
            if (owned != NULL) {
                memcpy(owned, s_reply, rlen + 1);
                ui_router_handle_net_reply(s_biz, owned, (uint32_t)rlen);
            }
        }
        s_reply[0] = '\0';
        s_biz = -1;
        return true;
    }
    if (!s_inflight) {
        net_request_t req;
        if (host_net_pop(&req)) {
            s_inflight = true;
            std::thread th(host_net_worker, req);
            th.detach();
        }
    }
    return false;
}
