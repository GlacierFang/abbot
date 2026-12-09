/**
 * test_read_font.c —— 卡上阅读字库**解析器**的主机侧单元测试（纯 C）
 *
 * 覆盖：
 *   - 正常打开（magic / 版本 / 索引与位图区边界校验）；
 *   - 二分查找：命中、未命中、首尾边界；
 *   - 损坏输入：magic 错、版本错、文件截断、索引越界、位图越界 —— 都要**不崩**且返回错。
 *
 * 编译（在 firmware/ 目录下）：
 *   gcc -Wall -Wextra -Werror -I include -I src test/test_read_font.c src/ui/read_font.c -o /tmp/test_read_font
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "read_font.h"

static int g_checks = 0;
static int g_fail = 0;

#define CHECK(cond, ...)                                                      \
    do {                                                                      \
        g_checks++;                                                           \
        if (!(cond)) {                                                        \
            g_fail++;                                                         \
            printf("FAIL %s:%d ", __FILE__, __LINE__);                       \
            printf(__VA_ARGS__);                                              \
            printf("\n");                                                     \
        }                                                                     \
    } while (0)

/* ---- 造一份假字库：3 个字（0x4E00 '一' / 0x9F98 '香' / 0x0041 'A'），按 code 升序 ---- */
#define FAKE_GLYPHS 3
#define FAKE_INDEX_OFF READ_FONT_HEADER_SIZE
#define FAKE_INDEX_BYTES (FAKE_GLYPHS * READ_FONT_INDEX_ENTRY)
#define FAKE_BITMAP_OFF (FAKE_INDEX_OFF + FAKE_INDEX_BYTES)
#define FAKE_BOX_W 12
#define FAKE_BOX_H 12
#define FAKE_BITMAP_BYTES ((FAKE_BOX_W * FAKE_BOX_H * 4) / 8)   /* 4bpp → 每字 72 字节 */
#define FAKE_SIZE (FAKE_BITMAP_OFF + FAKE_GLYPHS * FAKE_BITMAP_BYTES) /* 每个字各一片 */

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

/* 造一个字库；index 为 {code, bit_off, adv_w, box_w, box_h, ofs_x, ofs_y} */
static void fake_font_build(uint8_t *buf, uint32_t size,
                            const uint32_t codes[FAKE_GLYPHS])
{
    memset(buf, 0, size);
    put_u32(buf, READ_FONT_MAGIC);
    put_u32(buf + 4, READ_FONT_VERSION);
    put_u32(buf + 8, FAKE_GLYPHS);
    put_u32(buf + 12, 12);            /* pixel_size */
    put_u32(buf + 16, 4);             /* bpp */
    put_u32(buf + 20, FAKE_INDEX_OFF);
    put_u32(buf + 24, FAKE_BITMAP_OFF);
    uint32_t i;
    for (i = 0; i < FAKE_GLYPHS; i++) {
        uint8_t *e = buf + FAKE_INDEX_OFF + i * READ_FONT_INDEX_ENTRY;
        put_u32(e, codes[i]);
        put_u32(e + 4, i * FAKE_BITMAP_BYTES);   /* 每个字各占一片 */
        put_u16(e + 8, FAKE_BOX_W);             /* adv_w */
        put_u16(e + 10, FAKE_BOX_W);            /* box_w */
        put_u16(e + 12, FAKE_BOX_H);            /* box_h */
        e[14] = (uint8_t)(int8_t)0;              /* ofs_x */
        e[15] = (uint8_t)(int8_t)-1;             /* ofs_y */
    }
    /* 位图区填点阵（内容不重要，只看指针与边界） */
    for (i = 0; i < FAKE_GLYPHS * FAKE_BITMAP_BYTES; i++) {
        buf[FAKE_BITMAP_OFF + i] = (uint8_t)(0xF0u | (i & 0x0Fu));
    }
}

