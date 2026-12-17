/**
 * net_req.h —— 设备端请求组装与响应解析（纯 C，**不依赖 Arduino.h**）
 *
 * 与 `include/net_client.h` 同层：同一份实现可在 ESP32 固件与主机侧 native 测试中编译。
 * `net_client.h` 管密码学原语（签名/加密/解密），本文件管**协议形状**：
 * - 组装业务明文 JSON（study/solve、study/voice）；
 * - 按 doc/05 §5.1 自动注入 `edu_stage` / `enrollment_year` / `device_remaining_quota`；
 * - 拼 URL（区分「签名用的纯路径」与「实际请求用的挂载前缀路径」）；
 * - 解析 HTTP 响应（Content-Length 与 chunked 两种收包方式），取出
 *   `X-Resp-Signature` 与响应体原始字节（验签必须用**原始字节**）。
 *
 * 铁律（doc/05 §3.2）：签名 PATH 恒为**纯 API 路径**，不含域名、不含 query、
 * 不含 `/abbot` 挂载前缀；实际请求 URL 才带挂载前缀。
 */
#ifndef ABBOT_NET_REQ_H
#define ABBOT_NET_REQ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- 纯 API 路径（签名口径，doc/05 §3.2） ---------- */
#define NR_PATH_PING      "/api/v1/ping"
/* 自动登记（零码）：设备开机联网后自报身份，网关签发密钥并落盘（doc/04 §1.2）。 */
#define NR_PATH_REGISTER  "/api/v1/device/register"
#define NR_PATH_BOOTSTRAP "/api/v1/sync/bootstrap"
#define NR_PATH_SOLVE     "/api/v1/study/solve"
#define NR_PATH_VOICE     "/api/v1/study/voice"
#define NR_PATH_IDENTIFY  "/api/v1/study/identify"
#define NR_PATH_OTA_CHECK "/api/v1/ota/check"
/* 设备上报本地墙钟（校时记账，doc/05 §5.3）。 */
#define NR_PATH_CLOCK     "/api/v1/device/clock"

#define NR_HTTP_TIMEOUT_MS 20000

/* ---------- 档案注入上下文（doc/05 §5.1） ---------- */
typedef struct {
    char edu_stage[16];          /* 例："JUNIOR" */
    int enrollment_year;         /* 例：2026 */
    int device_remaining_quota;  /* 仅供对账，不参与放行判定 */
} nr_profile_t;

/**
 * 拍题应答（doc/05 §5 的 `/api/v1/study/solve` 响应字段）。
 * 协议字段名只存在于 net_req.c 这一层，UI 只认这个结构 —— UI 不解析协议。
 */
typedef struct {
    char status[24];             /* SOLVED / NEED_DRAFT 等 */
    char display_markdown[2048]; /* 逐步解析正文（扩容至 2KB，避免长推导被截断） */
    char feynman_question[256];  /* 费曼反问 */
    char speech_text[256];       /* 语音转写（边说边拍时） */
    /*
     * 学生这一轮**说的话**（ASR 转写）—— 只有 /api/v1/study/voice 的应答里才有。
     * 语音问答页是**对话式**的：要把「你问了什么」显示成一条消息，
     * 就得拿得到这句转写。拍题应答没有这个字段 → 这里是空串。
     */
    char transcript[160];
    /*
     * 这次应答来自**哪个上下文**（服务端回显）：
     * "voice" = 语音问答页（答案留在本页，像聊天）
     * "card"  = 卡片追问（跳解题步骤页）
     * "result"= 口述思路（跳解题步骤页）
     * 拍题应答没有这个字段 → 这里是空串（按拍题处理）。
     */
    char context_page[16];
    bool has_audio;              /* 是否附带语音 */
    /* F6-2：卡片追问时 —— 学生的回答**对不对**（true=答对）。
     * 服务端由 AI 判定（它手里有卡片的准答案）；
     * 老服务端没这个字段时按 false（不算答对，不记已学）。 */
    bool correct;
    /*
     * 语音音频的**完整下载 URL**（L-2 音频通道）。
     *
     * 服务端把签名 token 直接拼在 query 里（doc/05 §A2）：
     *   http://<host>/abbot/api/v1/content/download?token=<token>
     * 实测长度 230 字符（§五 A1），256 够用。
     *
     * 设备端**不抽 token、不重拼 URL** —— 原样拿去下载。
     */
    char audio_url[256];
    /* 多段播报的完整 URL 列表（空格分隔，第一项与 audio_url 相同）。
     * 空串 = 只有一段（老服务端/短回答）。 */
    char audio_urls[1024];
    int effective_remaining_quota; /* 网关判定的剩余配额 */
} nr_solve_result_t;

