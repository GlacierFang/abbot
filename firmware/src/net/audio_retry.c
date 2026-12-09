/**
 * audio_retry.c —— 语音音频下载的重试策略（F4-5，纯逻辑）
 *
 * 纯 C、无硬件依赖 —— 可以在 host 上单测（test/test_audio_retry.c）。
 * CI 的主机侧向量测试段会编它。
 */
#include "audio_retry.h"

#include <stddef.h>

void audio_retry_start(audio_retry_state_t *st, uint32_t now_ms)
{
    if (st == NULL) {
        return;
    }
    st->attempts_done = 0;
    /* 第一次尝试立即到期（不等） */
    st->next_at_ms = now_ms;
}

bool audio_retry_due(const audio_retry_state_t *st, uint32_t now_ms)
{
    if (st == NULL) {
        return false;
    }
    /* 用有符号差值比较，避免 millis() 回绕时比较错 */
    return (int32_t)(now_ms - st->next_at_ms) >= 0;
}

bool audio_retry_on_failure(audio_retry_state_t *st, audio_fetch_result_t result, uint32_t now_ms)
{
    if (st == NULL) {
        return false;
    }
    st->attempts_done++;

    /*
     * 只有网络层失败才值得重试：
     *   本地失败（TF 卡写不进、参数非法）→ 重试只是白等；
     *   被用户操作打断 → 那不是失败（用户已经转去做别的事了）。
     */
    if (result != AUDIO_FETCH_NET_FAIL) {
        return false;
    }
    if (st->attempts_done >= AUDIO_RETRY_MAX_ATTEMPTS) {
        return false;
    }
    /* 还有额度 → 短间隔后再试一次 */
    st->next_at_ms = now_ms + audio_retry_delay_ms(st->attempts_done);
    return true;
}

uint32_t audio_retry_delay_ms(int attempts_done)
{
    if (attempts_done <= 1) {
        return AUDIO_RETRY_DELAY_1_MS;
    }
    if (attempts_done == 2) {
        return AUDIO_RETRY_DELAY_2_MS;
    }
    return 0u;
}
