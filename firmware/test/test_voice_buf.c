/**
 * test_voice_buf.c —— 定长缓冲安全追加的**主机侧**单元测试（纯 C）
 *
 * 覆盖 2026-12-12 自查发现的 H1（语音对话页堆溢出）：
 *   - 正常追加：内容与返回值都对；
 *   - **回归用例**：两轮长消息（就是当年越界写 280 字节的输入）→
 *     指针不许越界、哨兵区一个字节都不能被改、累计写入不许超过容量；
 *   - 缓冲满：返回 0 且不再写；
 *   - 边界参数：cap=0 / used>=cap / 空串。
 *
 * 哨兵（canary）用法：把缓冲放在一段更大的内存里，后面填固定字节；
 * 只要有任何一个字节写过头，哨兵就变 → 立刻被抓到（不依赖 ASan）。
 *
 * 编译: gcc -Wall -Wextra -Werror -I include -I src \
 *         test/test_voice_buf.c src/ui/voice_buf.c -o /tmp/test_voice_buf
 */

#include <stdio.h>
#include <string.h>

#include "voice_buf.h"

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

/* 哨兵字节：0xA5 */
#define CANARY 0xA5
#define GUARD 64

/* 语音对话页的常量（与 ui_voice_chat.h 保持一致） */
#define MSG_MAX 320
#define RENDER_BYTES (MSG_MAX * 2 + 64)

static void test_normal(void)
{
    char buf[64];
    memset(buf, 0, sizeof(buf));

    size_t wrote = voice_buf_append_line(buf, sizeof(buf), 0, "你：", "你好");
    CHECK(wrote == strlen("你：你好\n"), "写入字节数应为 %zu，实际 %zu",
          strlen("你：你好\n"), wrote);
    CHECK(strcmp(buf, "你：你好\n") == 0, "内容不对：%s", buf);

    size_t used = wrote;
    wrote = voice_buf_append_line(buf, sizeof(buf), used, "小虾：", "在");
    used += wrote;
    CHECK(strcmp(buf, "你：你好\n小虾：在\n") == 0, "追加后内容不对：%s", buf);
    CHECK(strlen(buf) == used, "strlen 与累计写入不一致");
}

/**
 * 回归用例：当年的越界输入。
 * 两轮，各一条 319 字节的消息 —— 旧代码在这里把 used 累加到 984 > 704，
 * 随后的容量计算下溢成 2^64-280，snprintf 以越界指针为落点写入。
 */
static void test_long_conversation_no_overflow(void)
{
    /* 缓冲后面垫 64 字节哨兵 */
    unsigned char mem[RENDER_BYTES + GUARD];
    memset(mem, CANARY, sizeof(mem));
    char *buf = (char *)mem;

    char msg[MSG_MAX];
    memset(msg, 'x', sizeof(msg) - 1);
    msg[sizeof(msg) - 1] = '\0';

    size_t used = 0;
    int turns = 2;
    int i;
    for (i = 0; i < turns; i++) {
        used += voice_buf_append_line(buf, RENDER_BYTES, used, "\x01你：", msg);
        used += voice_buf_append_line(buf, RENDER_BYTES, used, "\x02小虾：", msg);
    }

    CHECK(used <= RENDER_BYTES - 1, "累计写入越界：used=%zu 容量=%d", used, RENDER_BYTES);
    CHECK(strlen(buf) <= RENDER_BYTES - 1, "字符串长度越界：%zu", strlen(buf));

    /* 哨兵必须一个字节都没被动过 */
    int guard_ok = 1;
    size_t g;
    for (g = RENDER_BYTES; g < sizeof(mem); g++) {
        if (mem[g] != CANARY) {
            guard_ok = 0;
            break;
        }
    }
    CHECK(guard_ok, "哨兵被写穿：偏移 %zu 处的字节变成 0x%02X", g, mem[g]);
}

/** 历史拼行用的小缓冲（300 字节）也要守得住。 */
static void test_small_hist_buffer(void)
{
    unsigned char mem[301 + GUARD];
    memset(mem, CANARY, sizeof(mem));
    char *buf = (char *)mem;

    char msg[MSG_MAX];
    memset(msg, 'y', sizeof(msg) - 1);
    msg[sizeof(msg) - 1] = '\0';

    size_t used = 0;
    int i;
    for (i = 0; i < 6; i++) {
        size_t w = voice_buf_append_line(buf, 301, used, "学生：", msg);
        if (w == 0) {
            break;
        }
        used += w;
        w = voice_buf_append_line(buf, 301, used, "小虾：", msg);
        if (w == 0) {
            break;
        }
        used += w;
    }

    CHECK(used <= 300, "累计写入越界：used=%zu 容量=301", used);

    int guard_ok = 1;
    size_t g;
    for (g = 301; g < sizeof(mem); g++) {
        if (mem[g] != CANARY) {
            guard_ok = 0;
            break;
        }
    }
    CHECK(guard_ok, "哨兵被写穿：偏移 %zu 处的字节变成 0x%02X", g, mem[g]);
}

static void test_full_and_edges(void)
{
    char buf[8];
    memset(buf, 0, sizeof(buf));

    /* 满：used == cap */
    size_t wrote = voice_buf_append_line(buf, sizeof(buf), sizeof(buf), "x", "y");
    CHECK(wrote == 0, "used>=cap 时应返回 0，实际 %zu", wrote);

    /* 塞满后不再写 */
    wrote = voice_buf_append_line(buf, sizeof(buf), 0, "12345678", "");
    CHECK(wrote <= sizeof(buf) - 1, "截断时写入字节数应 <= %zu，实际 %zu",
          sizeof(buf) - 1, wrote);
    CHECK(strlen(buf) <= sizeof(buf) - 1, "字符串长度越界：%zu", strlen(buf));

    /* 边界参数不能崩 */
    CHECK(voice_buf_append_line(NULL, 10, 0, "a", "b") == 0, "buf=NULL 应返回 0");
    CHECK(voice_buf_append_line(buf, 0, 0, "a", "b") == 0, "cap=0 应返回 0");
    memset(buf, 0, sizeof(buf));
    wrote = voice_buf_append_line(buf, sizeof(buf), 0, NULL, NULL);
    CHECK(wrote == 1 && strcmp(buf, "\n") == 0,
          "空前缀空正文应只写一个换行，实际 wrote=%zu 内容=%s", wrote, buf);
}

int main(void)
{
    test_normal();
    test_long_conversation_no_overflow();
    test_small_hist_buffer();
    test_full_and_edges();
    printf("voice_buf host tests: %d checks, %d failures\n", g_checks, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