/** `/config/profile.json` 解析结果（设备本地档案，doc/04 §3.1）。 */
typedef struct {
    char edu_stage[16];
    int enrollment_year;
    int daily_quota;
    int quota_used_count;
} nr_profile_doc_t;

/**
 * 天气读数（doc/05 §5.2：`weather{temp, text}`）。
 *
 * `valid == false` 表示**暂时没有天气**：服务端回空对象、缺字段、缺 temp
 * 都归到这一种（同一个空态），UI 不得显示 0℃ 或破折号。
 */
typedef struct {
    bool valid;      /* 有没有可用读数 */
    int temp;        /* 摄氏度（整数） */
    char text[32];   /* 中文天气描述，如「晴间多云」 */
} nr_weather_t;

/* ---------- HTTP 响应解析结果 ---------- */
typedef struct {
    int status_code;        /* HTTP 状态码，未解析出时为 0 */
    char resp_signature[65];/* `X-Resp-Signature`（小写十六进制），缺失时为空串 */
    const char *body;       /* 响应体原始字节起点（指向调用方给的 raw 缓冲） */
    size_t body_len;        /* 响应体长度（chunked 时为解码后的长度） */
    bool chunked;           /* 是否走了 chunked 收包 */
} nr_http_response_t;

/**
 * 拼实际请求 URL：`http://<host><mount><path>`。
 * mount 传 "/abbot" 或 ""；path 是纯 API 路径。
 * 返回写入长度（不含结尾 NUL），负数为错误。
 */
int nr_build_url(const char *host, const char *mount, const char *path,
                 char *out, size_t out_cap);

/** OTA 检查的实际请求 URL（含 query），**签名仍用 NR_PATH_OTA_CHECK 纯路径**。 */
int nr_build_ota_url(const char *host, const char *mount,
                     const char *device_id, const char *current_ver,
                     char *out, size_t out_cap);

/* ---------- 业务明文组装（out 可为 NULL，此时只算所需长度，含结尾 NUL） ---------- */

/** `POST /api/v1/study/solve` 明文（doc/05 §5.1）。
 *
 * pack_id / card_id = 当前卡片上下文，键名与语音链路一致
 * （`context.pack_id` / `context.card_id`，doc/05 §4.3 / §5.1）。
 * 没有卡片上下文时传 NULL 或空串 —— 明文里仍然带这两个键、值为空，
 * 服务端据此退化为「纯画面 + 语音」讲解。
 */
int nr_build_solve_plain(const nr_profile_t *prof, const char *session_id,
                         const char *pack_id, const char *card_id,
                         const uint8_t *jpg, size_t jpg_len,
                         uint8_t hint_level,
                         char *out, size_t out_cap);

/** `POST /api/v1/study/voice` 明文。local_time 传 "YYYY-MM-DDTHH:MM:SS"。 */
int nr_build_voice_plain(const nr_profile_t *prof, const char *context_page,
                         const char *pack_id, const char *card_id,
                         const uint8_t *pcm, size_t pcm_len,
                         const char *local_time,
                         const char *history,
                         char *out, size_t out_cap);

/**
 * `POST /api/v1/device/register` 明文（自动登记，**明文请求，不加签不加密**）。
 *
 * 设备开机联网后自动调用，网关按 `device_id` 幂等签发 `device_secret`：
 * 同一个 device_id 重复登记会拿到**同一份**密钥（doc/04 §1.2）。
 *
 * `fw_version` 可传 NULL（不下发固件版本）。
 */
int nr_build_register_plain(const char *device_id, const char *fw_version,
                            char *out, size_t out_cap);

/**
 * 同上，但**带持有证明**（proof）。
 *
 * 为什么需要：登记接口是**无鉴权**的（设备开机自报身份）。服务端以前对
 * 「已登记的 device_id」直接回吐同一份 device_secret —— 等于任何知道
 * device_id 的人都能拿到设备密钥 → 可完整冒充该设备签名调用云端接口。
 *
 * proof = HMAC-SHA256(设备侧引导密钥, device_id)，十六进制。
 * 引导密钥只存在设备 NVS 里，**明文永不上网**（只发 HMAC 结果）。
 * 服务端首次登记时记下 proof；之后只有 proof 对得上的登记请求才回吐密钥。
 *
 * `proof` 可传 NULL / 空串 = 不带这个字段（老网关也能收）。
 */
