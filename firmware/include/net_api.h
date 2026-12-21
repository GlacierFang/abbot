/**
 * net_api.h —— 设备端云业务请求层（设备侧接口契约）
 *
 * 与 `include/net_client.h` 的分工（doc/04 §六）：
 *   - net_client.h ：纯 C 安全信封原语（SHA-256 / HMAC / AES-128-CTR / Base64 / 签名 / 验签 / 解密）。
 *                    **不依赖 Arduino.h**，同一份实现可在固件与主机侧 native 测试中编译。
 *   - net_api.h    ：本文件。Wi-Fi 连接、NTP 校时、登记握手、加密 POST 等**业务请求层**接口，
 *                    由 `task_net_worker` 调用。
 *
 * 业务明文的**字段形状真相源是 doc/05 §5.1**，本层不得自行改变字段语义。
 * 签名 PATH 恒为**纯 API 路径**（如 "/api/v1/study/solve"），与网关挂载前缀无关（doc/05 §3.2）。
 *
 * 本头文件**不依赖 Arduino.h** —— 这样 `src/net/net_dispatch.c` 这类调度逻辑可以在主机侧编译与单测。
 */
#ifndef ABBOT_NET_API_H
#define ABBOT_NET_API_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "audio_retry.h"
#include "cards.h"
#include "net_req.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- 网络请求的 op（UI 核 / 相机任务 → 网络任务） ---------- */
#define NET_OP_SOLVE     1 /* 拍题（带图） */
#define NET_OP_VOICE     2 /* 语音问答 */
#define NET_OP_BOOTSTRAP 3 /* 心跳同步 */
#define NET_OP_PROFILE   5 /* 档案同步（学段/配额基准，由存储任务读 TF 卡后投递） */
#define NET_OP_REGISTER  6 /* 自动登记（零码，doc/04 §1.2） */
#define NET_OP_CARDS    7 /* 学科卡片包（本地解密 + 解析） */
#define NET_OP_OTA_CHECK 8 /* 固件升级：只查更新（进页面自动），不下载不安装 */
#define NET_OP_OTA_INSTALL 12 /* 固件升级：确认后下载安装（用户按「开始升级」） */
#define NET_OP_CITY     9 /* 设置城市（UI 核写入 net 层缓存，随下一次心跳上报） */
#define NET_OP_IDENTIFY 11 /* 识物（带图，只回名称/类型/简介） */
#define NET_OP_AUDIO   10 /* 下载一段语音音频（L-2 音频通道：拿到 URL → 下载 → 播放） */

/** 固件版本号（心跳上报与 OTA 比对用）。 */
#define NET_FW_VERSION "1.0.71"  /*OTA 电量闸方案A：没装电池/仅USB(电压<3400mV)不拦升级，页面只提示；3400~3600mV 才算真低电 */

/**
 * 网络请求（UI 核 / 相机任务 → 网络任务）。
 *
 * 载荷是**业务参数**，不是密文 —— 加签、加密、信封封装全部在网络任务内完成
 * （doc/05 §5.1：net 层是注入与加密的唯一职责，UI 不感知、也不得自行拼装）。
 * 解密后的业务明文由网络任务经 `q_ui_command`（kind=2）投回 Core 1。
 *
 * `jpg` 的**所有权随本请求转移**：相机任务交出后不再释放，由网络任务用完释放。
 */
