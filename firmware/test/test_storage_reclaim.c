/**
 * test_storage_reclaim.c —— 低空间回收策略单测（2026-12-12 自查 M4）
 *
 * 这些断言是**安全底线**：回收绝不能碰到学习数据。
 * 旧行为（只有一句 printf、没有回收）跑这个测试会红：
 *   - 旧代码里根本没有 storage_reclaim.c —— 链接失败。
 */
#include <stdio.h>
#include <string.h>

#include "storage_reclaim.h"

static int g_fail = 0;

#define CHECK(cond, msg) \
    do { \
        if (!(cond)) { \
            printf("FAIL: %s\n", msg); \
            g_fail++; \
        } \
    } while (0)

static void test_classify(void)
{
    /* 学习数据：永远不许删。 */
    CHECK(storage_reclaim_classify("/records/progress.json") == STORAGE_RECLAIM_KEEP,
          "progress.json 是学习进度，绝不能删");
    CHECK(storage_reclaim_classify("/records/bookmarks.json") == STORAGE_RECLAIM_KEEP,
          "bookmarks.json 是书签，绝不能删");
    CHECK(storage_reclaim_classify("/records/progress.json.bak") == STORAGE_RECLAIM_KEEP,
          ".bak 是掉电兜底，绝不能删");

    /* 配网档案 / 下载的内容：不动。 */
    CHECK(storage_reclaim_classify("/config/profile.json") == STORAGE_RECLAIM_KEEP,
          "配网档案不能删");
    CHECK(storage_reclaim_classify("/books/小王子.txt") == STORAGE_RECLAIM_KEEP,
          "下载的书不能删");
    CHECK(storage_reclaim_classify("/subjects/m7_geo/cards.enc") == STORAGE_RECLAIM_KEEP,
          "学科包不能删");

    /* 错题日志：只截尾，不整份删。 */
    CHECK(storage_reclaim_classify("/records/mistakes.jsonl") == STORAGE_RECLAIM_TRIM,
          "错题日志只能截尾");

    /* 缓存与 .tmp 残留：可删。 */
    CHECK(storage_reclaim_classify("/cache/weather.json") == STORAGE_RECLAIM_DELETE,
          "缓存可删");
    CHECK(storage_reclaim_classify("/cache/tts/a.wav") == STORAGE_RECLAIM_DELETE,
          "TTS 缓存可删");
    CHECK(storage_reclaim_classify("/records/progress.json.tmp") == STORAGE_RECLAIM_DELETE,
          ".tmp 残留可删");

    /* 边界。 */
    CHECK(storage_reclaim_classify(NULL) == STORAGE_RECLAIM_KEEP, "NULL 路径安全");
    CHECK(storage_reclaim_classify("") == STORAGE_RECLAIM_KEEP, "空路径安全");
}

static void test_sort_oldest_first(void)
{
    storage_reclaim_item_t items[3];
    memset(items, 0, sizeof(items));
    strcpy(items[0].path, "/cache/c.tmp");
    items[0].mtime = 300;
    items[0].size = 10;
    strcpy(items[1].path, "/cache/a.tmp");
    items[1].mtime = 100;
    items[1].size = 20;
    strcpy(items[2].path, "/cache/b.tmp");
    items[2].mtime = 200;
    items[2].size = 30;

    storage_reclaim_sort_oldest_first(items, 3);
    CHECK(strcmp(items[0].path, "/cache/a.tmp") == 0, "最老的排最前");
    CHECK(strcmp(items[1].path, "/cache/b.tmp") == 0, "次老的排第二");
    CHECK(strcmp(items[2].path, "/cache/c.tmp") == 0, "最新的排最后");
}

