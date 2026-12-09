/**
 * city_db.c —— 内置城市库的**查询实现**（纯 C，不依赖 Arduino.h / LVGL）
 *
 * 数据表本身在 src/data/city_db_data.c（由 tools/gen_city_db.py 生成，别手改）。
 * 本文件只做查表 —— 没有分配、没有解析、没有全局可变状态。
 */
#include "city_db.h"

#include <string.h>

/* 从字符串池取一段 C 字符串；偏移越界返回空串（不越界读）。 */
static const char *pool_str(uint16_t off)
{
    if ((unsigned int)off >= city_db_pool_size) {
        return "";
    }
    return city_db_string_pool + off;
}

const char *city_db_city_name(const city_db_city_t *city)
{
    if (city == NULL) {
        return "";
    }
    return pool_str(city->name_off);
}

const char *city_db_city_code(const city_db_city_t *city)
{
    if (city == NULL) {
        return "";
    }
    return pool_str(city->code_off);
}

const char *city_db_province_name(const city_db_province_t *province)
{
    if (province == NULL) {
        return "";
    }
    return pool_str(province->name_off);
}

const char *city_db_province_code(const city_db_province_t *province)
{
    if (province == NULL) {
        return "";
    }
    return pool_str(province->code_off);
}

unsigned int city_db_pool_bytes(void)
{
    return city_db_pool_size;
}

int city_db_province_count(void)
{
    return CITY_DB_PROVINCE_COUNT;
}

const city_db_province_t *city_db_province(int index)
{
    if (index < 0 || index >= CITY_DB_PROVINCE_COUNT) {
        return NULL;
    }
    return &city_db_province_table[index];
}

int city_db_province_city_count(int province_index)
{
    const city_db_province_t *p = city_db_province(province_index);
    if (p == NULL) {
        return 0;
    }
    return (int)p->city_count;
}

const city_db_city_t *city_db_city(int province_index, int city_index)
{
    const city_db_province_t *p = city_db_province(province_index);
    if (p == NULL || city_index < 0 || city_index >= (int)p->city_count) {
        return NULL;
    }
    return &city_db_city_table[(int)p->first_city + city_index];
}

int city_db_total_city_count(void)
{
    return CITY_DB_CITY_COUNT;
}

const city_db_city_t *city_db_city_at(int global_index)
{
    if (global_index < 0 || global_index >= CITY_DB_CITY_COUNT) {
        return NULL;
    }
    return &city_db_city_table[global_index];
}

const city_db_city_t *city_db_find_by_code(const char *code)
{
    if (code == NULL || code[0] == 0) {
        return NULL;
    }
    int i;
    for (i = 0; i < CITY_DB_CITY_COUNT; i++) {
        if (strcmp(city_db_city_code(&city_db_city_table[i]), code) == 0) {
            return &city_db_city_table[i];
        }
    }
    return NULL;
}

const city_db_city_t *city_db_find_by_name(const char *name)
{
    if (name == NULL || name[0] == 0) {
        return NULL;
    }
    int i;
    for (i = 0; i < CITY_DB_CITY_COUNT; i++) {
        if (strcmp(city_db_city_name(&city_db_city_table[i]), name) == 0) {
            return &city_db_city_table[i];
        }
    }
    return NULL;
}

double city_db_lat(const city_db_city_t *city)
{
    if (city == NULL) {
        return 0.0;
    }
    return (double)city->lat_e4 / 10000.0;
}

double city_db_lon(const city_db_city_t *city)
{
    if (city == NULL) {
        return 0.0;
    }
    return (double)city->lon_e4 / 10000.0;
}
