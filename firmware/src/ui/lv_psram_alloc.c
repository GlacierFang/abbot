/**
 * lv_psram_alloc.c —— LVGL 专用分配器实现（见 include/lv_psram_alloc.h）
 *
 * 三件事：
 *   1. 优先 PSRAM —— 把内部 RAM 留给 WiFi/LWIP/FatFs/SDMMC DMA。
 *   2. 失败回退内部 RAM —— PSRAM 碎片化时 LVGL 也不能直接崩，宁可牺牲内部 RAM。
 *   3. realloc 处理跨区迁移 —— 原块在 PSRAM、新区块只能在内部 RAM 时要拷过去。
 *
 * 为什么不用 heap_caps_realloc() 一把梭：
 *   heap_caps_realloc 的 caps 语义是「按这些 caps 重新分配」，原块若在别的
 *   区域它内部会处理，但**失败时返回 NULL 且原块保持有效** —— 这没问题。
 *   这里显式写出来只是为了把「PSRAM 优先、内部兜底」这条策略写死在代码里，
 *   不依赖 heap_caps 的实现细节。
 */
#include "lv_psram_alloc.h"

#include <stdbool.h>
#include <string.h>

#include <esp_heap_caps.h>

/* 需要 8bit 可访问 —— LVGL 的 lv_color_t / 指针数组都按字节读写 */
#define LV_ALLOC_CAPS_PSRAM (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define LV_ALLOC_CAPS_INTERNAL (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)

void *lv_psram_malloc(size_t size)
{
    if (size == 0) {
        return NULL;
    }
    void *p = heap_caps_malloc(size, LV_ALLOC_CAPS_PSRAM);
    if (p != NULL) {
        return p;
    }
    /* PSRAM 没货（极罕见，8MB 基本全空）→ 兜底内部 RAM，界面不能因此崩 */
    return heap_caps_malloc(size, LV_ALLOC_CAPS_INTERNAL);
}

void lv_psram_free(void *ptr)
{
    if (ptr != NULL) {
        heap_caps_free(ptr);
    }
}

void *lv_psram_realloc(void *ptr, size_t size)
{
    if (ptr == NULL) {
        return lv_psram_malloc(size);
    }
    if (size == 0) {
        lv_psram_free(ptr);
        return NULL;
    }

    /* 不判断原块在哪个区 —— 因为「判断指针是否在 PSRAM」的 API
     * （esp_ptr_external_ram）在 IDF 里定义于 esp_attr.h，而 host 构建没有
     * 该头文件；继续猜 API 名只会一遍遍撞 CI（本文件已经因此连撞两次）。
     *
     * 改用纯试探：heap_caps_realloc 的 caps 组合 PSRAM 与 INTERNAL 互斥，
     * 传错区它自己就会失败并**保留原块**。所以「先试 PSRAM，失败再试内部」
     * 就等价于原来按区域分支的逻辑，而且只依赖 heap_caps_* 这几个
     * 确定存在的函数。
     *
     * 语义要点：heap_caps_realloc 失败时**原块保持有效**，调用方数据不丢。
     */
    void *p = heap_caps_realloc(ptr, size, LV_ALLOC_CAPS_PSRAM);
    if (p != NULL) {
        return p;
    }

    /* PSRAM 不成（原块在内部 RAM，或 PSRAM 碎片化扩不上去）→ 内部 RAM */
    p = heap_caps_realloc(ptr, size, LV_ALLOC_CAPS_INTERNAL);
    if (p != NULL) {
        return p;
    }

    /* 两边 realloc 都不成 → 分配新块 + 拷贝 + 释放。
     * 原块此刻仍然有效，用 heap_caps_get_allocated_size 拿真实大小。 */
    void *q = heap_caps_malloc(size, LV_ALLOC_CAPS_PSRAM);
    if (q == NULL) {
        q = heap_caps_malloc(size, LV_ALLOC_CAPS_INTERNAL);
    }
    if (q == NULL) {
        return NULL; /* 原块保持有效，调用方还能继续用 */
    }
    size_t old_size = heap_caps_get_allocated_size(ptr);
    size_t copy_len = (old_size < size) ? old_size : size;
    memcpy(q, ptr, copy_len);
    heap_caps_free(ptr);
    return q;
}