typedef struct {
    uint8_t op;          /* 见 NET_OP_* */
    uint8_t hint_level;  /* 0=首次求解 1/2=阶梯提示 */
    uint8_t reserved;
    /* 注：原 `with_voice` 字段已删除（边说边拍早砍；语音交互走 NET_OP_VOICE）。 */
    char session_id[32]; /* 本题会话号 */
    uint8_t *jpg;        /* 图像缓冲：所有权随请求转移，用完由网络任务释放 */
    uint32_t jpg_len;
    const int16_t *pcm;  /* 16kHz PCM（可为空） */
    uint32_t pcm_bytes;  /* PCM **字节数**（16bit/Mono 裸 PCM = 采样点数 × 2） */
    char context_page[16]; /* NET_OP_VOICE：当前页面 */
    char pack_id[24];      /* NET_OP_VOICE / NET_OP_SOLVE / NET_OP_CARDS：学科包 id */
    char card_id[24];      /* NET_OP_VOICE / NET_OP_SOLVE：当前卡片 id */
    /*
     * NET_OP_VOICE：**前几轮对话**（学生问 + 助手答的摘要，设备端攒的）。
     * 语音问答页是对话式的 —— 「那第二步呢」这种追问要接得上话，
     * 就得把前面的问答带上去（服务端只做一次问答，不自己存历史）。
     */
    char voice_history[1200];
    char edu_stage[16];    /* NET_OP_PROFILE：学段 */
    int enrollment_year;   /* NET_OP_PROFILE：入学年 */
    int remaining_quota;   /* NET_OP_PROFILE：本地估算的剩余配额（仅供对账） */
    /*
     * NET_OP_CITY：用户设置的城市名（doc/05 §5.2）。
     * net 任务把它存进 net 层缓存，下一次心跳（bootstrap）明文里带上。
     * 城市名**不是经纬度** —— 服务端自己解析地名。
     */
    char city[32];
    /*
     * NET_OP_CITY：城市**行政区划码**（L-4b，可选）。
     * 与 `city` 一起上报，服务端按码取坐标（更准、且覆盖全部 361 城）。
     * 台湾 22 条的码是 GeoNames 第三方 id（形如 "tw1665194"）—— **原样上报**，
     * 服务端按同一份城市库原样查得到。
     */
    char city_code[16];
    /*
     * NET_OP_AUDIO：服务端下发的语音音频**完整下载 URL**（L-2 音频通道）。
     *
     * URL 里已经带好签名 token（query 参数），设备端**不抽 token、不重拼 URL** ——
     * 原样拿去下载（doc/05 §A2）。
     */
    char audio_url[256];
    /* 注：NET_OP_AUDIO 的**多段 URL 列表**（空格分隔）复用上面的 voice_history 字段传递，
     * 不新增字段（队列元素 4 份、以及 UI 任务栈上的临时变量都很紧）。 */
    /* NET_OP_AUDIO：这次播报所属的**语音代次**（F4-5）。
     *
     * 作用：网络任务据此判断「用户是不是已经转去做别的事了」——
     * 是了就把这次语音作废（不播、不报错、不重试）。
     */
    uint32_t voice_gen;
} net_request_t;

/* ===================== 档案注入上下文（doc/05 §5.1） ===================== */
/**
 * 由 net 层从 TF 卡 `/config/profile.json` 读取并维护，组装
 * `/api/v1/study/solve` 与 `/api/v1/study/voice` 明文时**自动注入**：
 *   - edu_stage             缺省或不在枚举内 -> 服务端 4004 -> 屏幕显示「请先在设置里完成学段选择」
 *   - enrollment_year      同上，必填
 *   - device_remaining_quota 仅供服务端对账，不参与放行判定（doc/05 §4.2）
 * UI 状态机不得自行拼装这三个字段。
 */
typedef struct {
    char edu_stage[16];         /* 例："JUNIOR" */
    int enrollment_year;        /* 例：2026 */
    int device_remaining_quota; /* 本地估算上报值，服务端不信任 */
} NetProfileContext;

bool net_profile_load(NetProfileContext *out);
/**
 * 注入档案上下文（`edu_stage` / `enrollment_year` / 本地估算的剩余配额）。
 *
 * **为什么不是 net 层自己去读 TF 卡**：TF 卡由 `task_storage` 独占串行化访问
 * （doc/02 §4.1），net 任务另开一路 SD 访问会与它抢总线。
 * 因此由读档案的一侧解析完 `profile.json` 后调本函数写入 net 层缓存，
 * net 层只负责在组装明文时**自动注入**（doc/05 §5.1）。
 */
bool net_profile_set(const char *edu_stage, int enrollment_year, int remaining_quota);
/** 以网关下发的 `effective_remaining_quota` 覆盖本地显示值（doc/04 §3.1）。 */
bool net_profile_update_quota(int effective_remaining_quota);
/** 读取最近一次由网关覆盖的剩余配额（未联网过则返回 -1）。 */
int net_profile_remaining_quota(void);

