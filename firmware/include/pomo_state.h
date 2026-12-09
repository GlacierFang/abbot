/*
 * pomo_state.h —— 番茄钟的**纯状态逻辑**（不依赖 LVGL / Arduino）
 *
 * 为什么抽出来：番茄钟页的时长规则是**产品口径**（2026-12-08 定的）：
 *   - 正在跑 / 已暂停时**不许改时长**；
 *   - 时长**不记忆**（纯内存，不落盘）。
 * 这些规则必须有测试守着 —— 页面代码在 ui_pages.cpp 里，依赖 LVGL，
 * 主机侧编不动，所以规则本身放在这里，纯 C 可单测。
 *
 * 契约来源：abbot/docs/abbot-硬件接线补齐-模块拆分.md（F8-2 番茄钟页）。
 */
#ifndef ABBOT_POMO_STATE_H
#define ABBOT_POMO_STATE_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 番茄钟状态（与 ui_pages.cpp 的 pomo_state_t 对齐）。 */
typedef enum {
    POMO_ST_IDLE = 0,   /* 刚进页面 —— 还没选时长 */
    POMO_ST_READY,      /* 时长选好了，等用户短按开始 */
    POMO_ST_RUNNING,
    POMO_ST_PAUSED,
    POMO_ST_DONE
} pomo_st_t;

/** 时长的合法范围（分钟）—— 产品定：最多 60。 */
#define POMO_MIN_MINUTES 5
#define POMO_MAX_MINUTES 60
#define POMO_DEFAULT_MINUTES 25

/**
 * 时长是否被锁定 —— 跑着 / 暂停中不许改。
 *
 * 产品原话（2026-12-08）：「正在跑的时候不要修改时间」。
 * 改时长意味着重新计时，学生会以为刚才那段专注白费了。
 */
bool pomo_st_duration_locked(pomo_st_t st);

/**
 * 钳到合法范围 —— 越界（小于 5 或大于 60）一律夹回边界。
 */
int pomo_st_clamp_minutes(int minutes);

/**
 * 选一个时长 —— 返回是否**真的**改了。
 *
 * 跑着 / 暂停中 → 返回 false（锁定，不改）；
 * 其它状态 → 返回 true。
 */
bool pomo_st_can_set_duration(pomo_st_t st);

/**
 * 短按「开始」后的新状态。
 *
 * IDLE → 还没选时长，点了也不开始（保持 IDLE）；
 * READY → RUNNING（开始跑）；
 * RUNNING → PAUSED；PAUSED → RUNNING；
 * DONE → RUNNING（重新开始一轮）。
 */
pomo_st_t pomo_st_after_start(pomo_st_t st);

/**
 * 短按（列表页）后的新状态 —— 选中一个预设时长。
 *
 * 跑着 / 暂停中 → 状态不变（锁定）；
 * 其它 → READY（选好了，等用户短按开始）。
 */
pomo_st_t pomo_st_after_pick_preset(pomo_st_t st);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_POMO_STATE_H */
