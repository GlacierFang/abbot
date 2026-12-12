/**
 * ui_storage_space.c —— 卡容量的跨核异步读取（纯 C，主机侧可单测）
 * 契约见 include/ui_storage_space.h。
 */

#include "ui_storage_space.h"

#include <stddef.h>

static volatile uint64_t s_total = 0;
static volatile uint64_t s_used = 0;
static volatile uint32_t s_seq = 0;

void ui_storage_space_publish(uint64_t total_bytes, uint64_t used_bytes)
{
    /* 先写值，最后写序号 —— 读到新序号时，值一定已经是新的 */
    s_total = total_bytes;
    s_used = used_bytes;
    s_seq++;
}

bool ui_storage_space_read(uint64_t *total_bytes, uint64_t *used_bytes,
                           uint32_t *seq)
{
    for (int attempt = 0; attempt < 3; attempt++) {
        uint32_t s1 = s_seq;
        if (s1 == 0) {
            return false; /* 还没发布过 */
        }
        uint64_t t = s_total;
        uint64_t u = s_used;
        uint32_t s2 = s_seq;
        if (s1 != s2) {
            continue; /* 发布正好插在中间 → 重读 */
        }
        if (total_bytes != NULL) {
            *total_bytes = t;
        }
        if (used_bytes != NULL) {
            *used_bytes = u;
        }
        if (seq != NULL) {
            *seq = s2;
        }
        return true;
    }
    return false;
}
