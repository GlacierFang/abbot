/**
 * af_state.h —— OV5640 自动对焦（AF）状态机（**纯 C**，不依赖 Arduino.h / LVGL）
 *
 * 为什么单独抽出来（L-3）：
 *   - HAL 里的 AF 是**阻塞式**的（触发 + 轮询到锁定），UI 拿不到中间态；
 *     F4-2 的对焦框要实时反映「对焦中 / 已合焦 / 超时」三态。
 *   - 状态机本身是**纯逻辑**（时间 + 寄存器值 → 状态），不碰 I2C、不碰驱动，
 *     所以可以抽成纯 C 模块，在主机侧直接跑单测（见 test/test_af_state.c）——
 *     真机行为不可验，但**状态迁移**可以逐条验。
 *   - HAL 只负责「读寄存器 / 写寄存器」，判定交给这里。
 *
 * 三条必须保住的语义（doc/02 §3.2，已验证的核心逻辑）：
 *   1. **1500ms 熔断** —— 到点判超时，不无限等；
 *   2. **0x3029 == 0x10 才算合焦**（AF 固件状态寄存器）；
 *   3. **超时照常抓拍不卡死** —— 超时只是状态，抓拍路径照走（见 hal_camera.cpp）。
 */
#ifndef ABBOT_AF_STATE_H
#define ABBOT_AF_STATE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ===================== 状态 ===================== */
typedef enum {
    AF_STATE_IDLE = 0,  /* 还没触发对焦 */
    AF_STATE_FOCUSING,  /* 对焦中 */
    AF_STATE_FOCUSED,   /* 已合焦 */
    AF_STATE_TIMEOUT,   /* 超时（熔断） */
} af_state_t;

/** AF 固件状态寄存器里表示「已合焦」的值（OV5640 0x3029 == 0x10）。 */
#define AF_REG_FOCUSED 0x10

/** 熔断时限（毫秒）—— doc/02 §3.2 定的 1500ms。 */
#define AF_TIMEOUT_MS 1500u

/* ===================== 状态机 ===================== */
typedef struct {
    af_state_t state;  /* 当前状态 */
    uint32_t start_ms; /* 本次对焦的起点（毫秒） */
} af_state_ctx_t;

/** 触发一次对焦：进入「对焦中」，记下起点。 */
void af_state_start(af_state_ctx_t *ctx, uint32_t now_ms);

/** 强制置状态（触发失败、总线拿不到这类异常路径用）。 */
void af_state_force(af_state_ctx_t *ctx, af_state_t st);

/**
 * 推进一步状态机。
 *
 * @param ctx        状态机上下文
 * @param now_ms     当前时间（毫秒）
 * @param reg_ok     状态寄存器是否读成功（false = 这次没读到，按「还没合焦」处理）
 * @param reg_val    状态寄存器值（reg_ok 为 true 时有效）
 * @param timeout_ms 熔断时限
 * @return 当前状态
 *
 * 迁移规则：
 *   - 非「对焦中」（空闲 / 已合焦 / 超时）→ **状态不再变**（终态不可逆）；
 *   - 对焦中且 `reg_val == AF_REG_FOCUSED` → 已合焦；
 *   - 对焦中且距起点 >= timeout_ms → 超时（**熔断优先于合焦**：到点就是超时）。
 */
af_state_t af_state_poll(af_state_ctx_t *ctx, uint32_t now_ms,
                         bool reg_ok, uint8_t reg_val, uint32_t timeout_ms);

/** 是否终态（已合焦 / 超时）—— 终态不再变化。 */
bool af_state_is_final(af_state_t st);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_AF_STATE_H */
