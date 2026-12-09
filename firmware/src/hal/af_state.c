/**
 * af_state.c —— OV5640 AF 状态机实现（**纯 C**，不依赖 Arduino.h / LVGL）
 *
 * 契约: include/af_state.h（L-3）。
 *
 * 这里只做判定，不碰硬件：HAL 读寄存器 → 调 af_state_poll() → 得到状态。
 */
#include "af_state.h"

#include <string.h>

void af_state_start(af_state_ctx_t *ctx, uint32_t now_ms)
{
    if (ctx == NULL) {
        return;
    }
    ctx->state = AF_STATE_FOCUSING;
    ctx->start_ms = now_ms;
}

void af_state_force(af_state_ctx_t *ctx, af_state_t st)
{
    if (ctx == NULL) {
        return;
    }
    ctx->state = st;
}

bool af_state_is_final(af_state_t st)
{
    return (st == AF_STATE_FOCUSED || st == AF_STATE_TIMEOUT);
}

af_state_t af_state_poll(af_state_ctx_t *ctx, uint32_t now_ms,
                         bool reg_ok, uint8_t reg_val, uint32_t timeout_ms)
{
    if (ctx == NULL) {
        return AF_STATE_IDLE;
    }
    /* 只有「对焦中」会变化；空闲与终态都原样返回（终态不可逆）。 */
    if (ctx->state != AF_STATE_FOCUSING) {
        return ctx->state;
    }
    /* 熔断优先：到点就是超时（哪怕这一轮刚好读到锁定，也按超时算 ——
       1500ms 是硬红线，不给「最后一毫秒」留例外）。 */
    if ((uint32_t)(now_ms - ctx->start_ms) >= timeout_ms) {
        ctx->state = AF_STATE_TIMEOUT;
        return ctx->state;
    }
    if (reg_ok && reg_val == AF_REG_FOCUSED) {
        ctx->state = AF_STATE_FOCUSED;
    }
    return ctx->state;
}
