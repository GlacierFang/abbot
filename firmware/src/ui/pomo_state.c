/*
 * pomo_state.c —— 番茄钟的纯状态逻辑（不依赖 LVGL / Arduino）
 *
 * 见 include/pomo_state.h 的说明：这些是产品口径（2026-12-08），
 * 必须有测试守着 —— 页面代码在 ui_pages.cpp 里，主机侧编不动。
 */

#include "pomo_state.h"

bool pomo_st_duration_locked(pomo_st_t st)
{
    /* 产品原话：「正在跑的时候不要修改时间」—— 跑着与暂停中都锁。 */
    return (st == POMO_ST_RUNNING || st == POMO_ST_PAUSED);
}

int pomo_st_clamp_minutes(int minutes)
{
    if (minutes < POMO_MIN_MINUTES) {
        return POMO_MIN_MINUTES;
    }
    if (minutes > POMO_MAX_MINUTES) {
        return POMO_MAX_MINUTES;
    }
    return minutes;
}

bool pomo_st_can_set_duration(pomo_st_t st)
{
    return !pomo_st_duration_locked(st);
}

pomo_st_t pomo_st_after_start(pomo_st_t st)
{
    switch (st) {
    case POMO_ST_IDLE:
        /* 还没选时长 —— 点「开始」不开始（避免用户莫名跑起来）。 */
        return POMO_ST_IDLE;
    case POMO_ST_READY:
        return POMO_ST_RUNNING;
    case POMO_ST_RUNNING:
        return POMO_ST_PAUSED;
    case POMO_ST_PAUSED:
        return POMO_ST_RUNNING;
    case POMO_ST_DONE:
        /* 完成后再按 = 重新开始一轮。 */
        return POMO_ST_RUNNING;
    default:
        return st;
    }
}

pomo_st_t pomo_st_after_pick_preset(pomo_st_t st)
{
    /* 跑着 / 暂停中 —— 状态不变（时长锁着）。 */
    if (pomo_st_duration_locked(st)) {
        return st;
    }
    return POMO_ST_READY;
}
