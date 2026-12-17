/**
 * card_progress.h —— 卡片掌握度（**纯 C**，不依赖 Arduino.h / LVGL / TF 卡）
 *
 * F6-2（产品定 2026-12-08）：
 *   - 粒度：每张卡两态 —— **未学 / 已学**（未学 = 文件里没有这张卡）；
 *   - 何时记：**翻看答案**即算已学（与语音问答解耦 —— 问答只是答疑，不判对错）；
 *   - 记到哪：**本地** `/records/progress.json`；
 *   - 怎么显示：学科包列表右侧换成「[3/8 已学]」。
 *
 * 文件长这样（读-改-写，别的一律保留）：
 *
 *   {
 *     "cards": {
 *       "ch1-c1": { "learned": true },
 *       "ch1-c2": { "learned": true }
 *     }
 *   }
 *
 * 这一层**只做 JSON 文本的解析与改写**，不碰 TF 卡 ——
 * IO 在 `ui_data.c` 里（读-改-写整份文件，走存储队列）。
 * 所以它能在主机侧直接单测（见 test/test_card_progress.c）。
 */
#ifndef ABBOT_CARD_PROGRESS_H
#define ABBOT_CARD_PROGRESS_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 一张卡是否已学（json 里找不到这张卡 = 未学）。 */
bool card_progress_is_learned(const char *json, uint32_t len, const char *card_id);

/** 数一数已学的张数（给「[3/8 已学]」的分子）。 */
int card_progress_count_learned(const char *json, uint32_t len);

/** 数一数**某个学科包**已学的张数。
 *  进度文件的键是「包ID/卡号」（如 m6_math_1/c001），
 *  这里只数带该包前缀且 learned=true 的条目。 */
int card_progress_count_pack_learned(const char *json, uint32_t len, const char *pack_id);

/**
 * 把一张卡标记成已学（就地改写 json 文本）。
 *
 * @param json   整份 progress.json 的文本（可写）
 * @param cap    缓冲容量
 * @param len    当前长度（出参：改写后的长度）
 * @param card_id 卡号
 * @return 0 成功；<0 = 容量不够 / 参数不对（**不改**原内容）
 */
int card_progress_mark_learned(char *json, uint32_t cap, uint32_t *len, const char *card_id);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_CARD_PROGRESS_H */
