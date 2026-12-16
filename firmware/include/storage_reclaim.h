/**
 * storage_reclaim.h —— TF 卡低空间回收策略（**纯 C**，主机侧可单测）
 *
 * 背景（2026-12-12 自查 M4）：
 *   hal_storage.cpp 的文件头承诺「剩余空间低于 100MB 时回收 /records/ 下最早创建的记录」，
 *   但代码里只有一行 printf —— **回收根本没实现**。后果不是「回收不及时」，而是：
 *   卡快满时所有原子写返回 HAL_ERR_NO_SPACE，而调用方大多不看返回值
 *   → 学习进度 / 书签 / 设置**静默丢失**，用户毫无感知。
 *
 * 所以本模块只做两件事，把「策略」和「IO」分开：
 *   1. 分类：给一个卡上路径，判定它能不能删（KEEP / DELETE / TRIM）；
 *   2. 排序与配额：候选按 mtime 升序（**最老先回收**），删到够用为止。
 *
 * 分类原则（**不可逆的东西一律 KEEP**）：
 *   - /records/progress.json、/records/bookmarks.json = 学习进度与书签
 *     —— 学生的东西，删了找不回来 → KEEP；
 *   - /records/mistakes.jsonl = 追加写的错题日志 —— 只截尾，保留最近的 → TRIM；
 *   - /cache/ 下的 = 缓存（天气快照、TTS 音频）—— 可再生 → DELETE；
 *   - *.tmp = 原子写残留（掉电 / 写失败留下的半截文件）—— 垃圾 → DELETE；
 *   - /config/（配网档案）、/books/、/subjects/（下载的内容）→ KEEP。
 *
 * 为什么把策略独立成纯 C：hal_storage.cpp 依赖 Arduino / SD_MMC，主机侧编不了；
 *   策略抽出来就能进 CI 单测（test/test_storage_reclaim.c）。
 */
#ifndef ABBOT_STORAGE_RECLAIM_H
#define ABBOT_STORAGE_RECLAIM_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 剩余空间低于此值就触发回收（100MB，doc/02 §3.5 的口径）。 */
#define STORAGE_LOW_SPACE_BYTES (100ULL * 1024ULL * 1024ULL)

/** 一次回收最多处理多少个候选文件（栈上数组，不能大）。 */
#define STORAGE_RECLAIM_MAX_ITEMS 32

/** 日志类文件截尾时保留的尾部字节数（保留最近的记录）。 */
#define STORAGE_RECLAIM_TRIM_BYTES (64u * 1024u)

typedef enum {
    STORAGE_RECLAIM_KEEP = 0,   /**< 永不删（学习数据 / 档案 / 下载内容） */
    STORAGE_RECLAIM_DELETE,     /**< 可整份删除（缓存、.tmp 残留） */
    STORAGE_RECLAIM_TRIM        /**< 只能截尾（追加日志） */
} storage_reclaim_class_t;

/** 候选文件。 */
typedef struct {
    char path[96];
    uint32_t size;
    uint32_t mtime;   /**< epoch 秒 */
    uint8_t cls;      /**< storage_reclaim_class_t */
} storage_reclaim_item_t;

/**
 * 判定一个卡上路径的回收类别。
 * @param path 绝对路径（如 "/records/mistakes.jsonl"）；NULL / 空 → KEEP
 */
storage_reclaim_class_t storage_reclaim_classify(const char *path);

/**
 * 候选按 mtime 升序排序（**最老的最先回收**）；mtime 相同则大的在前。
 * 就地排序。
 */
/**
 * 启动清扫判据：开机时这个文件是不是可直接删的残留垃圾。
 *
 * 与 storage_reclaim_classify() 不是一回事：那个管「空间不够时谁可回收」，
 * 这里管「开机还没人写卡时，谁明显是上次掉电的垃圾」：
 *   - *.tmp：原子写掉电留下的半截文件；
 *   - *.bak 且正式文件存在：上一版备份，正式文件已经在就不需要兜底；
 *   - /cache/tts 下的文件与 /cache/voice_tmp.wav：语音改边下边播后退役的旧缓存。
 */
bool storage_reclaim_boot_junk(const char *path, bool main_exists);

void storage_reclaim_sort_oldest_first(storage_reclaim_item_t *items, int count);

/**
 * 从候选里挑出要删的（只挑 DELETE；TRIM 走截尾、KEEP 永不碰）。
 * 调用前应先排序。
 * @param out_idx  输出被挑中的下标（数组）
 * @return 挑中的个数
 */
int storage_reclaim_plan(const storage_reclaim_item_t *items, int count,
                         uint64_t need_bytes, int *out_idx, int out_max);

/**
 * 在一段缓冲里找**下一个行首**（第一个换行之后的位置）。
 *
 * 截尾时用它对齐：半行 JSON 留着会让上层解析出错，所以保留部分必须从
 * 整行的开头开始。
 * @return 第一个 '\n' 之后的下标；整段没有换行时返回 len（= 没找到行首）
 */
uint32_t storage_reclaim_line_start(const char *buf, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_STORAGE_RECLAIM_H */
