/**
 * ui_storage_state.c —— 存储卡破坏性操作的异步状态（纯 C，主机侧可单测）
 *
 * 契约见 include/ui_storage_state.h。
 *
 * 为什么状态放这里而不是 UI 页面里：
 *   执行方是**存储任务**（Core 0），观察方是**UI 页面**（Core 1），
 *   跨核共享的必须是这个独立的小模块，不能把状态挂在某个 lv_obj 上。
 */
#include "ui_storage_state.h"

static volatile ui_storage_op_state_t s_state = UI_STORAGE_OP_IDLE;
static volatile int32_t s_result = 0;
static volatile uint32_t s_elapsed_ms = 0;
static volatile uint32_t s_start_ms = 0;

ui_storage_op_state_t ui_storage_state_get(void)
{
    return s_state;
}

int32_t ui_storage_state_result(void)
{
    return s_result;
}

uint32_t ui_storage_state_elapsed_ms(void)
{
    return s_elapsed_ms;
}

bool ui_storage_state_begin(uint32_t now_ms)
{
    if (s_state == UI_STORAGE_OP_RUNNING) {
        return false;
    }
    s_start_ms = now_ms;
    s_result = 0;
    s_elapsed_ms = 0;
    s_state = UI_STORAGE_OP_RUNNING;
    return true;
}

void ui_storage_state_finish(bool ok, int32_t result, uint32_t now_ms)
{
    s_result = result;
    s_elapsed_ms = (uint32_t)(now_ms - s_start_ms);
    s_state = ok ? UI_STORAGE_OP_DONE : UI_STORAGE_OP_FAILED;
}

void ui_storage_state_clear(void)
{
    if (s_state == UI_STORAGE_OP_RUNNING) {
        return;
    }
    s_result = 0;
    s_elapsed_ms = 0;
    s_state = UI_STORAGE_OP_IDLE;
}

void ui_storage_state_reset(void)
{
    s_result = 0;
    s_elapsed_ms = 0;
    s_start_ms = 0;
    s_state = UI_STORAGE_OP_IDLE;
}

void ui_storage_state_abort(void)
{
    /* 提交失败回滚：**无条件**回到 IDLE（不管当前是不是 RUNNING）。
     * clear() 在 RUNNING 时会直接返回 —— 用它回滚不了「投递失败」这条路，
     * 状态会永远卡在 RUNNING，存储页从此拒绝一切破坏性操作（只能重启设备）。 */
    s_result = 0;
    s_elapsed_ms = 0;
    s_start_ms = 0;
    s_state = UI_STORAGE_OP_IDLE;
}
