/*
 * lv_host_assert.h —— host 侧 LVGL 断言失败的处理
 *
 * LVGL 8 的 LV_ASSERT_HANDLER 默认是 `while(1);`（死转）。
 * 固件 lv_conf.h 里 LV_USE_LOG 0 → 断言消息也不打印。
 * 两者叠加 = host 上一个分配失败会**静默死转**，什么都看不到。
 *
 * 这里提供可诊断的退出：打印 file:line 后 abort()。
 */
#ifndef ABBOT_HOST_LV_ASSERT_H
#define ABBOT_HOST_LV_ASSERT_H

#include <stdio.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

void lv_host_assert_fail(const char *file, int line);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_HOST_LV_ASSERT_H */