static void test_open_and_find(void)
{
    uint8_t buf[FAKE_SIZE];
    const uint32_t codes[FAKE_GLYPHS] = { 0x0041u, 0x4E00u, 0x9F98u };  /* 升序 */
    fake_font_build(buf, sizeof(buf), codes);

    read_font_t f;
    CHECK(read_font_open(&f, buf, sizeof(buf)) == READ_FONT_OK, "正常字库应打开成功");
    CHECK(f.count == FAKE_GLYPHS, "字数应正确，实际 %u", (unsigned)f.count);
    CHECK(f.pixel_size == 12, "字号应正确");
    CHECK(f.bpp == 4, "bpp 应为 4");

    read_glyph_t g;
    /* 中间那个字 */
    CHECK(read_font_find(&f, 0x4E00u, &g), "应找到 U+4E00");
    CHECK(g.adv_w == FAKE_BOX_W, "前进宽度应正确，实际 %u", (unsigned)g.adv_w);
    CHECK(g.box_w == FAKE_BOX_W && g.box_h == FAKE_BOX_H, "包围盒应正确");
    CHECK(g.ofs_y == -1, "ofs_y 应为 -1，实际 %d", (int)g.ofs_y);
    CHECK(g.bpp == 4, "字形 bpp 应为 4");
    CHECK(g.bitmap != NULL, "位图指针不应为空");
    CHECK(g.bitmap >= buf + FAKE_BITMAP_OFF && g.bitmap < buf + sizeof(buf), "位图指针应落在缓冲内");

    /* 首尾边界 */
    CHECK(read_font_find(&f, 0x0041u, &g), "应找到最小的码位");
    CHECK(read_font_find(&f, 0x9F98u, &g), "应找到最大的码位");
    /* 没收录的 */
    CHECK(!read_font_find(&f, 0x4E01u, &g), "没收录的字应找不到（该走 fallback）");
    CHECK(!read_font_find(&f, 0x0000u, &g), "码位 0 应找不到");
    CHECK(!read_font_find(&f, 0xFFFFu, &g), "越界的码位应找不到");
}

static void test_broken(void)
{
    uint8_t buf[FAKE_SIZE];
    const uint32_t codes[FAKE_GLYPHS] = { 0x0041u, 0x4E00u, 0x9F98u };
    fake_font_build(buf, sizeof(buf), codes);
    read_font_t f;

    /* 参数非法 */
    CHECK(read_font_open(NULL, buf, sizeof(buf)) == READ_FONT_ERR_ARG, "空出参应报参数错");
    CHECK(read_font_open(&f, NULL, sizeof(buf)) == READ_FONT_ERR_ARG, "空缓冲应报参数错");
    /* 太短 */
    CHECK(read_font_open(&f, buf, 8) == READ_FONT_ERR_TRUNC, "太短的缓冲应报截断");
    /* magic 错 */
    uint8_t bad[FAKE_SIZE];
    memcpy(bad, buf, sizeof(bad));
    put_u32(bad, 0x12345678u);
    CHECK(read_font_open(&f, bad, sizeof(bad)) == READ_FONT_ERR_MAGIC, "magic 错应报格式错");
    /* 版本不认识 */
    memcpy(bad, buf, sizeof(bad));
    put_u32(bad + 4, 99u);
    CHECK(read_font_open(&f, bad, sizeof(bad)) == READ_FONT_ERR_VER, "版本不对应报版本错");
    /* 索引表越界（count 很大） */
    memcpy(bad, buf, sizeof(bad));
    put_u32(bad + 8, 100000u);
    CHECK(read_font_open(&f, bad, sizeof(bad)) == READ_FONT_ERR_TRUNC, "索引越界应报截断");
    /* index_off 指向文件头之前 */
    memcpy(bad, buf, sizeof(bad));
    put_u32(bad + 20, 4u);
    CHECK(read_font_open(&f, bad, sizeof(bad)) == READ_FONT_ERR_TRUNC, "索引起点非法应报截断");
    /* bpp 不认识 */
    memcpy(bad, buf, sizeof(bad));
    put_u32(bad + 16, 8u);
    CHECK(read_font_open(&f, bad, sizeof(bad)) == READ_FONT_ERR_ARG, "bpp=8 应报参数错");

    /* 索引里的位图偏移越界 → 查找时当作没有这个字（走 fallback），不崩 */
    memcpy(bad, buf, sizeof(bad));
    put_u32(bad + FAKE_INDEX_OFF + 4, 0x00FFFFFFu);
    CHECK(read_font_open(&f, bad, sizeof(bad)) == READ_FONT_OK, "文件本身仍算合法");
    read_glyph_t g;
    CHECK(!read_font_find(&f, 0x0041u, &g), "位图越界的字应被当成没有（不崩）");
}

int main(void)
{
    test_open_and_find();
    test_broken();
    printf("read_font host tests: %d checks, %d failures\n", g_checks, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
