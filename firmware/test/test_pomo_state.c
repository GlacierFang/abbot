/*
 * test_pomo_state.c —— 番茄钟时长规则的单测（产品口径 2026-12-08）
 *
 * 这些规则是**产品定的**，必须有测试守着：
 *   - 正在跑 / 已暂停时**不许改时长**（产品原话：「正在跑的时候不要修改时间」）；
 *   - 时长范围 5~60 分钟（产品定：最多 60）；
 *   - 选完时长要先「准备开始」，再短按「开始」才跑。
 *
 * 跑法（从 firmware/ 目录）：
 *     gcc -std=c11 -Wall -Wextra -Werror -I include  *         test/test_pomo_state.c src/ui/pomo_state.c -o /tmp/test_pomo_state  *         && /tmp/test_pomo_state
 */

#include <stdio.h>
#include <stdbool.h>

#include "pomo_state.h"

static int g_checks = 0;
static int g_failures = 0;

static void check(const char *name, bool ok)
{
    g_checks++;
    if (ok) {
        printf("  PASS  %s\n", name);
    } else {
        printf("  FAIL  %s\n", name);
        g_failures++;
    }
}

int main(void)
{
    printf("=== 番茄钟时长规则单测 ===\n");

    /* ---- 1) 时长锁定：跑着 / 暂停中锁，其它不锁 ---- */
    printf("[1] 时长锁定\n");
    check("刚进页面不锁", !pomo_st_duration_locked(POMO_ST_IDLE));
    check("选好时长待开始不锁", !pomo_st_duration_locked(POMO_ST_READY));
    check("**跑着锁**", pomo_st_duration_locked(POMO_ST_RUNNING));
    check("**暂停中也锁**", pomo_st_duration_locked(POMO_ST_PAUSED));
    check("完成了不锁", !pomo_st_duration_locked(POMO_ST_DONE));

    check("IDLE 可以改时长", pomo_st_can_set_duration(POMO_ST_IDLE));
    check("READY 可以改时长", pomo_st_can_set_duration(POMO_ST_READY));
    check("**RUNNING 不能改时长**", !pomo_st_can_set_duration(POMO_ST_RUNNING));
    check("**PAUSED 不能改时长**", !pomo_st_can_set_duration(POMO_ST_PAUSED));
    check("DONE 可以改时长", pomo_st_can_set_duration(POMO_ST_DONE));

    /* ---- 2) 时长范围：5~60（产品定：最多 60）---- */
    printf("[2] 时长范围\n");
    check("0 -> 5", pomo_st_clamp_minutes(0) == 5);
    check("-10 -> 5", pomo_st_clamp_minutes(-10) == 5);
    check("4 -> 5", pomo_st_clamp_minutes(4) == 5);
    check("5 -> 5", pomo_st_clamp_minutes(5) == 5);
    check("25 -> 25", pomo_st_clamp_minutes(25) == 25);
    check("33 -> 33（自定义值原样保留）", pomo_st_clamp_minutes(33) == 33);
    check("60 -> 60", pomo_st_clamp_minutes(60) == 60);
    check("61 -> 60", pomo_st_clamp_minutes(61) == 60);
    check("999 -> 60", pomo_st_clamp_minutes(999) == 60);

    /* ---- 3) 短按「开始」的状态流转 ---- */
    printf("[3] 短按开始\n");
    check("IDLE 点开始不动（还没选时长）",
          pomo_st_after_start(POMO_ST_IDLE) == POMO_ST_IDLE);
    check("READY 点开始 -> RUNNING",
          pomo_st_after_start(POMO_ST_READY) == POMO_ST_RUNNING);
    check("RUNNING 点开始 -> PAUSED",
          pomo_st_after_start(POMO_ST_RUNNING) == POMO_ST_PAUSED);
    check("PAUSED 点开始 -> RUNNING",
          pomo_st_after_start(POMO_ST_PAUSED) == POMO_ST_RUNNING);
    check("DONE 点开始 -> RUNNING（重开一轮）",
          pomo_st_after_start(POMO_ST_DONE) == POMO_ST_RUNNING);

    /* ---- 4) 选预设时长后的状态 ---- */
    printf("[4] 选预设时长\n");
    check("IDLE 选预设 -> READY",
          pomo_st_after_pick_preset(POMO_ST_IDLE) == POMO_ST_READY);
    check("READY 选预设 -> READY",
          pomo_st_after_pick_preset(POMO_ST_READY) == POMO_ST_READY);
    check("**RUNNING 选预设 -> 不变（锁）**",
          pomo_st_after_pick_preset(POMO_ST_RUNNING) == POMO_ST_RUNNING);
    check("**PAUSED 选预设 -> 不变（锁）**",
          pomo_st_after_pick_preset(POMO_ST_PAUSED) == POMO_ST_PAUSED);

    /* ---- 5) 默认时长 25（产品定：不记忆，进页面就是 25）---- */
    printf("[5] 默认时长\n");
    check("默认 25 分钟", POMO_DEFAULT_MINUTES == 25);

    printf("\n=== %d/%d 通过 ===\n", g_checks - g_failures, g_checks);
    if (g_failures > 0) {
        printf("FAILED\n");
        return 1;
    }
    printf("ALL PASS\n");
    return 0;
}
