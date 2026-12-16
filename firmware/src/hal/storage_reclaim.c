/**
 * storage_reclaim.c —— TF 卡低空间回收策略（纯 C，主机侧可单测）
 *
 * 契约见 include/storage_reclaim.h 的说明。
 *
 * 这里**只出策略**，不碰卡：真正的删除 / 截尾在 hal_storage.cpp 里做
 * （那边才有 SD_MMC）。
 */
#include "storage_reclaim.h"

#include <string.h>

/** 路径是否以某个前缀开头。 */
static bool has_prefix(const char *path, const char *prefix)
{
    size_t n = strlen(prefix);
    return strncmp(path, prefix, n) == 0;
}

/** 路径是否以某个后缀结尾。 */
static bool has_suffix(const char *path, const char *suffix)
{
    size_t lp = strlen(path);
    size_t ls = strlen(suffix);
    if (ls > lp) {
        return false;
    }
    return strcmp(path + (lp - ls), suffix) == 0;
}

storage_reclaim_class_t storage_reclaim_classify(const char *path)
{
    if (path == NULL || path[0] == '\0') {
        return STORAGE_RECLAIM_KEEP;
    }

    /* 原子写残留：掉电 / 写失败留下的半截文件 —— 纯垃圾。
     * 注意 .bak **不**在这里：.bak 是上一份正式文件，掉电时是数据兜底。 */
    if (has_suffix(path, ".tmp")) {
        return STORAGE_RECLAIM_DELETE;
    }

    /* 学习记录区：进度与书签不可逆 → KEEP；错题日志只截尾。 */
    if (has_prefix(path, "/records/")) {
        if (strcmp(path, "/records/mistakes.jsonl") == 0) {
            return STORAGE_RECLAIM_TRIM;
        }
        return STORAGE_RECLAIM_KEEP;
    }

    /* 缓存可再生。 */
    if (has_prefix(path, "/cache/")) {
        return STORAGE_RECLAIM_DELETE;
    }

    /* 日志：只截尾，保留最近的。 */
    if (has_prefix(path, "/logs/")) {
        return STORAGE_RECLAIM_TRIM;
    }

    /* 配网档案、下载的书与学科包 —— 一律不动。 */
    return STORAGE_RECLAIM_KEEP;
}

/** 启动清扫判据（见头文件说明）。 */
bool storage_reclaim_boot_junk(const char *path, bool main_exists)
{
    if (path == NULL || path[0] == 0) {
        return false;
    }
    if (has_suffix(path, ".tmp")) {
        return true;
    }
    if (has_suffix(path, ".bak")) {
        return main_exists;
    }
    if (has_prefix(path, "/cache/tts/")) {
        return true;
    }
    return strcmp(path, "/cache/voice_tmp.wav") == 0;
}

void storage_reclaim_sort_oldest_first(storage_reclaim_item_t *items, int count)
{
    if (items == NULL || count < 2) {
        return;
    }
    /* 插入排序：候选最多几十个，O(n^2) 完全够用。 */
    for (int i = 1; i < count; i++) {
        storage_reclaim_item_t key = items[i];
        int j = i - 1;
        while (j >= 0 &&
               (items[j].mtime > key.mtime ||
                (items[j].mtime == key.mtime && items[j].size < key.size))) {
            items[j + 1] = items[j];
            j--;
        }
        items[j + 1] = key;
    }
}

int storage_reclaim_plan(const storage_reclaim_item_t *items, int count,
                         uint64_t need_bytes, int *out_idx, int out_max)
{
    if (items == NULL || out_idx == NULL || count <= 0 || out_max <= 0) {
        return 0;
    }
    int n = 0;
    uint64_t freed = 0;
    for (int i = 0; i < count && n < out_max; i++) {
        if (items[i].cls != (uint8_t)STORAGE_RECLAIM_DELETE) {
            continue;
        }
        out_idx[n++] = i;
        freed += items[i].size;
        if (freed >= need_bytes) {
            break;
        }
    }
    return n;
}

uint32_t storage_reclaim_line_start(const char *buf, uint32_t len)
{
    if (buf == NULL) {
        return 0;
    }
    for (uint32_t i = 0; i < len; i++) {
        if (buf[i] == '\n') {
            return i + 1;
        }
    }
    return len; /* 整段没有换行 → 没找到行首 */
}
