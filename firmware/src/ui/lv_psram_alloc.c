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
/* esp_ptr_external_ram() 在 IDF 里由 esp_attr.h 定义，而 esp_heap_caps.h 本身
 * 就会 include 它 —— 真机上不需要额外引入。host 侧由 test/host_stubs/
 * esp_heap_caps.h 直接声明，也没有 esp_attr.h 这个文件，因此不做硬引用。 */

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

    /* 先判断原块在哪个区域 —— 同区 realloc 最快，交给 heap_caps 原地处理。
     * 跨区（PSRAM → 内部）或 heap_caps 失败时走「分配 + 拷贝 + 释放」。
     *
     * 注意 API 名（2026-12-13 CI 真机编译挖出来的）：
     *   - 判断是否在 PSRAM 用 esp_ptr_external_ram()，**不是**
     *     heap_caps_ptr_in_spiram（后者不存在）。
     *   - 取已分配块大小用 heap_caps_get_allocated_size()，**不是**
     *     heap_caps_get_size（后者不存在）。
     */
    bool in_psram = esp_ptr_external_ram(ptr);

    if (in_psram) {
        void *p = heap_caps_realloc(ptr, size, LV_ALLOC_CAPS_PSRAM);
        if (p != NULL) {
            return p;
        }
        /* PSRAM 扩不上去 → 回退内部 RAM：拷过去再释放原块 */
        void *q = heap_caps_malloc(size, LV_ALLOC_CAPS_INTERNAL);
        if (q == NULL) {
            return NULL; /* 原块保持有效，调用方还能继续用 */
        }
        /* 旧块大小未知 —— 保守只拷 min(旧, 新)。LVGL 的 realloc 语义允许
         * 内容被截断到新尺寸，多拷不会越界读（新块比旧块大的情况）。
         * 用 heap_caps_get_size 拿真实可用尺寸，避免越界。 */
        size_t old_size = heap_caps_get_allocated_size(ptr);
        size_t copy_len = (old_size < size) ? old_size : size;
        memcpy(q, ptr, copy_len);
        heap_caps_free(ptr);
        return q;
    }

    /* 原块在内部 RAM */
    void *p = heap_caps_realloc(ptr, size, LV_ALLOC_CAPS_INTERNAL);
    if (p != NULL) {
        return p;
    }
    /* 内部 RAM 扩不动 → 试着挪到 PSRAM（这正是我们想要的最终归属） */
    void *q = heap_caps_malloc(size, LV_ALLOC_CAPS_PSRAM);
    if (q == NULL) {
        return NULL;
    }
    size_t old_size = heap_caps_get_allocated_size(ptr);
    size_t copy_len = (old_size < size) ? old_size : size;
    memcpy(q, ptr, copy_len);
    heap_caps_free(ptr);
    return q;
}