int nr_build_register_plain_ex(const char *device_id, const char *fw_version,
                               const char *proof, char *out, size_t out_cap);

/**
 * `POST /api/v1/sync/bootstrap` 明文（心跳同步，doc/05 §5）。
 *
 * `city` 是**上报的城市名**（doc/05 §5.2）：服务端解密后读 `payload["city"]`，
 * 写进自己的权威源并用它抓天气。传 NULL 或空串 = 不带这个字段
 * （服务端不会因此清掉已有城市）。
 */
int nr_build_bootstrap_plain(const char *device_id, const char *fw_version,
                             int battery_pct, uint32_t schedule_updated_at,
                             const char *local_packs_json, const char *local_books_json,
                             const char *city,
                             char *out, size_t out_cap);

/**
 * 同上，但**额外带可选的 `city_code`**（城市行政区划码，L-4b）。
 *
 * 协议口径（只增不改）：
 * - `payload["city"]` —— 城市名，**不变**（老服务端照样认）；
 * - `payload["city_code"]` —— **新增的可选字段**：城市库里的 `id`
 *   （地级市 4 位码如 `1301`；直辖市 2 位如 `11`；
 *   **台湾 22 条是 GeoNames 第三方 id**，形如 `tw1665194` —— 原样上报）。
 *   传 NULL / 空串 = **不带这个字段**（老固件 / 老服务端行为完全不变）。
 *
 * 服务端收到码就**按码取坐标**，收不到就退回按城市名取（向后兼容）。
 */
int nr_build_bootstrap_plain_ex(const char *device_id, const char *fw_version,
                                int battery_pct, uint32_t schedule_updated_at,
                                const char *local_packs_json, const char *local_books_json,
                                const char *city, const char *city_code,
                                char *out, size_t out_cap);

/**
 * `POST /api/v1/device/clock` 明文（校时上报，doc/05 §5.3）。
 *
 * - `epoch`：Unix 秒（**UTC 时刻**）
 * - `local_time`：`"YYYY-MM-DDTHH:MM:SS"`（**UTC+8 墙钟**）
 * - `source`：`"ntp"`（在线校时；设备端已无手动校时入口，F9-1）
 *
 * 服务端只把这份墙钟存成**副本**（设备自己的 RTC + NVS 才是权威，doc/04 §1.3）；
 * 上报失败不影响设备本地校时结果。
 */
int nr_build_clock_plain(long long epoch, const char *local_time, const char *source,
                         char *out, size_t out_cap);

/**
 * 解析 `/config/profile.json`，取学段与配额基准。
 * 返回 0 成功；-1 解析失败（缺字段或格式不对）。
 */
int nr_parse_profile(const char *json, size_t len, nr_profile_doc_t *out);

/* ---------- JSON 数组遍历（bootstrap 的待同步清单是数组） ---------- */

/** 数组 `key` 的元素个数（空数组返回 0；没有该键返回 -1）。 */
int nr_array_count(const char *json, size_t len, const char *key);

/**
 * 取对象字段 `key` 指向的**对象片段**（`{...}` 内部），`*out_start` / `*out_len`
 * 指向该对象在原 JSON 中的位置。
 *
 * 为什么需要它：bootstrap 应答里 `schedule_download` 是对象，而 `rel_path` 这个键
 * 在 `pending_packs[]` 的每个元素里也出现过 —— 平铺查找会拿错那一条。
 * 返回 0 成功；-1 没有该键或不是对象。
 */
int nr_json_get_object(const char *json, size_t len, const char *key,
                       const char **out_start, size_t *out_len);

/**
 * 取数组 `key` 的第 `index` 个元素（0 起），
 * `*out_start` / `*out_len` 指向该元素在原 JSON 中的位置（不含外层空白）。
 * 返回 0 成功；-1 下标越界或没有该键。
 */
int nr_array_item(const char *json, size_t len, const char *key, int index,
                  const char **out_start, size_t *out_len);

/* ---------- 待同步资产（bootstrap 应答的 pending_packs / pending_books） ---------- */

#define NR_MAX_PENDING 16

typedef struct {
    char id[32];      /* pack_id / book_id */
    char rel_path[80];/* 服务端 storage/ 下的相对路径 */
    char token[200];  /* 短时签名下载 token（doc/05 §3.3） */
} nr_pending_t;

