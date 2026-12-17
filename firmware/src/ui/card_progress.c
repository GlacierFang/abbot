/**
 * card_progress.c —— 卡片掌握度的 JSON 解析与改写（**纯 C**）
 *
 * 契约: include/card_progress.h（F6-2）。
 *
 * 这里**不引第三方 JSON 库**，只按本模块的固定形状解析（和 ui_data.c 里的
 * ui_json_find_value 同一套思路）：
 *   顶层 -> "cards" 对象 -> 每个键是卡号 -> 值是 { "learned": true }
 */
#include "card_progress.h"

#include <stdio.h>
#include <string.h>

static int cp_is_space(char c)
{
    return (c == ' ' || c == '\t' || c == '\n' || c == '\r');
}

/* 找 "key" 的值范围（字符串 / 对象 / 数组 / 裸值） */
static const char *cp_find_key(const char *json, uint32_t len, const char *key,
                              uint32_t *val_start, uint32_t *val_end)
{
    size_t klen = strlen(key);
    uint32_t i;
    for (i = 0; i + klen + 2 < len; i++) {
        if (json[i] != '"') {
            continue;
        }
        if (memcmp(json + i + 1, key, klen) != 0) {
            continue;
        }
        if (json[i + 1 + klen] != '"') {
            continue;
        }
        uint32_t j = i + 1 + klen + 1;
        while (j < len && cp_is_space(json[j])) {
            j++;
        }
        if (j >= len || json[j] != ':') {
            continue;
        }
        j++;
        while (j < len && cp_is_space(json[j])) {
            j++;
        }
        uint32_t vs = j;
        if (j < len && (json[j] == '{' || json[j] == '[')) {
            char open = json[j];
            char close = (open == '{') ? '}' : ']';
            int depth = 0;
            while (j < len) {
                if (json[j] == open) {
                    depth++;
                } else if (json[j] == close) {
                    depth--;
                    if (depth == 0) {
                        j++;
                        break;
                    }
                }
                j++;
            }
        } else {
            while (j < len && json[j] != ',' && json[j] != '}' && json[j] != ']') {
                j++;
            }
        }
        if (val_start != NULL) {
            *val_start = vs;
        }
        if (val_end != NULL) {
            *val_end = j;
        }
        return json + i;
    }
    return NULL;
}

/* 一段文本里有没有 "learned": true */
static bool cp_has_learned_true(const char *p, uint32_t len)
{
    uint32_t i;
    for (i = 0; i + 9 < len; i++) {
        if (memcmp(p + i, "\"learned\"", 9) != 0) {
            continue;
        }
        uint32_t j = i + 9;
        while (j < len && cp_is_space(p[j])) {
            j++;
        }
        if (j >= len || p[j] != ':') {
            continue;
        }
        j++;
        while (j < len && cp_is_space(p[j])) {
            j++;
        }
        if (j + 4 <= len && memcmp(p + j, "true", 4) == 0) {
            return true;
        }
    }
    return false;
}

/* 找 "cards" 对象的内容范围（不含大括号） */
static bool cp_cards_range(const char *json, uint32_t len,
                           uint32_t *start, uint32_t *end)
{
    uint32_t vs = 0;
    uint32_t ve = 0;
    if (cp_find_key(json, len, "cards", &vs, &ve) == NULL) {
        return false;
    }
    if (vs >= len || json[vs] != '{') {
        return false;
    }
    uint32_t i = vs + 1;
    int depth = 1;
    while (i < len && depth > 0) {
        if (json[i] == '{') {
            depth++;
        } else if (json[i] == '}') {
            depth--;
            if (depth == 0) {
                break;
            }
        }
        i++;
    }
    if (depth != 0) {
        return false;   /* 大括号不配对 -> 当作没有 */
    }
    *start = vs + 1;
    *end = i;
    return true;
}

/* 在 cards 对象里找某个卡号的值范围 */
static bool cp_find_card(const char *json, uint32_t len, const char *card_id,
                         uint32_t *val_start, uint32_t *val_end)
{
    uint32_t s = 0;
    uint32_t e = 0;
    if (!cp_cards_range(json, len, &s, &e)) {
        return false;
    }
    size_t idlen = strlen(card_id);
    uint32_t i;
    for (i = s; i < e; i++) {
        if (json[i] != '"') {
            continue;
        }
        if (i + idlen + 1 >= e) {
            break;
        }
        if (memcmp(json + i + 1, card_id, idlen) != 0) {
            continue;
        }
        if (json[i + 1 + idlen] != '"') {
            continue;
        }
        uint32_t j = i + 1 + idlen + 1;
        while (j < e && cp_is_space(json[j])) {
            j++;
        }
        if (j >= e || json[j] != ':') {
            continue;
        }
        j++;
        while (j < e && cp_is_space(json[j])) {
            j++;
        }
        uint32_t vs = j;
        int depth = 0;
        while (j < e) {
            char c = json[j];
            if (c == '{' || c == '[') {
                depth++;
            } else if (c == '}' || c == ']') {
                if (depth == 0) {
                    break;
                }
                depth--;
            } else if (c == ',' && depth == 0) {
                break;
            }
            j++;
        }
        *val_start = vs;
        *val_end = j;
        return true;
    }
    return false;
}

