/**
 * test_card_progress.c —— 卡片掌握度数据层的**主机侧**单元测试（纯 C）
 *
 * 覆盖 F6-2 的四条口径：
 *   - 两态：文件里没有这张卡 = 未学；有 learned=true = 已学；
 *   - 标记已学是**读-改-写**：别的字段必须原样保留；
 *   - 计数：给「[3/8 已学]」的分子；
 *   - 坏输入（空/截断/形状不对）不崩、不乱写。
 *
 * 编译: gcc -Wall -Wextra -Werror -I include -I src \
 *         test/test_card_progress.c src/ui/card_progress.c -o /tmp/test_card_progress
 */

#include <stdio.h>
#include <string.h>

#include "card_progress.h"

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

static void test_read(void)
{
    const char *json = "{\n  \"cards\": {\n    \"ch1-c1\": { \"learned\": true },\n"
                        "    \"ch1-c2\": { \"learned\": true },\n"
                        "    \"ch2-c9\": { \"learned\": false }\n  }\n}\n";
    uint32_t len = (uint32_t)strlen(json);
    CHECK(card_progress_is_learned(json, len, "ch1-c1"), "ch1-c1 应是已学");
    CHECK(card_progress_is_learned(json, len, "ch1-c2"), "ch1-c2 应是已学");
    CHECK(!card_progress_is_learned(json, len, "ch2-c9"), "learned:false 应是未学");
    CHECK(!card_progress_is_learned(json, len, "ch3-c1"), "没有的卡应是未学");
    CHECK(card_progress_count_learned(json, len) == 2, "已学张数应为 2，实际 %d",
          card_progress_count_learned(json, len));
}

static void test_mark(void)
{
    /* 1) 卡号已在但没标 learned -> 就地改成 learned */
    char buf[512];
    const char *json = "{\"cards\":{\"ch2-c9\":{\"learned\":false}}}";
    snprintf(buf, sizeof(buf), "%s", json);
    uint32_t len = (uint32_t)strlen(buf);
    CHECK(card_progress_mark_learned(buf, sizeof(buf), &len, "ch2-c9") == 0, "标记应成功");
    CHECK(card_progress_is_learned(buf, len, "ch2-c9"), "标记后应是已学");
    CHECK(card_progress_count_learned(buf, len) == 1, "计数应为 1");

    /* 2) 新卡号 -> 插进 cards 对象，别的字段不动 */
    const char *json2 = "{\"cards\":{\"ch1-c1\":{\"learned\":true}},\"other\":1}";
    snprintf(buf, sizeof(buf), "%s", json2);
    len = (uint32_t)strlen(buf);
    CHECK(card_progress_mark_learned(buf, sizeof(buf), &len, "ch5-c5") == 0, "插入应成功");
    CHECK(card_progress_is_learned(buf, len, "ch5-c5"), "新卡应已学");
    CHECK(card_progress_is_learned(buf, len, "ch1-c1"), "老卡不该丢");
    CHECK(strstr(buf, "\"other\"") != NULL, "别的字段必须保留");
    CHECK(card_progress_count_learned(buf, len) == 2, "计数应为 2，实际 %d",
          card_progress_count_learned(buf, len));

    /* 3) 重复标记 -> 不变长、不出错 */
    uint32_t len2 = len;
    CHECK(card_progress_mark_learned(buf, sizeof(buf), &len, "ch5-c5") == 0, "重复标记应成功");
    CHECK(len == len2, "重复标记不该改长度");

    /* 4) 容量不够 -> 报错且不改内容 */
    char small[16];
    snprintf(small, sizeof(small), "{\"cards\":{}}");
    uint32_t slen = (uint32_t)strlen(small);
    char copy[16];
    snprintf(copy, sizeof(copy), "%s", small);
    CHECK(card_progress_mark_learned(small, sizeof(small), &slen, "ch9-c9") != 0,
          "容量不够应报错");
    CHECK(strcmp(small, copy) == 0, "报错时不该改内容");
}

static void test_broken(void)
{
    CHECK(!card_progress_is_learned(NULL, 0, "ch1-c1"), "空指针应安全");
    CHECK(!card_progress_is_learned("{}", 2, "ch1-c1"), "空对象应安全");
    CHECK(!card_progress_is_learned("{\"cards\":{", 10, "ch1-c1"), "截断应安全");
    CHECK(card_progress_count_learned("{}", 2) == 0, "空对象计数应为 0");
    CHECK(card_progress_count_learned("{\"cards\":{", 10) == 0, "截断计数应为 0");
    /* 形状不对（cards 不是对象）-> 不乱写 */
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"cards\":5}");
    uint32_t len = (uint32_t)strlen(buf);
    CHECK(card_progress_mark_learned(buf, sizeof(buf), &len, "ch1-c1") != 0,
          "形状不对应拒绝写入");
    CHECK(strcmp(buf, "{\"cards\":5}") == 0, "拒绝时不该改内容");
}

static void test_pack_count(void)
{
    const char *j = "{\"cards\":{\"m6_math_1/c001\":{\"learned\":true},\"m6_math_1/c002\":{\"learned\":true},\"m6_math_2/c001\":{\"learned\":true},\"c009\":{\"learned\":true}}}";
    uint32_t len = (uint32_t)strlen(j);
    CHECK(card_progress_count_pack_learned(j, len, "m6_math_1") == 2, "按包计数 math_1 应为 2");
    CHECK(card_progress_count_pack_learned(j, len, "m6_math_2") == 1, "按包计数 math_2 应为 1");
    CHECK(card_progress_count_pack_learned(j, len, "m6_chinese_1") == 0, "无该包记录应为 0");
    CHECK(card_progress_count_pack_learned(j, len, "c009") == 0, "旧裸键不应误计");
}

int main(void)
{
    test_read();
    test_mark();
    test_broken();
    test_pack_count();
    printf("card_progress host tests: %d checks, %d failures\n", g_checks, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
