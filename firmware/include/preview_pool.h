/**
 * preview_pool.h —— 取景预览帧的**跨核帧池**（F4-1）
 *
 * 为什么要有这一层：
 *   - 摄像头驱动只有 **1 个帧缓冲**（fb_count=1）→ 帧必须「取走 → 用完 → 归还 → 再取」；
 *   - 帧是 304×228 RGB565 ≈ **138KB**，跨核传指针比复制便宜，但要讲清所有权；
 *   - 所以用**双缓冲**：相机只往「UI 已经归还」的缓冲里写 ——
 *     UI 手上的那一帧永远不会被覆盖（撕裂的根因就在这）。
 *
 * 两条队列只传**下标**（1 字节），不传指针 —— 指针都在实现里，谁都改不了。
 *
 * 字节序：相机出的 RGB565 直接按字节搬进 LVGL 缓冲（与开机图同一条通道）。
 * 真机若花屏/颜色反相，是相机字节序与面板相反 —— 用
 * `hal_camera_preview_set_swap(true)` 打开逐像素换字节即可（doc §五 B0 ⑤）。
 */
#ifndef ABBOT_PREVIEW_POOL_H
#define ABBOT_PREVIEW_POOL_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 取景预览帧的尺寸（HVGA，doc/02 §3.2）：304×228，RGB565。 */
#define PREVIEW_W       304
#define PREVIEW_H       228
#define PREVIEW_BYTES   (PREVIEW_W * PREVIEW_H * 2)

/* ===================== 相机任务（Core 0）侧 ===================== */
/** 初始化帧池（分配 2 帧缓冲 + 建队列）。只调一次。 */
void preview_pool_init(void);
/**
 * 借一个空缓冲来填（相机任务）。
 *
 * 没有空缓冲就返回 false —— 取景宁可丢帧也别堆积延迟。
 * 借到之后这一帧归相机，直到 commit() 或 give_back()。
 */
bool preview_pool_acquire(uint8_t *out_index);
/** 这一帧填好了 → 交给 UI 显示。 */
bool preview_pool_commit(uint8_t index);
/** 填失败 → 把缓冲还回池子（别丢帧池容量）。 */
void preview_pool_give_back(uint8_t index);
/** 预览开关（UI 进/出拍题页时开/关；关掉就不再取帧，不耗电）。 */
void preview_pool_set_active(bool active);
/** 预览是否开启。 */
bool preview_pool_is_active(void);

/* ===================== UI 核（Core 1）侧 ===================== */
/**
 * 取一帧可显示的（没有就 false）。
 *
 * 取出后这一帧归 UI —— **必须**用 preview_pool_release() 归还，
 * 否则相机拿不到空缓冲，取景会停住。
 */
bool preview_pool_take(uint8_t *out_index);
/** 取某帧的像素（RGB565）—— 相机任务用它当写入目标。 */
uint8_t *preview_pool_pixels(uint8_t index);
/** 归还一帧（UI 看完了，相机可以覆盖这一帧）。 */
void preview_pool_release(uint8_t index);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_PREVIEW_POOL_H */
