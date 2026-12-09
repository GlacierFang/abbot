/**
 * audio_retry.h —— 语音音频下载的重试策略（F4-5）
 *
 * 口径来源：产品口径第 7 条（取不回来 → 自动重试短间隔 1~2 次 → 仍失败才报错）
 * + abbot/doc/05 §A2（完整 URL 直下，不抽 token）。
 *
 * 为什么单独成文件（而不是塞进 net_api.cpp）：
 *   这套判定是**纯逻辑**（不碰网络、不碰 TF 卡），可以在 host 上单测 ——
 *   「失败几次才报错、间隔多久、什么时候不该重试」这条路径不靠真机就能验。
 *
 * 三条铁律：
 *   1. 只有**网络层失败**才重试（HTTP 失败 / 超时 / 校验不过）—— 网络抖动是常态。
 *   2. **本地失败**（TF 卡写不进去、参数非法）不重试 —— 重试只是白等。
 *   3. **被用户操作打断**不是失败 —— 不重试、也不报错。
 */
#ifndef ABBOT_AUDIO_RETRY_H
#define ABBOT_AUDIO_RETRY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 语音音频获取的结果分类。 */
typedef enum {
    AUDIO_FETCH_OK = 0,         /**< 下载并落盘成功 */
    AUDIO_FETCH_NET_FAIL = 1,   /**< 网络层失败（HTTP/超时/校验不过）→ 可重试 */
    AUDIO_FETCH_LOCAL_FAIL = 2, /**< 本地失败（TF 卡写入、参数非法）→ 不可重试 */
    AUDIO_FETCH_ABORTED = 3     /**< 被用户操作打断 → 不是失败，不重试也不报错 */
} audio_fetch_result_t;

/** 总尝试次数 = 首次 + 2 次重试（口径：「自动重试 1~2 次」）。 */
#define AUDIO_RETRY_MAX_ATTEMPTS 3

/** 第一次重试前的等待（毫秒）。 */
#define AUDIO_RETRY_DELAY_1_MS 1000u

/** 第二次重试前的等待（毫秒）。 */
#define AUDIO_RETRY_DELAY_2_MS 2000u

/**
 * 重试状态机（纯逻辑，可在 host 上单测）。
 *
 * 用法（网络任务）：
 *   audio_retry_start(&st, now_ms);      // 收到语音下载请求
 *   ...到点时（audio_retry_due）做一次尝试...
 *   if (!audio_retry_on_failure(&st, r, now_ms)) { 放弃 → 报错 }
 */
typedef struct {
    int attempts_done; /**< 已经试过几次 */
    uint32_t next_at_ms; /**< 下一次尝试的时刻（毫秒，任意基准） */
} audio_retry_state_t;

/** 开始一次语音下载（重置计数，第一次尝试立即到期）。 */
void audio_retry_start(audio_retry_state_t *st, uint32_t now_ms);

/** 到点了没有 —— 到点就做一次尝试。 */
bool audio_retry_due(const audio_retry_state_t *st, uint32_t now_ms);

/**
 * 记一次失败的结果，决定「还要不要再试」。
 *
 * @param st     状态机
 * @param result 本次尝试的结果
 * @param now_ms 当前时刻
 * @return true = 还要再试（已排好下一次的时间）；false = 放弃（上报失败）
 */
bool audio_retry_on_failure(audio_retry_state_t *st, audio_fetch_result_t result, uint32_t now_ms);

/**
 * 第 attempts_done 次失败后，下一次尝试之前等多久（毫秒）。
 *
 * attempts_done = 1 → 1000ms；= 2 → 2000ms；再往后不再重试，返回 0。
 */
uint32_t audio_retry_delay_ms(int attempts_done);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_AUDIO_RETRY_H */