/* ---------- 城市缓存（doc/05 §5.2） ---------- */
/**
 * 写入 net 层城市缓存（用户设置的城市名）。
 *
 * **为什么不是 net 层自己去读 TF 卡**：TF 卡由 `task_storage` 独占串行化访问
 * （doc/02 §4.1），net 任务另开一路 SD 访问会与它抢总线。
 * 因此由读卡的一侧（UI）解析后调本函数写入 net 层缓存，
 * net 层只负责在组装心跳明文时带上（doc/05 §5.2）。
 *
 * 城市名**不是经纬度**：服务端拿它自己做地名解析。
 */
void net_set_city(const char *city);
/** 取当前上报用的城市名（没设置过返回空串）。 */
const char *net_get_city(void);

/**
 * 写入 net 层城市**行政区划码**缓存（L-4b，与 net_set_city() 配套）。
 *
 * 码来自固件内置城市库（city_db）：地级市 4 位码（1301）、直辖市 2 位（11）、
 * 台湾 22 条是 GeoNames 第三方 id（tw1665194）—— 一律**原样存**。
 * 空串 = 没码（服务端退回按城市名取坐标，行为与 L-4b 之前一致）。
 */
void net_set_city_code(const char *code);
/** 取当前上报用的城市码（没设置过返回空串）。 */
const char *net_get_city_code(void);

/** 设备唯一标识（`esp32s3_xxxxxxxx`），心跳与登记用。 */
const char *net_device_id(void);

/* ===================== Wi-Fi ===================== */
struct WifiApInfo {
    char ssid[33];
    int32_t rssi;
    bool is_encrypted;
    bool is_saved;
};
/* C 侧也能直接用这个类型名（主机侧单测 wifi_model 时要用）。 */
typedef struct WifiApInfo WifiApInfo;

enum WifiConnState {
    WIFI_STATE_DISCONNECTED = 0,
    WIFI_STATE_SCANNING,
    WIFI_STATE_CONNECTING,
    WIFI_STATE_CONNECTED,
    WIFI_STATE_AUTH_FAILED
};

void net_wifi_init_auto_connect(void);
void net_wifi_start_async_scan(void);
/**
 * 取扫描结果。
 *
 * 返回值语义（UI 要靠它区分「还在扫」和「扫完一个都没扫到」）：
 *   > 0  扫到的网络数（已填进 out_list）
 *   = 0  扫描已结束，但周边一个网络都没扫到
 *   < 0  还在扫，稍后再问
 */
int net_wifi_get_scan_results(struct WifiApInfo *out_list, int max_count);
bool net_wifi_connect_and_save(const char *ssid, const char *password);
enum WifiConnState net_wifi_get_state(void);
int8_t net_wifi_get_rssi(void);

/* ---------- Wi-Fi：UI 核只发请求，真活儿在网络任务（doc/02 §4.1） ----------
 *
 * 分工（跨核铁律：Core 0 产出的结果必须经共享缓冲回 Core 1，禁止裸共享变量乱写）：
 *   - UI 核（Core 1）：net_wifi_request_scan() / net_wifi_submit_connect()
 *     只负责**提交请求**与**读状态**，绝不自己调 WiFi 驱动、绝不阻塞；
 *   - 网络任务（Core 0）：net_wifi_service_scan() / net_wifi_service_connect()
 *     每轮循环推进一次，把扫描结果收进缓存、把连接请求执行掉。
 */

/** 请求扫描周边热点（幂等；重复调用只会重新扫一次）。 */
void net_wifi_request_scan(void);
/**
 * 网络任务调用：推进扫描并把结果收进缓存。
 * 返回：>0 = 扫到的网络数；0 = 扫完但没扫到；-1 = 还在扫。
 */
int net_wifi_service_scan(void);
/** UI 读缓存里的扫描结果（拷贝出去）。返回条数。 */
int net_wifi_get_cached_scan(struct WifiApInfo *out, int max_count);
/** 缓存里是否已经有一次**完成**的扫描结果。 */
bool net_wifi_scan_cache_ready(void);
/** 扫描结果序号：每完成一次扫描 +1（UI 靠它判断「有没有新结果」）。 */
uint32_t net_wifi_scan_seq(void);

/**
 * 提交连接请求（SSID + 密码）。
 * 密码只拷进内存缓冲，**不进日志、不进 NVS**（连上之后才写 NVS）。
 */