static void test_plan(void)
{
    storage_reclaim_item_t items[4];
    memset(items, 0, sizeof(items));
    /* 混三类：DELETE / TRIM / KEEP。 */
    strcpy(items[0].path, "/cache/a");
    items[0].size = 1000;
    items[0].mtime = 100;
    items[0].cls = STORAGE_RECLAIM_DELETE;
    strcpy(items[1].path, "/records/mistakes.jsonl");
    items[1].size = 5000;
    items[1].mtime = 200;
    items[1].cls = STORAGE_RECLAIM_TRIM;
    strcpy(items[2].path, "/records/progress.json");
    items[2].size = 100;
    items[2].mtime = 300;
    items[2].cls = STORAGE_RECLAIM_KEEP;
    strcpy(items[3].path, "/cache/b");
    items[3].size = 2000;
    items[3].mtime = 400;
    items[3].cls = STORAGE_RECLAIM_DELETE;

    int idx[4];
    /* 需要 500 字节：一个 DELETE 就够，且不能挑 TRIM / KEEP。 */
    int n = storage_reclaim_plan(items, 4, 500, idx, 4);
    CHECK(n == 1, "够用就只删一个");
    CHECK(idx[0] == 0, "只挑 DELETE 类");

    /* 需要 5000：两个 DELETE 都上（2000+1000=3000 仍不够 -> 全挑）。 */
    n = storage_reclaim_plan(items, 4, 5000, idx, 4);
    CHECK(n == 2, "不够就多删，但只删 DELETE");
    CHECK(idx[0] == 0 && idx[1] == 3, "挑中的都是 DELETE 类");

    /* 越界保护。 */
    CHECK(storage_reclaim_plan(NULL, 4, 100, idx, 4) == 0, "NULL 输入安全");
    CHECK(storage_reclaim_plan(items, 4, 100, NULL, 4) == 0, "NULL 输出安全");
    CHECK(storage_reclaim_plan(items, 0, 100, idx, 4) == 0, "空列表安全");
    CHECK(storage_reclaim_plan(items, 4, 100, idx, 0) == 0, "容量 0 安全");
}

static void test_line_start(void)
{
    /* 3 行，每行 11 字节（含换行）。 */
    const char *buf = "0123456789\n0123456789\n0123456789\n";
    uint32_t len = 33;

    /* 第一个换行在 index 10 → 行首 = 11。 */
    CHECK(storage_reclaim_line_start(buf, len) == 11, "找到第一个行首");
    CHECK(buf[11] == '0', "行首落在下一行开头");

    /* 整段没有换行 → 没找到（返回 len）。 */
    const char *noline = "abcdefghij";
    CHECK(storage_reclaim_line_start(noline, 10) == 10, "没有换行时返回 len");

    /* 边界。 */
    CHECK(storage_reclaim_line_start(NULL, len) == 0, "NULL 安全");
    CHECK(storage_reclaim_line_start(buf, 0) == 0, "空缓冲安全");
}

static void test_boot_junk(void)
{
    CHECK(storage_reclaim_boot_junk("/records/progress.json.tmp", false), ".tmp 是垃圾");
    CHECK(storage_reclaim_boot_junk("/subjects/m6_math_1/meta.json.tmp", true), "子目录 .tmp 也是垃圾");
    CHECK(storage_reclaim_boot_junk("/config/profile.json.bak", true), ".bak 且正式文件在 → 垃圾");
    CHECK(!storage_reclaim_boot_junk("/config/profile.json.bak", false), ".bak 但正式文件缺 → 留着兜底");
    CHECK(storage_reclaim_boot_junk("/cache/tts/abc.wav", false), "退役语音缓存目录");
    CHECK(storage_reclaim_boot_junk("/cache/voice_tmp.wav", false), "旧语音临时文件");
    CHECK(!storage_reclaim_boot_junk("/records/progress.json", true), "正式数据文件不是垃圾");
    CHECK(!storage_reclaim_boot_junk("/cache/weather.json", true), "天气缓存不在启动清扫范围");
    CHECK(!storage_reclaim_boot_junk(NULL, true), "NULL 安全");
    CHECK(!storage_reclaim_boot_junk("", true), "空路径安全");
}

int main(void)
{
    test_classify();
    test_boot_junk();
    test_sort_oldest_first();
    test_plan();
    test_line_start();
    if (g_fail == 0) {
        printf("storage_reclaim: 全部通过\n");
        return 0;
    }
    printf("storage_reclaim: %d 条失败\n", g_fail);
    return 1;
}
