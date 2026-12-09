/**
 * test_city_db.c —— 内置城市库（city_db）主机侧单测
 *
 * 覆盖（按 L-4 验收条款）:
 *   1. 规模: 34 省 / 361 城；各省城市数加起来 == 361
 *   2. 城市码全局唯一（361 个码两两不同）
 *   3. 按行政区划码查: 地级市 4 位码（"1301" 石家庄）、直辖市（"11" 北京）
 *   4. 台湾条目: 第三方 id（"tw1665194" 云林县）照原样查得到
 *   5. 查不到: 空串 / NULL / 未知码 → NULL
 *   6. 越界索引: 省/城/全局序号 全部越界 → NULL（不崩）
 *   7. 定点坐标无损往返: 38.0833 ↔ 380833
 *   8. 按名查: 「石家庄」查得到；查不到 → NULL
 *
 * 编译:
 *   gcc -std=c11 -Wall -Wextra -Werror -I include  *       test/test_city_db.c src/data/city_db.c src/data/city_db_data.c -o /tmp/test_city_db
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "city_db.h"

static int g_fail = 0;
static int g_checks = 0;

static void check(int cond, const char *fmt, ...)
{
    g_checks++;
    if (!cond) {
        va_list ap;
        g_fail++;
        printf("FAIL %s:%d  ", __FILE__, __LINE__);
        va_start(ap, fmt);
        vprintf(fmt, ap);
        va_end(ap);
        putchar(10);
    }
}

int main(void)
{
    int i;

    /* ---------- 1. 规模 ---------- */
    check(city_db_province_count() == 34, "省数应为 34, 实际 %d", city_db_province_count());
    check(city_db_total_city_count() == 361, "城市数应为 361, 实际 %d", city_db_total_city_count());

    int sum = 0;
    for (i = 0; i < city_db_province_count(); i++) {
        sum += city_db_province_city_count(i);
    }
    check(sum == 361, "各省城市数之和应为 361, 实际 %d", sum);

    for (i = 0; i < city_db_province_count(); i++) {
        const city_db_province_t *p = city_db_province(i);
        check(p != NULL, "province(%d) 应非空", i);
        if (p == NULL) {
            continue;
        }
        check(city_db_province_name(p)[0] != 0, "省 %d 名为空", i);
        check(city_db_province_code(p)[0] != 0, "省 %d 码为空", i);
        check(p->city_count > 0, "省 %d 城市数为 0", i);
        check((int)p->first_city + (int)p->city_count <= 361, "省 %d 城市区间越界", i);
    }

    /* ---------- 2. 城市码全局唯一 ---------- */
    {
        int a, b, dup = 0;
        for (a = 0; a < 361; a++) {
            for (b = a + 1; b < 361; b++) {
                if (strcmp(city_db_city_code(city_db_city_at(a)), city_db_city_code(city_db_city_at(b))) == 0) {
                    dup++;
                }
            }
        }
        check(dup == 0, "城市码出现 %d 次重复", dup);
    }

    /* ---------- 3. 按行政区划码查 ---------- */
    {
        const city_db_city_t *c = city_db_find_by_code("1301");
        check(c != NULL, "按码 1301 应查得到");
        if (c != NULL) {
            check(strcmp(city_db_city_name(c), "石家庄") == 0, "1301 应是石家庄, 实际 %s", city_db_city_name(c));
            check(c->lat_e4 == 380833, "石家庄纬度定点应为 380833, 实际 %d", c->lat_e4);
            check(c->lon_e4 == 1145667, "石家庄经度定点应为 1145667, 实际 %d", c->lon_e4);
        }

        c = city_db_find_by_code("11");
        check(c != NULL, "按码 11 应查得到");
        if (c != NULL) {
            check(strcmp(city_db_city_name(c), "北京") == 0, "11 应是北京, 实际 %s", city_db_city_name(c));
        }
    }

    /* ---------- 4. 台湾条目（第三方 id, 照原样查） ---------- */
    {
        const city_db_city_t *c = city_db_find_by_code("tw1665194");
        check(c != NULL, "按码 tw1665194 应查得到");
        if (c != NULL) {
            check(strcmp(city_db_city_name(c), "云林县") == 0, "tw1665194 应是云林县, 实际 %s", city_db_city_name(c));
        }
    }

    /* ---------- 5. 查不到 ---------- */
    check(city_db_find_by_code(NULL) == NULL, "NULL 码应查不到");
    check(city_db_find_by_code("") == NULL, "空码应查不到");
    check(city_db_find_by_code("999999") == NULL, "未知码应查不到");
    check(city_db_find_by_name(NULL) == NULL, "NULL 名应查不到");
    check(city_db_find_by_name("") == NULL, "空名应查不到");
    check(city_db_find_by_name("不存在之城") == NULL, "未知名应查不到");

    /* ---------- 6. 越界索引 ---------- */
    check(city_db_province(-1) == NULL, "省索引 -1 应为 NULL");
    check(city_db_province(34) == NULL, "省索引 34 应为 NULL");
    check(city_db_province(1000) == NULL, "省索引 1000 应为 NULL");
    check(city_db_province_city_count(-1) == 0, "越界省的城市数应为 0");
    check(city_db_province_city_count(34) == 0, "越界省的城市数应为 0");
    check(city_db_city(-1, 0) == NULL, "越界省取城市应为 NULL");
    check(city_db_city(0, -1) == NULL, "越界城序号应为 NULL");
    check(city_db_city(0, 1) == NULL, "超该省城市数应为 NULL");
    check(city_db_city(34, 0) == NULL, "越界省取城市应为 NULL");
    check(city_db_city_at(-1) == NULL, "全局序号 -1 应为 NULL");
    check(city_db_city_at(361) == NULL, "全局序号 361 应为 NULL");

    /* ---------- 7. 定点坐标往返 ---------- */
    {
        const city_db_city_t *c = city_db_find_by_code("1301");
        check(c != NULL, "1301 应查得到");
        if (c != NULL) {
            double lat = city_db_lat(c);
            double lon = city_db_lon(c);
            check(lat > 38.0832 && lat < 38.0834, "纬度往返失真: %f", lat);
            check(lon > 114.5666 && lon < 114.5668, "经度往返失真: %f", lon);
        }
        check(city_db_lat(NULL) == 0.0, "NULL 城市纬度应为 0");
        check(city_db_lon(NULL) == 0.0, "NULL 城市经度应为 0");

        int bad = 0;
        for (i = 0; i < 361; i++) {
            const city_db_city_t *c = city_db_city_at(i);
            double lat = city_db_lat(c);
            double lon = city_db_lon(c);
            double lat_round = (double)c->lat_e4 / 10000.0;
            double lon_round = (double)c->lon_e4 / 10000.0;
            if (lat != lat_round || lon != lon_round) {
                bad++;
            }
            if (lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) {
                bad++;
            }
        }
        check(bad == 0, "%d 条坐标往返/越界异常", bad);
    }

    /* ---------- 8. 按名查 ---------- */
    {
        const city_db_city_t *c = city_db_find_by_name("石家庄");
        check(c != NULL, "按名 石家庄 应查得到");
        if (c != NULL) {
            check(strcmp(city_db_city_code(c), "1301") == 0, "石家庄码应为 1301, 实际 %s", city_db_city_code(c));
        }
        c = city_db_find_by_name("北京市");
        check(c == NULL, "省名不是城市名, 应查不到");
    }

    /* ---------- 9. 省市两级结构自洽 ---------- */
    {
        int bad = 0;
        for (i = 0; i < city_db_province_count(); i++) {
            const city_db_province_t *p = city_db_province(i);
            int j;
            for (j = 0; j < (int)p->city_count; j++) {
                const city_db_city_t *c = city_db_city(i, j);
                if (c == NULL) {
                    bad++;
                    continue;
                }
                if (city_db_city_at((int)p->first_city + j) != c) {
                    bad++;
                }
            }
        }
        check(bad == 0, "%d 处省市两级索引不一致", bad);
    }

    if (g_fail == 0) {
        printf("ALL PASS (%d checks)", g_checks);
        putchar(10);
        return 0;
    }
    printf("%d/%d FAILED", g_fail, g_checks);
    putchar(10);
    return 1;
}