/**
 * 取「字符串数组」（bootstrap 的 books_manifest 用）：
 *
 * `out` 是二维数组：第 i 项写在 `out + i*item_cap`，每项 item_cap 字节（含结尾 NUL）。
 * 返回实际取到的项数（写在 *out_count）。
 */
int nr_parse_str_array(const char *json, size_t len, const char *array_key,
                       char *out, int item_cap, int max, int *out_count);
int nr_parse_pending(const char *json, size_t len, const char *array_key, const char *id_key,
                     nr_pending_t *out, int max, int *out_count);

/* ---------- OTA 检查应答（doc/05 §5 的 /api/v1/ota/check） ---------- */

typedef struct {
    int has_update;
    char latest_ver[24];
    char sha256[65];
    uint32_t size;
    char bin_url[224];
    char changelog[256];  /* 更新说明（超长截断） */
} nr_ota_t;

/** 解析 OTA 检查应答。返回 0 成功；-1 参数非法。 */
int nr_parse_ota(const char *json, size_t len, nr_ota_t *out);

/* ---------- 下载链接拼装 ---------- */

/**
 * 拼签名资产下载地址：`{base}/api/v1/content/download?token={token}`。
 * base 是网关基址（`http://<host><mount>`）。返回写入长度，-1 参数非法或被截断。
 */
int nr_build_download_url(const char *base, const char *token, char *out, size_t out_cap);

/* ---------- 服务端相对路径 -> 设备 TF 卡路径 ---------- */

/**
 * 把服务端 `storage/` 下的相对路径映射成设备 TF 卡路径：
 *   packs/<id>/xxx     -> /subjects/<id>/xxx
 *   books/<name>.xxx   -> /books/<name>.xxx
 *   schedules/xxx      -> /config/xxx
 * 返回 0 成功；-1 无法识别的前缀。
 */
int nr_map_rel_path(const char *rel_path, char *out, size_t out_cap);

/* ---------- JSON 取值（扁平对象，值为 string / number / bool） ---------- */

/** 取字符串字段（自动解转义）。返回写入长度（不含结尾 NUL），负数为错误。 */
int nr_json_get_string(const char *json, size_t len, const char *key,
                       char *out, size_t out_cap);
/**
 * 取字符串字段，**超长时截断**而不是失败。
 * 解题步骤正文可能很长，截断比整条丢弃可用；返回值是写入的字节数（不含结尾 NUL）。
 */
int nr_json_get_string_trunc(const char *json, size_t len, const char *key,
                             char *out, size_t out_cap);

/**
 * 解析拍题应答明文 -> `nr_solve_result_t`。
 * 返回 0 成功（字段缺失时对应位置为空串 / 默认值），-1 入参非法。
 */
int nr_parse_solve_result(const char *json, size_t len, nr_solve_result_t *out);

/**
 * 从 bootstrap 应答明文里取天气 -> `nr_weather_t`。
 *
 * 返回值：
 *   0 取到可用读数（temp 与 text 都有）；
 *   1 应答里没有可用天气（缺 `weather`、空对象、缺 temp、缺 text —— 全是同一个空态）；
 *  -1 入参非法。
 */
int nr_parse_weather(const char *json, size_t len, nr_weather_t *out);

int nr_json_get_int(const char *json, size_t len, const char *key, int fallback);
int nr_json_get_bool(const char *json, size_t len, const char *key, bool fallback);

/* ---------- HTTP 响应解析 ---------- */

/**
 * 解析 `状态行 + 头 + 体` 的原始字节。支持 Content-Length 与 chunked 两种收包方式。
 * body 指针指向 raw 内部（chunked 时为解码后的原地结果），raw 需由调用方保持存活。
 * 返回 0 成功，负数为错误。
 */
int nr_parse_http_response(char *raw, size_t raw_len, nr_http_response_t *out);

/**
 * 从 WAV 容器头里找 PCM 数据的起点（边下边播用）。
 *
 * 返回 1 = 已定位到 data 区（*out_skip 为 data 起始偏移）；
 *      0 = 头字节还不够，需再读（*out_need 为建议字节数）；
 *     -1 = 不是 WAV（整段按裸 PCM 播）；
 *     -2 = 容器头异常（按裸 PCM 处理，别卡死）。
 */
int nr_wav_find_pcm(const uint8_t *head, size_t head_len, size_t *out_skip, size_t *out_need);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_NET_REQ_H */
