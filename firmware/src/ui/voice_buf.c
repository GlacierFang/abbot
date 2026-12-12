/**
 * voice_buf.c —— 定长缓冲的安全追加（纯 C，主机侧可单测）
 *
 * 契约见 include/voice_buf.h。要点：**不能**把 snprintf 的返回值当「已写入长度」——
 * 它返回的是「本应写入」的长度，截断时也返回全量，累加会让写指针越界，
 * 下一次容量计算下溢成天文数字，直接把缓冲写穿。
 */

#include "voice_buf.h"

#include <stdio.h>
#include <string.h>

size_t voice_buf_append_line(char *buf, size_t cap, size_t used,
                             const char *prefix, const char *text)
{
    if (buf == NULL || cap == 0 || used >= cap) {
        return 0;
    }
    if (prefix == NULL) {
        prefix = "";
    }
    if (text == NULL) {
        text = "";
    }

    /* 剩下的空间（含结尾 NUL 的位置） */
    size_t space = cap - used;
    int n = snprintf(buf + used, space, "%s%s\n", prefix, text);
    if (n < 0) {
        /* 编码错误：没写出去，但要把结尾 NUL 摆好 */
        buf[used] = '\0';
        return 0;
    }

    /* 真正写进去的字符数：截断时只有 space-1 个（末尾 NUL 不算） */
    size_t wrote = (size_t)n;
    if (wrote > space - 1) {
        wrote = space - 1;
    }
    buf[used + wrote] = '\0';
    return wrote;
}
