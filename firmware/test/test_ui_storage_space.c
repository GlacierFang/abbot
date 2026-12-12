/**
 * test_ui_storage_space.c —— 卡容量跨核异步读取的**主机侧**单元测试（纯 C）
 *
 * 覆盖 2026-12-12 自查 M3 的契约：
 *   - 还没发布过 → 读不到（UI 显示「读取中」）；
 *   - 发布后能读到 total/used；
 *   - 序号随发布递增（UI 据此判断「有没有新数据」）；
 *   - 反复读稳定（不会读到半新半旧的一对值）。
 *
 * 编译: gcc -Wall -Wextra -Werror -I include -I src \
 *         test/test_ui_storage_space.c src/ui/ui_storage_space.c -o /tmp/test_ui_storage_space
 */

#include <stdio.h>

#include "ui_storage_space.h"

static int g_checks = 0;
static int g_fail = 0;

#define CHECK(cond, ...)                                                      \
    do {                                                                      \
        g_checks++;                                                           \
        if (!(cond)) {                                                        \
            g_fail++;                                                         \
            printf("FAIL %s:%d ", __FILE__, __LINE__);                        \
            printf(__VA_ARGS__);                                              \
            printf("\n");                                                     \
        }                                                                     \
    } while (0)

int main(void)
{
    uint64_t total = 0;
    uint64_t used = 0;
    uint32_t seq = 0;

    /* 还没发布过 → 读不到 */
    CHECK(!ui_storage_space_read(&total, &used, &seq), "未发布时不应读到数据");

    /* 发布一次 */
    ui_storage_space_publish(32ULL * 1024 * 1024 * 1024, 4ULL * 1024 * 1024 * 1024);
    CHECK(ui_storage_space_read(&total, &used, &seq), "发布后应能读到");
    CHECK(total == 32ULL * 1024 * 1024 * 1024, "total 不对：%llu",
          (unsigned long long)total);
    CHECK(used == 4ULL * 1024 * 1024 * 1024, "used 不对：%llu",
          (unsigned long long)used);
    uint32_t seq1 = seq;
    CHECK(seq1 != 0, "序号应为非零");

    /* 再读一次：值不变，序号不变（没有新发布） */
    uint64_t t2 = 0;
    uint64_t u2 = 0;
    uint32_t seq2 = 0;
    CHECK(ui_storage_space_read(&t2, &u2, &seq2), "再次读应成功");
    CHECK(t2 == total && u2 == used && seq2 == seq1, "无新发布时读数应完全一致");

    /* 再发布一次：序号必须变（UI 据此刷新显示） */
    ui_storage_space_publish(16ULL * 1024 * 1024 * 1024, 1ULL * 1024 * 1024 * 1024);
    CHECK(ui_storage_space_read(&t2, &u2, &seq2), "再次读应成功");
    CHECK(seq2 != seq1, "发布后序号应变（UI 靠它判断有新数据）");
    CHECK(t2 == 16ULL * 1024 * 1024 * 1024, "total 应更新为新值");

    printf("ui_storage_space host tests: %d checks, %d failures\n", g_checks, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