bool net_wifi_submit_connect(const char *ssid, const char *password);
/** 网络任务调用：取走连接请求并发起连接（非阻塞）。返回 true = 处理了一个请求。 */
bool net_wifi_service_connect(void);
void net_net_note_result(bool ok);
void net_wifi_watchdog(void);
/* 网络失败计数（连续 3 次触发 WiFi 重连） / WiFi 看门狗（任务循环每 ~10s 调一次） */
void net_net_note_result(bool ok);
void net_wifi_watchdog(void);
/**
 * 网络任务调用：推进连接。
 * 返回：1 = 已连上；0 = 还在连；-1 = 连不上（超时或密码不对）。
 */
int net_wifi_connect_poll(void);
/** 连接结果序号：每次连接出结果（成功或失败）+1。 */
uint32_t net_wifi_connect_result_seq(void);
/** 最近一次连接结果：1 = 连上，-1 = 没连上。 */
int net_wifi_connect_result(void);

/** 读已保存网络的 SSID（给 UI 标「★」）。没保存过返回 false。 */
bool net_wifi_get_saved_ssid(char *out, size_t cap);

/* ---------- 设备状态快照（顶部状态栏用） ---------- */
/**
 * 顶栏三格需要的三样数据：Wi-Fi 状态与已连 SSID、电量百分比。
 *
 * **由网络任务（Core 0）采集，UI 核只读副本** —— UI 不直接读 I2C 电量计
 * （MAX17043 与摄像头共用 I2C，拍照期间读会超时并阻塞 LVGL 任务），
 * 也不直接问 Wi-Fi 驱动。抄一份出来，避免两边同时改同一个结构体。
 */
typedef struct {
    int wifi_state;   /* WifiConnState */
    char ssid[33];    /* 已连接的 SSID；没连上时是空串 */
    int battery_soc;  /* 电量百分比；-1 = 还没读到 */
} net_device_status_t;

/** 网络任务调用：按节拍刷新状态快照（电量 60 秒读一次 I2C）。 */
void net_poll_device_status(void);
/**
 * UI 核调用：取一份状态快照副本。
 *
 * 返回 false = 正好撞上网络任务在写（**out 未被改动**，调用方沿用上一份即可）。
 * 宁可显示上一次的旧值，也不要半截数据上屏。
 */
bool net_get_device_status(net_device_status_t *out);

/* ===================== 登记与时间 ===================== */
bool net_sync_ntp_time(void);

/* ---------- 时钟熔断与低磨损检查点（doc/04 §1.3） ---------- */

/** 开机初始化：读出上次校时时间，判定时钟是否可信（熔断）。true = 可信。 */
bool net_clock_boot_init(void);

/** 当前时钟是否处于熔断态（true = 加密业务请求应暂缓）。 */
bool net_clock_is_unverified(void);

/** 熔断闸门：用户主动触发的加密请求（拍题 / 语音 / OTA 检查）先过这一关。 */
bool net_clock_gate_user_request(const char *tag);

/** 标记「刚刚完成一次可信校时」—— 解熔断并把 last_ntp 落 NVS。 */
void net_clock_note_verified(void);

/** 整点低磨损检查点：到点才写一次 sys_clock。true = 本次写了。 */
bool net_clock_checkpoint_if_due(void);

/**
 * 校时上报（doc/05 §5.3）：把设备本地墙钟补报给服务端。
 *
 * **只能在 net worker（Core 0）里调用** —— 里面是阻塞式 HTTP。
 * UI（Core 1）只负责「标记待上报」，由 net worker 联网后补发。
 *
 * 服务端只存**副本**（设备 RTC + NVS 才是权威，doc/04 §1.3）：
 * 上报失败不影响设备本地校时结果，下一次再试。
 */
bool net_clock_report_pending(void);

/** 重试 NTP 校时（熔断态下用来解除熔断）。timeout_ms = 本次等待上限。 */
bool net_clock_retry_sync(uint32_t timeout_ms);
/**
 * 旧路径：网页端生成 6 位码、设备敲码换密钥。**默认不暴露**，仅在自动登记不可用时兜底。
 */
