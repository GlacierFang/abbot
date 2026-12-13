/**
 * lv_psram_alloc.h —— LVGL 专用分配器：PSRAM 优先，失败回退内部 RAM
 *
 * 为什么需要它（2026-12-13 真机故障复盘）：
 *
 *   include/lv_conf.h 原来把 LV_MEM_CUSTOM_ALLOC 直接写成 malloc。malloc 在
 *   ESP32-S3 上默认优先分配**内部 RAM**。LVGL 建页面时要 malloc 几十上百个
 *   几十字节的小对象和小样式 —— 这些小块把内部 RAM 切得粉碎。
 *
 *   真机日志（internal_largest 一路掉到 0，总量却还剩 312B）：
 *
 *       [abbot] heap@camera_done: internal_free=137844 internal_largest=110580
 *       [hal_storage] open FAILED | internal_free=312 largest=0
 *       E diskio_sdmmc: sdmmc_read_blocks failed (257)
 *
 *   largest=0 → FatFs 的 sector buffer 只能去 PSRAM 拿 → SDMMC 的 DMA 不接受
 *   PSRAM 地址 → 读盘全灭 → 开机黑屏。
 *
 *   本模块把 LVGL 的分配挪到 PSRAM，内部 RAM 就腾出来给 WiFi 协议栈、
 *   LWIP 缓冲、FatFs 窗口缓冲和 SDMMC DMA 描述符这些**必须**在内部 RAM 的东西。
 *
 * 契约：签名与 malloc/free/realloc 完全一致，可无痛替换。
 */
#ifndef ABBOT_LV_PSRAM_ALLOC_H
#define ABBOT_LV_PSRAM_ALLOC_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 优先从 PSRAM 分配；PSRAM 不足时回退内部 RAM。返回 NULL 表示彻底失败。 */
void *lv_psram_malloc(size_t size);

/** 与 lv_psram_malloc 配对。NULL 安全。 */
void lv_psram_free(void *ptr);

/** 重新分配。内部处理 PSRAM/内部 RAM 的迁移。 */
void *lv_psram_realloc(void *ptr, size_t size);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_LV_PSRAM_ALLOC_H */
