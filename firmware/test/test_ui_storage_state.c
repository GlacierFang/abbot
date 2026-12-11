/**
 * test_ui_storage_state.c —— 存储卡破坏性操作状态机的主机侧单测
 *
 * 为什么单独测：
 *   格式化 / 清空整卡是**不可逆**操作（整卡重写，用户的电子书和学科包全没）。
 *   状态转换规则必须能在主机上被逐条验证，不能只靠真机手点。
 *
 * 覆盖的不变式：
 *   1. 初始是 IDLE；
 *   2. RUNNING 时不能重复 begin（并发操作会被挡住）；
 *   3. finish(ok) -> DONE，带耗时；
 *   4. finish(err) -> FAILED，带错误码；
 *   5. RUNNING 时 clear 无效（正在做的操作不能被清掉）；
 *   6. DONE/FAILED 可 clear 回 IDLE；
 *   7. reset 回到 IDLE。
 *
 * 用法：
 *   gcc -Wall -Wextra -Werror -I include -I src \
 *       test/test_ui_storage_state.c src/ui/ui_storage_state.c \
 *       -o /tmp/test_ui_storage_state
 */
#include <stdio.h>

#include "ui_storage_state.h"

static int g_fail = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);      \
            g_fail++;                                                   \
        }                                                               \
    } while (0)

int main(void)
{
    /* 初始状态 */
    ui_storage_state_reset();
    CHECK(ui_storage_state_get() == UI_STORAGE_OP_IDLE);
    CHECK(ui_storage_state_result() == 0);
    CHECK(ui_storage_state_elapsed_ms() == 0);

    /* 不变式 2：RUNNING 时重复 begin 被拒（并发操作挡住） */
    CHECK(ui_storage_state_begin(1000) == true);
    CHECK(ui_storage_state_get() == UI_STORAGE_OP_RUNNING);
    CHECK(ui_storage_state_begin(1500) == false);
    CHECK(ui_storage_state_get() == UI_STORAGE_OP_RUNNING);

    /* 不变式 5：RUNNING 时 clear 无效 */
    ui_storage_state_clear();
    CHECK(ui_storage_state_get() == UI_STORAGE_OP_RUNNING);

    /* 不变式 3：成功结束 -> DONE，带耗时 */
    ui_storage_state_finish(true, 0, 3500);
    CHECK(ui_storage_state_get() == UI_STORAGE_OP_DONE);
    CHECK(ui_storage_state_result() == 0);
    CHECK(ui_storage_state_elapsed_ms() == 2500);

    /* 不变式 6：DONE 可 clear */
    ui_storage_state_clear();
    CHECK(ui_storage_state_get() == UI_STORAGE_OP_IDLE);
    CHECK(ui_storage_state_result() == 0);

    /* 不变式 4：失败结束 -> FAILED，带错误码 */
    CHECK(ui_storage_state_begin(100) == true);
    ui_storage_state_finish(false, -3, 700);
    CHECK(ui_storage_state_get() == UI_STORAGE_OP_FAILED);
    CHECK(ui_storage_state_result() == -3);
    CHECK(ui_storage_state_elapsed_ms() == 600);

    /* 不变式 7：reset 回到 IDLE */
    ui_storage_state_reset();
    CHECK(ui_storage_state_get() == UI_STORAGE_OP_IDLE);
    CHECK(ui_storage_state_result() == 0);
    CHECK(ui_storage_state_elapsed_ms() == 0);

    if (g_fail == 0) {
        printf("ui_storage_state tests: all passed\n");
        return 0;
    }
    printf("ui_storage_state tests: %d failures\n", g_fail);
    return 1;
}