/**
 * 自动登记（零码，doc/04 §1.2）。
 *
 * 设备联网后用芯片 MAC 派生的 `device_id`（`esp32s3_<mac8>`）向网关自报身份，
 * 网关幂等签发 `device_secret` 并返回；本函数把密钥写进 NVS。
 * **设备侧零输入**：不弹码、不进虚拟键盘、不要求家长操作。
 */
bool net_auto_register(void);

/** 本机是否已持有设备密钥（NVS 里有 `device_secret`）。 */
bool net_is_paired(void);
void net_clear_secret(void);
/** 取走并清除「服务端说未登记(4002)」标志。 */
bool net_take_unregistered(void);

/* ===================== 端云加密通信 ===================== */
/**
 * 内部自动完成：明文 AES-128-CTR 加密 -> 请求签名 -> HTTP POST ->
 * 响应签名校验 -> 信封解密。api_path 必须是**纯 API 路径**。
 * out_resp_plain_json 为解密后的业务明文（**堆内存，调用方负责 free**）。
 */
bool net_post_encrypted_json(const char *api_path, const char *plain_req_json,
                             int *out_biz_code, char **out_resp_plain_json);

/* 业务高级封装（内部组装 JSON 并调用 net_post_encrypted_json，HTTP 超时锁定 20s） */
bool net_sync_bootstrap(const char *bootstrap_req_json, int *out_biz_code, char **out_resp_json);
/**
 * 心跳同步（自组装请求明文）：设备标识、固件版本、电量、已装学科包与电子书列表
 * 全部由本层内部采集与填充，调用方不感知。
 *
 * 请求明文里带**上报城市**（doc/05 §5.2）：城市取自 net 层缓存（`net_set_city()`），
 * 没设置过就不带这个字段。
 */
bool net_sync_bootstrap_auto(int *out_biz_code, char **out_resp_json);
/**
 * 只发图片（"边说边拍"已废弃，solve 明文不再带 pcm_base64）。
 * edu_stage / enrollment_year / device_remaining_quota 由本层从 profile 缓存自动注入。
 * pack_id / card_id 为当前卡片上下文，写进明文的 context.pack_id / context.card_id（doc/05 §5.1）。
 */
bool net_study_solve(const char *session_id, const char *pack_id, const char *card_id,
                     const uint8_t *jpg_data, size_t jpg_len,
                     uint8_t hint_level, int *out_biz_code, char **out_resp_json);
bool net_study_identify(const uint8_t *jpg_data, size_t jpg_len,
                        int *out_biz_code, char **out_resp_json);
bool net_study_voice(const char *context_page, const char *pack_id, const char *card_id,
                     const uint8_t *pcm_data, size_t pcm_len,
                     const char *history,
                     int *out_biz_code, char **out_resp_json);

/* ===================== 固件升级（doc/04 固件升级章节） ===================== */

/**
 * 查更新：`GET /api/v1/ota/check?device_id=&current_ver=`（走标准设备签名 Header）。
 *
 * GET 没有请求体 —— 签名串里的 `SHA256(raw_body)` 取**空串**的摘要
 * （e3b0c442…，与 doc/05 §3.4 的空 body 向量同一组）；签名 PATH 恒为纯 API 路径
 * `/api/v1/ota/check`（不含域名 / query / 挂载前缀）。
 *
 * 应答是加密信封，解开后是 doc/05 §5 约定的字段形状
 * （has_update / latest_ver / sha256 / size / bin_url / changelog）。
 *
 * 返回 true 表示**已拿到并解开应答**（has_update 为 0 也算成功 ——
 * 「当前已是最新版本」是正常结果，不是错误）。
 */
bool net_ota_check(nr_ota_t *out);

/* ===================== 学科卡片包（doc/04 §四） ===================== */
/**
 * 载入并解密一个学科包的卡片。
 *
 * 解密在**网络任务**里做 —— 设备密钥只存在 NVS，UI 层不碰密钥、不碰加密；
 * 解出来的卡片经 `q_ui_command`（kind=6）投回 Core 1 渲染。
 *
 * `out` 由调用方分配（`card_pack_t`）。
 * 成功返回卡片张数；失败返回负的错误码（`CARDS_ERR_*`）。
 */
