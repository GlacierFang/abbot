/**
 * ui_weather.c —— 天气与城市的**显示策略**（纯 C，不依赖 Arduino.h，主机侧可单测）
 *
 * 契约来源: abbot/doc/05 §5.2（天气链路）+ 服务端天气子会话定稿的三条口径:
 *   1. `weather` 空对象 / 缺字段 / 缺 temp —— 全是**同一个空态**，不是故障；
 *   2. 上报城市后 ≤30 秒才生效，这期间也是空态，**不要反复重试**；
 *   3. 服务端不回传城市 → 固件自己落一份到 TF 卡做离线兜底。
 *
 * 铁律:
 *   - 「没有天气」不是常态文案位 —— 状态栏左格是常驻位置，
 *     不能常驻一句面向人的失败提示。温度未知时只显示占位符 `--°`，
 *     不显示 0℃、不写失败文案。
 *   - 离线兜底用 TF 卡快照时**要标明是缓存**，不冒充实时。
 *   - 城市名是**地名**，不是经纬度 —— 上报用地名（服务端自己解析地名）。
 *
 * F9-3（城市选择标准化）之后的分工:
 *   - **城市库**（省市两级静态数据）在 city_db（src/data/city_db.c），
 *     打包进固件 Flash、离线可查 —— 本文件**不再**持有候选城市列表；
 *   - 本文件只保留**别名表**：中文名 → 上报用英文地名（兼容旧版落盘的英文地名）。
 *   - **L-4b 已落地**：城市码（`city_code`）随 NET_OP_CITY 一起上报 ——
 *     老卡上没有这个字段 → 上报空串，服务端按名字兜底；
 *     服务端收到码就**按行政区划码取坐标**，查不到才按名字（中文名 / 英文名）兜底。
 *     → 361 城都能出天气，别名表不再是「能不能查到」的前提，只是显示/落盘兼容。
 */
#include "ui_weather.h"

#include <stdio.h>
#include <string.h>

/* ===================== 城市别名表 ===================== */

/**
 * **旧卡兼容表**：老固件写进 TF 卡的 12 个英文地名 ↔ 中文名。
 *
 * 它**不是候选城市表** —— 候选城市是标准城市库（src/data/city_db.c，
 * 34 省 / 361 城，打包进固件 Flash，离线可查）。
 *
 * 这张表唯一的用途：**读到旧卡上的英文地名时反查回中文名**
 * （老固件只写过这 12 个英文地名）。上报一律走中文名 + city_code，
 * 不再存在「只有 12 个城市能用」的分叉 —— 那是 L-4b 之前的旧世界。
 */
static const ui_city_alias_t kCityAlias[] = {
    { "北京", "Beijing" },
    { "上海", "Shanghai" },
    { "广州", "Guangzhou" },
    { "深圳", "Shenzhen" },
    { "杭州", "Hangzhou" },
    { "成都", "Chengdu" },
    { "南京", "Nanjing" },
    { "武汉", "Wuhan" },
    { "西安", "Xi'an" },
    { "重庆", "Chongqing" },
    { "天津", "Tianjin" },
    { "苏州", "Suzhou" },
};

#define CITY_ALIAS_COUNT ((int)(sizeof kCityAlias / sizeof kCityAlias[0]))

int ui_weather_city_alias_count(void)
{
    return CITY_ALIAS_COUNT;
}

const ui_city_alias_t *ui_weather_city_alias(int index)
{
    if (index < 0 || index >= CITY_ALIAS_COUNT) {
        return NULL;
    }
    return &kCityAlias[index];
}

const ui_city_alias_t *ui_weather_city_find_by_name(const char *zh)
{
    if (zh == NULL || zh[0] == '\0') {
        return NULL;
    }
    int i;
    for (i = 0; i < CITY_ALIAS_COUNT; i++) {
        if (strcmp(kCityAlias[i].zh, zh) == 0) {
            return &kCityAlias[i];
        }
    }
    return NULL;
}

const ui_city_alias_t *ui_weather_city_find_by_wire(const char *en)
{
    if (en == NULL || en[0] == '\0') {
        return NULL;
    }
    int i;
    for (i = 0; i < CITY_ALIAS_COUNT; i++) {
        if (strcmp(kCityAlias[i].en, en) == 0) {
            return &kCityAlias[i];
        }
    }
    return NULL;
}

const char *ui_weather_city_wire_for(const char *zh)
{
    const ui_city_alias_t *a = ui_weather_city_find_by_name(zh);
    return (a != NULL) ? a->en : NULL;
}

/* ===================== 显示 ===================== */

char *ui_weather_display_text(ui_weather_state_t state, const nr_weather_t *live,
                               const nr_weather_t *cached, char *out, size_t out_cap)
{
    if (out == NULL || out_cap == 0) {
        return out;
    }
    out[0] = '\0';

    const nr_weather_t *use = NULL;
    bool mark_cache = false;
    switch (state) {
    case UI_WX_LIVE:
        use = live;
        break;
    case UI_WX_CACHE:
        use = cached;
        mark_cache = true;
        break;
    default:
        /* NONE / EMPTY：没有天气 —— 温度未知，只给占位符，不写失败文案 */
        snprintf(out, out_cap, "%s", UI_WEATHER_UNKNOWN_TEXT);
        return out;
    }

    if (use == NULL || !use->valid || use->text[0] == '\0') {
        snprintf(out, out_cap, "%s", UI_WEATHER_UNKNOWN_TEXT);
        return out;
    }
    /* 只显示天气本体：服务器旧格式是「城市 阴」，把前面城市前缀剥掉。 */
    const char *desc = use->text;
    const char *sp = strchr(desc, ' ');
    if (sp != NULL && sp[1] != '\0') {
        desc = sp + 1;
    }
    if (mark_cache) {
        snprintf(out, out_cap, "%s %d℃（缓存）", desc, use->temp);
    } else {
        snprintf(out, out_cap, "%s %d℃", desc, use->temp);
    }
    return out;
}

/* ===================== 城市名校验 ===================== */

int ui_weather_validate_city(const char *city)
{
    if (city == NULL) {
        return -1;
    }
    size_t n = strlen(city);
    if (n == 0 || n >= UI_WEATHER_CITY_MAX) {
        return -1;
    }
    size_t i;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)city[i];
        if (c < 0x20 || c == 0x7F) {
            return -1;   /* 控制字符 */
        }
        if (c == '"' || c == '\\' || c == '{' || c == '}' || c == ':' || c == ',') {
            return -1;   /* JSON 结构字符 */
        }
    }
    /* 首尾不能是空格（trim 交给调用方，这里只判定「能不能用」） */
    if (city[0] == ' ' || city[n - 1] == ' ') {
        return -1;
    }
    return 0;
}
