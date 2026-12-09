/**
 * test_audio_retry.c —— 语音下载重试策略的主机侧单测（F4-5）
 *
 * 覆盖 audio_retry.c 的全部判定：
 *   - 只有网络层失败才重试；本地失败与用户打断都不重试；
 *   - 尝试次数上限 = 首次 + 2 次重试；
 *   - 重试间隔 1s / 2s；
 *   - 到期判定（含 millis() 回绕）。
 *
 * 纯 C、无硬件依赖 —— 这套判定不需要真机就能验。
 */
#include <stdio.h>
#include <stdlib.h>

#include "audio_retry.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                               \
    do {                                                          \
        g_checks++;                                               \
        if (!(cond)) {                                            \
            g_failures++;                                         \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                         \
    } while (0)

int main(void)
{
    /* ---- 间隔表 ---- */
    CHECK(audio_retry_delay_ms(1) == AUDIO_RETRY_DELAY_1_MS);
    CHECK(audio_retry_delay_ms(2) == AUDIO_RETRY_DELAY_2_MS);
    CHECK(audio_retry_delay_ms(3) == 0u);
    CHECK(AUDIO_RETRY_DELAY_1_MS == 1000u);
    CHECK(AUDIO_RETRY_DELAY_2_MS == 2000u);

    /* ---- 起始状态：第一次立即到期 ---- */
    audio_retry_state_t st;
    audio_retry_start(&st, 1000u);
    CHECK(st.attempts_done == 0);
    CHECK(audio_retry_due(&st, 1000u));
    CHECK(audio_retry_due(&st, 1500u));

    /* ---- 还没到期 ---- */
    audio_retry_start(&st, 1000u);
    st.next_at_ms = 2000u;
    CHECK(!audio_retry_due(&st, 1000u));
    CHECK(audio_retry_due(&st, 2000u));
    /*
     * millis() 回绕：next_at 设在回绕点之前（0xFFFFFF00），
     * now 已经绕回小值（0x10）—— 无符号相减的差值仍为正 → 已到期。
     * （用有符号差值比较就是为了这个：直接比大小会判错）
     */
    st.next_at_ms = 0xFFFFFF00u;
    CHECK(audio_retry_due(&st, 0x10u));

    /* ---- 网络失败：重试 1 次 → 再失败 → 重试 2 次 → 再失败 → 放弃 ---- */
    audio_retry_start(&st, 0u);
    CHECK(audio_retry_on_failure(&st, AUDIO_FETCH_NET_FAIL, 0u) == true);
    CHECK(st.attempts_done == 1);
    CHECK(st.next_at_ms == 0u + AUDIO_RETRY_DELAY_1_MS);

    CHECK(audio_retry_on_failure(&st, AUDIO_FETCH_NET_FAIL, 1000u) == true);
    CHECK(st.attempts_done == 2);
    CHECK(st.next_at_ms == 1000u + AUDIO_RETRY_DELAY_2_MS);

    /* 第三次失败 → 额度用尽 → 放弃（上报失败） */
    CHECK(audio_retry_on_failure(&st, AUDIO_FETCH_NET_FAIL, 3000u) == false);
    CHECK(st.attempts_done == 3);

    /* ---- 本地失败：一次都不重试 ---- */
    audio_retry_start(&st, 0u);
    CHECK(audio_retry_on_failure(&st, AUDIO_FETCH_LOCAL_FAIL, 0u) == false);
    CHECK(st.attempts_done == 1);

    /* ---- 被用户操作打断：不是失败 → 不重试 ---- */
    audio_retry_start(&st, 0u);
    CHECK(audio_retry_on_failure(&st, AUDIO_FETCH_ABORTED, 0u) == false);
    CHECK(st.attempts_done == 1);

    /* ---- 上限口径：总尝试 3 次 = 首次 + 2 次重试 ---- */
    CHECK(AUDIO_RETRY_MAX_ATTEMPTS == 3);

    /* ---- 空指针不许崩 ---- */
    CHECK(audio_retry_due(NULL, 0u) == false);
    audio_retry_start(NULL, 0u);
    CHECK(audio_retry_on_failure(NULL, AUDIO_FETCH_NET_FAIL, 0u) == false);

    if (g_failures == 0) {
        printf("test_audio_retry: ALL PASS (%d checks)\n", g_checks);
        return 0;
    }
    printf("test_audio_retry: %d FAILURES / %d checks\n", g_failures, g_checks);
    return 1;
}