bool card_progress_is_learned(const char *json, uint32_t len, const char *card_id)
{
    if (json == NULL || card_id == NULL || card_id[0] == '\0') {
        return false;
    }
    uint32_t vs = 0;
    uint32_t ve = 0;
    if (!cp_find_card(json, len, card_id, &vs, &ve)) {
        return false;   /* 文件里没有这张卡 = 未学 */
    }
    return cp_has_learned_true(json + vs, ve - vs);
}

int card_progress_count_learned(const char *json, uint32_t len)
{
    if (json == NULL) {
        return 0;
    }
    uint32_t s = 0;
    uint32_t e = 0;
    if (!cp_cards_range(json, len, &s, &e)) {
        return 0;
    }
    int n = 0;
    uint32_t i = s;
    while (i < e) {
        if (json[i] == '"') {
            uint32_t j = i + 1;
            while (j < e && json[j] != '"') {
                j++;
            }
            if (j >= e) {
                break;
            }
            j++;
            while (j < e && cp_is_space(json[j])) {
                j++;
            }
            if (j < e && json[j] == ':') {
                j++;
                while (j < e && cp_is_space(json[j])) {
                    j++;
                }
                uint32_t vs = j;
                int depth = 0;
                while (j < e) {
                    char c = json[j];
                    if (c == '{' || c == '[') {
                        depth++;
                    } else if (c == '}' || c == ']') {
                        if (depth == 0) {
                            break;
                        }
                        depth--;
                    } else if (c == ',' && depth == 0) {
                        break;
                    }
                    j++;
                }
                if (cp_has_learned_true(json + vs, j - vs)) {
                    n++;
                }
                i = j;
                continue;
            }
        }
        i++;
    }
    return n;
}

int card_progress_count_pack_learned(const char *json, uint32_t len, const char *pack_id)
{
    if (json == NULL || pack_id == NULL || pack_id[0] == '\0') {
        return 0;
    }
    uint32_t s = 0;
    uint32_t e = 0;
    if (!cp_cards_range(json, len, &s, &e)) {
        return 0;
    }
    size_t plen = strlen(pack_id);
    int n = 0;
    uint32_t i = s;
    while (i < e) {
        if (json[i] != '"') {
            i++;
            continue;
        }
        uint32_t ks = i + 1;
        uint32_t ke = ks;
        while (ke < e && json[ke] != '"') {
            ke++;
        }
        if (ke >= e) {
            break;
        }
        uint32_t j = ke + 1;
        while (j < e && cp_is_space(json[j])) {
            j++;
        }
        if (j < e && json[j] == ':') {
            j++;
            while (j < e && cp_is_space(json[j])) {
                j++;
            }
            uint32_t vs = j;
            int depth = 0;
            while (j < e) {
                char c = json[j];
                if (c == '{' || c == '[') {
                    depth++;
                } else if (c == '}' || c == ']') {
                    if (depth == 0) {
                        break;
                    }
                    depth--;
                } else if (c == ',' && depth == 0) {
                    break;
                }
                j++;
            }
            /* 键须为 「包ID/卡号」 */
            if ((ke - ks) > (plen + 1) && memcmp(json + ks, pack_id, plen) == 0 &&
                json[ks + plen] == '/' && cp_has_learned_true(json + vs, j - vs)) {
                n++;
            }
            i = j;
            continue;
        }
        i = ke + 1;
    }
    return n;
}

int card_progress_mark_learned(char *json, uint32_t cap, uint32_t *len, const char *card_id)
{
    if (json == NULL || len == NULL || card_id == NULL || card_id[0] == '\0') {
        return -1;
    }
    uint32_t n = *len;
    if (n >= cap) {
        return -1;
    }
    if (card_progress_is_learned(json, n, card_id)) {
        return 0;   /* 已经是已学 */
    }
    uint32_t vs = 0;
    uint32_t ve = 0;
    if (cp_find_card(json, n, card_id, &vs, &ve)) {
        /* 卡号在，但没标 learned -> 把那段值换成 learned 标记 */
        static const char repl[] = "{\"learned\":true}";
        uint32_t rlen = (uint32_t)sizeof(repl) - 1u;
        uint32_t old = ve - vs;
        if ((uint64_t)n - old + rlen + 1u > (uint64_t)cap) {
            return -1;
        }
        memmove(json + vs + rlen, json + ve, n - ve);
        memcpy(json + vs, repl, rlen);
        n = n - old + rlen;
        json[n] = '\0';
        *len = n;
        return 0;
    }
    /* 卡号不在 -> 往 cards 对象里插一条 */
    uint32_t s = 0;
    uint32_t e = 0;
    if (!cp_cards_range(json, n, &s, &e)) {
        return -1;   /* 文件形状不对 -> 不乱写 */
    }
    int need_comma = (s < e && !cp_is_space(json[s]) && json[s] != '{') ? 1 : 0;
    char ins[160];
    int ilen = snprintf(ins, sizeof(ins), "%s\"%s\":{\"learned\":true}",
                        need_comma ? "," : "", card_id);
    if (ilen <= 0 || (size_t)ilen >= sizeof(ins)) {
        return -1;
    }
    uint32_t add = (uint32_t)ilen;
    if ((uint64_t)n + add + 1u > (uint64_t)cap) {
        return -1;
    }
    memmove(json + e + add, json + e, n - e);
    memcpy(json + e, ins, add);
    n += add;
    json[n] = '\0';
    *len = n;
    return 0;
}
