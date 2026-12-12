/**
 * voice_buf.h —— 定长缓冲的**安全追加**（纯 C，主机侧可单测）
 *
 * 为什么要有它（2026-12-12 自查发现）：
 *   往固定缓冲里拼行时，snprintf 的返回值是「**本应写入**的字符数」
 *   （不含结尾 NUL），被截断时**照样返回全量长度**。
 *   把它当「已写入长度」累加 → 累加值越过缓冲区末尾 →
 *   下一次 `cap - used`（size_t）**下溢**成天文数字 →
 *   snprintf 以越界指针为落点写入 → **堆缓冲区溢出**。
 *   语音对话页曾因此越界写 280 字节（704 字节的 PSRAM 块被写穿）。
 *
 * 契约：
 *   - 返回**真正写进去**的字节数（不含结尾 NUL）；0 = 没空间或出错；
 *   - 永远不会写出 buf[0..cap-1] 之外；
 *   - 调用方把返回值累加进 used，used 永远不会超过 cap-1。
 */
#ifndef ABBOT_VOICE_BUF_H
#define ABBOT_VOICE_BUF_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 往 buf 的 used 处追加「前缀 + 正文 + 换行」。
 *
 * @param buf    目标缓冲
 * @param cap    缓冲总容量（含结尾 NUL 的位置）
 * @param used   已经用掉的字节数
 * @param prefix 前缀（可为 NULL，等价空串）
 * @param text   正文（可为 NULL，等价空串）
 * @return 真正写入的字节数；0 = 没空间或出错
 */
size_t voice_buf_append_line(char *buf, size_t cap, size_t used,
                             const char *prefix, const char *text);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_VOICE_BUF_H */