int net_cards_load(const char *pack_id, card_pack_t *out);

/* ===================== 资产下载 ===================== */

/** 网关基址（如 `http://ruohan.site/abbot`），用于拼下载地址。 */
void net_gateway_base(char *out, size_t out_cap);

/**
 * 下载一个签名资产、校验完整性并落到 TF 卡（doc/04 §六 第 4 条）。
 *
 * - `signed_url`：完整下载地址（token 在 query 里，不加签不加密）；
 * - `save_path`：设备侧 TF 卡路径（如 `/subjects/m7_geo/cards.enc`）；
 * - `expected_sha256`：传 NULL 时用响应头 `X-File-Sha256` 作期望值（doc/04 §五）。
 *
 * TF 卡由 `task_storage` 独占串行化访问（doc/02 §4.2），所以本函数**不直接写卡**，
 * 而是把已校验的缓冲交给存储任务落盘并等它回执。
 * 返回 true 表示已校验且已落盘。
 */
bool net_download_signed_asset(const char *signed_url, const char *save_path,
                               const char *expected_sha256);

/**
 * 同步心跳应答里「待下载」的资产（课表 / 学科包 / 电子书）。
 *
 * `bootstrap_json` 是心跳应答的解密明文。函数会：
 *   1. 取出 `schedule_download` 与 `pending_packs[]` / `pending_books[]` 里的
 *      `rel_path` 与 `token`；
 *   2. 把服务端相对路径映射成设备 TF 卡路径（doc/04 §2.1 目录树）；
 *   3. 逐个走 `net_download_signed_asset` 下载并落盘（校验 SHA-256）。
 *
 * 返回 true 表示清单解析成功（个别资产下载失败只记日志，不影响其余）。
 */
bool net_sync_pending_assets(const char *bootstrap_json, size_t len);
/** 设备直连 Open-Meteo 取天气（geocoding+实况，时区 Asia/Shanghai）。
 *  成功返回 true 并把 malloc 的 `{"weather":{"temp":N,"text":"晴"}}` 给 out_json（调用方 free）；
 *  10 分钟内同城市不重复请求（返回 false）。 */
bool net_weather_direct(char **out_json);

/* ===================== 语音音频通道（L-2） ===================== */

/**
 * 流式取音频并边收边送功放（「边下边播」）。
 *
 * 不落盘、不等整段下完：HTTP 一边收 PCM 分片一边投给音频任务
 * （每次 AUDIO_CHUNK_PCM_MAX 采样点），第一片到手就能出声。
 * 响应体是 WAV 容器时自动跳过容器头，只把 data 区的裸 PCM 送功放。
 *
 * 返回 AUDIO_FETCH_OK = 播完；AUDIO_FETCH_ABORTED = 被用户抢占（正常让位）；
 *      AUDIO_FETCH_NET_FAIL = 网络层失败（可重试）；AUDIO_FETCH_LOCAL_FAIL = 参数非法。
 *
 * 断点续传（1.0.69）：resume_offset > 0 = 这段前面已经播掉了这么多字节，
 * 从文件的这个偏移接着下（服务端支持 Range）。截断时用 out_resume_offset 回报
 * 可续传的偏移 —— 已播出去的声音不重播，链路抖一下不会听感中断。
 */
audio_fetch_result_t net_stream_audio_to_speaker(const char *audio_url, uint32_t voice_gen,
                                                bool is_last_segment,
                                                uint32_t resume_offset,
                                                uint32_t *out_resume_offset);


/* ===================== 调度层（纯 C，可主机侧单测） ===================== */
/**
 * 按 `net_request_t.op` 分派到对应端点。
 *
 * 返回值：**业务码**（0 成功；4004 学段未设置等业务错误；-1 网络/协议失败）。
 * `*out_resp_json` 为解密后的业务明文（**堆内存，调用方负责 free**；无数据时置 NULL）。
 *
 * 调度与「注入 + 加签 + 加密」的职责边界（doc/05 §5.1）：本函数只选端点、传参数；
 * 明文组装与加密一律由 net_api 层完成，UI 不参与。
 */
int net_dispatch(const net_request_t *req, char **out_resp_json);

#ifdef __cplusplus

}
#endif

#endif /* ABBOT_NET_API_H */
