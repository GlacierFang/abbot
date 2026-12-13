/*
 * lv_conf.h —— **host 渲染器专用**的 LVGL 配置包装
 *
 * 为什么不直接用固件的 include/lv_conf.h:
 *   固件配置 LV_USE_LOG 0，且 LVGL 8 的 LV_ASSERT_HANDLER 默认 `while(1);`。
 *   host 上一次 malloc 失败会**静默死转**，看不到任何报错。
 *   这里包一层固件配置，只放开日志并让断言可诊断地退出。
 *
 * 不变式（必须守住）:
 *   **所有影响像素的配置全部来自固件的 include/lv_conf.h，这里一个都不改。**
 *   改的只有三项：LV_USE_LOG / LV_LOG_LEVEL / LV_LOG_PRINTF / LV_ASSERT_HANDLER，
 *   它们不参与任何渲染计算，只影响"能不能看见错误"。
 *   → host 出图与真机出图仍逐像素一致。
 */
#ifndef ABBOT_HOST_LV_CONF_H
#define ABBOT_HOST_LV_CONF_H

/* 固件的唯一配置来源（像素级设置全在这里） */
#include "../../../include/lv_conf.h"

/* --- 以下只影响可诊断性，不影响任何渲染结果 --- */

#undef LV_USE_LOG
#define LV_USE_LOG 1

#undef LV_LOG_LEVEL
#define LV_LOG_LEVEL LV_LOG_LEVEL_WARN

#undef LV_LOG_PRINTF
#define LV_LOG_PRINTF 1

#undef LV_ASSERT_HANDLER_INCLUDE
#define LV_ASSERT_HANDLER_INCLUDE "lv_host_assert.h"

#undef LV_ASSERT_HANDLER
#define LV_ASSERT_HANDLER lv_host_assert_fail(__FILE__, __LINE__);

/* --- 分配器改回 stdlib：host 没有 PSRAM 这一层硬件 ---
 *
 * 固件配置把 LV_MEM_CUSTOM_ALLOC 指向 lv_psram_malloc()（真机上优先落
 * OPI PSRAM，避免内部 RAM 碎片化）。host 渲染器里没有 esp_heap_caps，
 * 也���有 "必须给 DMA 留内部 RAM" 这个问题，所以直接用 stdlib。
 *
 * 这不影响渲染结果的逐像素一致性：分配器只决定内存从哪来，不参与任何绘制计算。
 * lv_psram_alloc.c 也**不在** host 源文件清单里（只在真机构建编入）。
 */
#undef LV_MEM_CUSTOM_INCLUDE
#undef LV_MEM_CUSTOM_ALLOC
#undef LV_MEM_CUSTOM_FREE
#undef LV_MEM_CUSTOM_REALLOC
#define LV_MEM_CUSTOM_INCLUDE <stdlib.h>
#define LV_MEM_CUSTOM_ALLOC   malloc
#define LV_MEM_CUSTOM_FREE    free
#define LV_MEM_CUSTOM_REALLOC realloc

#endif /* ABBOT_HOST_LV_CONF_H */
