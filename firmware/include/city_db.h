/**
 * city_db.h —— **内置城市库**（省市两级静态数据，打包进固件 Flash）
 *
 * 契约来源: docs/abbot-硬件接线补齐-模块拆分.md §三 L-4（公共基础能力「城市库数据」）
 *
 * 为什么是**固件本地**数据（顶层架构口径，本项目最高准则）:
 *   - 「需要长期持有的静态数据打包进固件 Flash —— 不做"每次联网去服务端拉"」
 *   - 本模块**离线可查**：断网时城市库照样完整可用，不依赖服务端在线。
 *
 * 数据规模: 34 省（直辖市/自治区/特别行政区）+ 361 城，共带行政区划码与经纬度。
 *   源: data/cities.json（vendor 进仓）；编译产物: src/data/city_db_data.c（脚本生成）。
 *   归属与许可见 data/README.md 与生成文件的头注释（GeoNames CC BY 4.0 / china-division MIT）。
 *
 * 分层（与 ui_weather.h 一个路子）:
 *   - **数据表**在本模块（纯 C，不依赖 Arduino.h / LVGL → 主机侧可单测）；
 *   - **怎么显示、怎么选**是 UI 层的事（两级联动选择 UI = F9-3，**不在本模块**）；
 *   - **上报服务端**的字段由 net 层负责（net_req.c），本模块**不碰 net 层**。
 *
 * 铁律:
 *   1. 本模块**只读**，不改任何全局状态；
 *   2. 所有索引函数**越界一律返回 NULL**（不崩、不越界）；
 *   3. 坐标是**定点数**（x10000 整数），取用时用 city_db_lat()/city_db_lon() 转 double；
 *      源数据 4 位小数 → 定点化**无损**；
 *   4. 表里存的是**字符串池偏移**（不是指针）—— Flash 省一半，且没有重定位。
 */
#ifndef ABBOT_CITY_DB_H
#define ABBOT_CITY_DB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 表规模（与 data/cities.json 一致；数据变了这里要跟着变，
   否则生成的 city_db_data.c 会因数组长度不匹配而编译失败 —— 这是有意的护栏） */
#define CITY_DB_PROVINCE_COUNT 34
#define CITY_DB_CITY_COUNT 361

/* ===================== 一个城市 ===================== */
typedef struct {
    uint16_t name_off;   /* 中文名在字符串池里的字节偏移（如「石家庄」） */
    uint16_t code_off;   /* 行政区划码在字符串池里的字节偏移（如「1301」） */
    int32_t lat_e4;      /* 纬度 x10000（380833 = 38.0833） */
    int32_t lon_e4;      /* 经度 x10000 */
} city_db_city_t;

/* ===================== 一个省（直辖市/自治区/特别行政区） ===================== */
typedef struct {
    uint16_t name_off;   /* 省名在字符串池里的字节偏移 */
    uint16_t code_off;   /* 省码在字符串池里的字节偏移 */
    uint16_t first_city; /* 该省第一个城市在全局城市表里的下标 */
    uint16_t city_count; /* 该省的城市个数 */
} city_db_province_t;

/* 生成的表与字符串池（extern 出去供查询实现用；一般不直接碰） */
extern const city_db_province_t city_db_province_table[CITY_DB_PROVINCE_COUNT];
extern const city_db_city_t city_db_city_table[CITY_DB_CITY_COUNT];
extern const char city_db_string_pool[];
extern const unsigned int city_db_pool_size;

/* ===================== 取字符串 ===================== */

/** 城市中文名（入参为 NULL 或越界返回空串）。 */
const char *city_db_city_name(const city_db_city_t *city);
/** 城市行政区划码（入参为 NULL 或越界返回空串）。 */
const char *city_db_city_code(const city_db_city_t *city);
/** 省名（入参为 NULL 或越界返回空串）。 */
const char *city_db_province_name(const city_db_province_t *province);
/** 省码（入参为 NULL 或越界返回空串）。 */
const char *city_db_province_code(const city_db_province_t *province);
/** 字符串池长度（字节）。 */
unsigned int city_db_pool_bytes(void);

/* ===================== 查询 ===================== */

/** 省的数量（34）。 */
int city_db_province_count(void);
/** 第 index 个省（越界返回 NULL）。 */
const city_db_province_t *city_db_province(int index);
/** 第 index 个省的城市个数（越界返回 0）。 */
int city_db_province_city_count(int province_index);
/** 第 province_index 个省的第 city_index 个城市（越界返回 NULL）。 */
const city_db_city_t *city_db_city(int province_index, int city_index);
/** 全部城市数（361）。 */
int city_db_total_city_count(void);
/** 全局序号取城市（跨省连续编号 0..360，越界返回 NULL）。 */
const city_db_city_t *city_db_city_at(int global_index);

/**
 * 按行政区划码查城市。
 *   - 直辖市：北京的码是 "11"（== 省码）；
 *   - 地级市：4 位码，如 "1301"；
 *   - 台湾省条目：码是 GeoNames 第三方 id（形如 "tw1665194"）—— **不是行政区划码**，
 *     但照原样存，所以按原样查仍然查得到。
 * 查不到（空串 / 未知码 / NULL）返回 NULL。
 */
const city_db_city_t *city_db_find_by_code(const char *code);

/** 按中文名查城市（同名取**第一个**；查不到返回 NULL）。 */
const city_db_city_t *city_db_find_by_name(const char *name);

/** 定点坐标 → double（入参为 NULL 时返回 0.0）。 */
double city_db_lat(const city_db_city_t *city);
double city_db_lon(const city_db_city_t *city);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_CITY_DB_H */
