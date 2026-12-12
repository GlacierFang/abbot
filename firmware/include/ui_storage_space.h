/**
 * ui_storage_space.h —— 卡容量的**跨核异步**读取（纯 C，主机侧可单测）
 *
 * 为什么不用同步读：存储卡页每 2 秒要刷一次容量。同步读会把 **UI 线程**
 * 卡住最多 1.5 秒（UI 数据层的超时）—— 卡一忙（下载学科包、格式化、目录大），
 * 界面就每 2 秒僵一次：学生按什么都没反应。
 *
 * 所以改成异步：UI 投递不等待 → 存储任务读卡 → 把结果发布到这里 → UI 轮询取。
 *
 * 为什么不并进 ui_storage_state：那个状态机表示「**破坏性操作**进行中」
 * （RUNNING 时存储页显示「处理中，请勿拔卡」）。容量刷新是另一回事，
 * 混在一起会让「读容量」把存储页显示成正在格式化。
 *
 * 跨核读写的规矩：先写值、**最后**写序号；读的时候先读序号、读值、**再读一次序号**，
 * 序号变了就重读 —— 避免读到半新半旧的一对（total/used 不配套）。
 */
#ifndef ABBOT_UI_STORAGE_SPACE_H
#define ABBOT_UI_STORAGE_SPACE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 存储任务（Core 0）发布一次容量结果。 */
void ui_storage_space_publish(uint64_t total_bytes, uint64_t used_bytes);

/**
 * UI（Core 1）取最新容量。
 * @param total  总容量（可为 NULL）
 * @param used   已用（可为 NULL）
 * @param seq    序号（可为 NULL）：**变了就说明有新数据**
 * @return false = 还没有发布过任何数据（调用方显示「读取中」）
 */
bool ui_storage_space_read(uint64_t *total_bytes, uint64_t *used_bytes,
                           uint32_t *seq);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_UI_STORAGE_SPACE_H */
