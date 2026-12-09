/**
 * test_af_state.c —— AF 状态机的**主机侧**单元测试（纯 C）
 *
 * 覆盖 L-3 的三条红线（doc/02 §3.2）：
 *   1. 1500ms 熔断（到点判超时，不无限等）；
 *   2. 0x3029 == 0x10 才算合焦；
 *   3. 超时是**状态**而不是卡死 —— 状态机本身永远返回，不会挂住。
 *
 * 真机行为不可验（无串口设备），但**状态迁移**可以逐条验。
 *
 * 编译（在 firmware/ 目录下）：
 *   gcc -Wall -Wextra -Werror -I include -I src test/test_af_state.c src/hal/af_state.c -o /tmp/test_af_state
 */

#include <stdio.h>
#include <string.h>

#include "af_state.h"

static int g_checks = 0;
static int g_fail = 0;

#define CHECK(cond, ...)                                                      \
    do {                                                                      \
        g_checks++;                                                           \
        if (!(cond)) {                                                        \
            g_fail++;                                                         \
            printf("FAIL %s:%d ", __FILE__, __LINE__);                       \
            printf(__VA_ARGS__);                                              \
            printf("\n");                                                     \
        }                                                                     \
    } while (0)

/* ---------- 基本迁移 ---------- */
static void test_basic(void)
{
    af_state_ctx_t ctx;
    memset(&ctx, 0, sizeof ctx);
    CHECK(ctx.state == AF_STATE_IDLE, "初始应是空闲");

    af_state_start(&ctx, 1000);
    CHECK(ctx.state == AF_STATE_FOCUSING, "触发后应是对焦中");

    /* 还没合焦 → 保持对焦中 */
    af_state_t st = af_state_poll(&ctx, 1100, true, 0x00, AF_TIMEOUT_MS);
    CHECK(st == AF_STATE_FOCUSING, "没锁定时应是对焦中，实际 %d", (int)st);

    /* 读到 0x10 → 合焦 */
    st = af_state_poll(&ctx, 1200, true, AF_REG_FOCUSED, AF_TIMEOUT_MS);
    CHECK(st == AF_STATE_FOCUSED, "读到 0x10 应判合焦，实际 %d", (int)st);
    CHECK(af_state_is_final(st), "合焦应是终态");

    /* 终态不可逆：再读什么都还是合焦 */
    st = af_state_poll(&ctx, 9999, true, 0x00, AF_TIMEOUT_MS);
    CHECK(st == AF_STATE_FOCUSED, "合焦后不该变回去，实际 %d", (int)st);
}

/* ---------- 熔断 ---------- */
static void test_timeout(void)
{
    af_state_ctx_t ctx;
    memset(&ctx, 0, sizeof ctx);
    af_state_start(&ctx, 0);

    /* 还没到点 → 还是对焦中 */
    af_state_t st = af_state_poll(&ctx, AF_TIMEOUT_MS - 1, true, 0x00, AF_TIMEOUT_MS);
    CHECK(st == AF_STATE_FOCUSING, "到点前应是对焦中，实际 %d", (int)st);

    /* 到点 → 超时 */
    st = af_state_poll(&ctx, AF_TIMEOUT_MS, true, 0x00, AF_TIMEOUT_MS);
    CHECK(st == AF_STATE_TIMEOUT, "到点应判超时，实际 %d", (int)st);
    CHECK(af_state_is_final(st), "超时应是终态");

    /* 超时后即使读到 0x10 也不翻案（熔断优先） */
    st = af_state_poll(&ctx, AF_TIMEOUT_MS + 10, true, AF_REG_FOCUSED, AF_TIMEOUT_MS);
    CHECK(st == AF_STATE_TIMEOUT, "超时后不该翻成合焦，实际 %d", (int)st);
}

/* ---------- 熔断优先于「最后一毫秒的锁定」 ---------- */
static void test_timeout_wins(void)
{
    af_state_ctx_t ctx;
    memset(&ctx, 0, sizeof ctx);
    af_state_start(&ctx, 100);
    /* 正好到点，且这一轮读到了 0x10 —— 仍按超时算（1500ms 是硬红线） */
    af_state_t st = af_state_poll(&ctx, 100 + AF_TIMEOUT_MS, true, AF_REG_FOCUSED, AF_TIMEOUT_MS);
    CHECK(st == AF_STATE_TIMEOUT, "到点时应判超时，实际 %d", (int)st);
}

/* ---------- 读寄存器失败 ---------- */
static void test_reg_fail(void)
{
    af_state_ctx_t ctx;
    memset(&ctx, 0, sizeof ctx);
    af_state_start(&ctx, 0);
    /* 读失败（总线被占）→ 按「还没合焦」处理，不崩、不误判 */
    af_state_t st = af_state_poll(&ctx, 100, false, 0xFF, AF_TIMEOUT_MS);
    CHECK(st == AF_STATE_FOCUSING, "读失败应保持对焦中，实际 %d", (int)st);
    /* 读失败但到点 → 照样超时（不能因为读不到就永远等） */
    st = af_state_poll(&ctx, AF_TIMEOUT_MS, false, 0xFF, AF_TIMEOUT_MS);
    CHECK(st == AF_STATE_TIMEOUT, "读失败到点应判超时，实际 %d", (int)st);
}

/* ---------- 空闲态不动 ---------- */
static void test_idle(void)
{
    af_state_ctx_t ctx;
    memset(&ctx, 0, sizeof ctx);
    af_state_t st = af_state_poll(&ctx, 9999, true, AF_REG_FOCUSED, AF_TIMEOUT_MS);
    CHECK(st == AF_STATE_IDLE, "没触发过就不该变化，实际 %d", (int)st);
}

/* ---------- uint32 回绕 ---------- */
static void test_wrap(void)
{
    af_state_ctx_t ctx;
    memset(&ctx, 0, sizeof ctx);
    /* 起点在 uint32 回绕点附近 */
    af_state_start(&ctx, 0xFFFFFF00u);
    /* 回绕后 512ms：经过时间 = 512ms（不是负数）→ 不该误判超时 */
    af_state_t st = af_state_poll(&ctx, 0x00000100u, true, 0x00, AF_TIMEOUT_MS);
    CHECK(st == AF_STATE_FOCUSING, "回绕后不该误判超时，实际 %d", (int)st);
    /* 回绕后再过 1500ms → 超时 */
    st = af_state_poll(&ctx, 0x00000100u + AF_TIMEOUT_MS, true, 0x00, AF_TIMEOUT_MS);
    CHECK(st == AF_STATE_TIMEOUT, "回绕后到点应判超时，实际 %d", (int)st);
}

/* ---------- NULL 保护 ---------- */
static void test_null(void)
{
    af_state_start(NULL, 0);                       /* 不该崩 */
    af_state_t st = af_state_poll(NULL, 0, true, AF_REG_FOCUSED, AF_TIMEOUT_MS);
    CHECK(st == AF_STATE_IDLE, "NULL 上下文应回空闲，实际 %d", (int)st);
}

int main(void)
{
    test_basic();
    test_timeout();
    test_timeout_wins();
    test_reg_fail();
    test_idle();
    test_wrap();
    test_null();

    printf("af_state host tests: %d checks, %d failures\n", g_checks, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
