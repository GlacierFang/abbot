/**
 * ui_storage_state.h —— 存储卡破坏性操作（格式化 / 清空 / 恢复出厂）的**异步状态**
 *
 * 为什么要有这个：
 *   这三个操作都要**长时间卡住 TF 卡**（格式化 32GB 卡要写几百 MB FAT 表，
 *   1-bit 模式下几十秒到几分钟）。而 UI 数据层的存储请求超时只有 1500ms
 *   （UI_DATA_TIMEOUT_MS），同步等必然超时 —— 而且**超时后信号量被泄漏**
 *   （见 ui_data_call 的注释：宁可泄漏也不能踩内存）。
 *
 *   所以改成：UI **投递不等待** → 存储任务执行 → 执行方写状态 → UI 轮询状态。
 *   状态是几个 volatile int，UI 直接读内存，不经过队列（队列在操作期间被占着）。
 *
 * 状态流转：
 *   IDLE --begin--> RUNNING --finish(ok)--> DONE
 *                              --finish(err)--> FAILED
 *   DONE / FAILED --clear--> IDLE
 *
 * 纯 C，不含 Arduino / LVGL —— 主机侧可单测。
 */
#ifndef UI_STORAGE_STATE_H
#define UI_STORAGE_STATE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UI_STORAGE_OP_IDLE = 0,   /* 空闲，没在跑操作 */
    UI_STORAGE_OP_RUNNING,    /* 正在跑（格式化 / 清空中） */
    UI_STORAGE_OP_DONE,       /* 上一次操作成功 */
    UI_STORAGE_OP_FAILED      /* 上一次操作失败 */
} ui_storage_op_state_t;

/** 当前状态。 */
ui_storage_op_state_t ui_storage_state_get(void);
/** 上一次操作的错误码（HAL_OK 表示成功）。 */
int32_t ui_storage_state_result(void);
/** 上一次操作耗时（毫秒）。 */
uint32_t ui_storage_state_elapsed_ms(void);

/**
 * 标记操作开始。已在跑则返回 false（不重复发起）。
 * 返回 true 表示本次调用抢到了执行权。
 */
bool ui_storage_state_begin(uint32_t now_ms);
/** 标记操作结束（写结果与耗时）。 */
void ui_storage_state_finish(bool ok, int32_t result, uint32_t now_ms);
/** 清除 DONE/FAILED 状态，回到 IDLE。RUNNING 时不清。 */
void ui_storage_state_clear(void);

/**
 * 强制回到 IDLE（**提交失败**的回滚用）。
 *
 * 为什么不能直接用 clear()：clear() 在 RUNNING 时**什么都不做**（那是给
 * 「操作进行中，别乱动状态」用的）。而提交失败时状态已经被 begin() 置成
 * RUNNING 了 —— 用 clear() 回滚不了 → 状态永远卡在 RUNNING →
 * 存储页一直显示「处理中，请勿拔卡」，且**所有**破坏性操作被永久拒绝
 * （只能重启设备）。
 */
void ui_storage_state_abort(void);
/** 复位到 IDLE（掉电恢复 / 测试用）。 */
void ui_storage_state_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* UI_STORAGE_STATE_H */
