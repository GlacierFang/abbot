/**
 * read_font.c —— 卡上阅读字库的解析（**纯 C**，不依赖 Arduino.h / LVGL）
 *
 * 契约: include/read_font.h（F7-3）。
 *
 * 这里只做**校验与查找**，不拷贝位图 —— 位图指针直接指进调用方给的整份 .bin 缓冲。
 */
#include "read_font.h"

#include <string.h>

/* 小端读 u32 / u16（不依赖主机字节序） */
static uint32_t rf_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rf_u16(const uint8_t *p)
{
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

static int8_t rf_i8(const uint8_t *p)
{
    return (int8_t)p[0];
}

int read_font_open(read_font_t *f, const uint8_t *data, uint32_t size)
{
    if (f == NULL || data == NULL) {
        return READ_FONT_ERR_ARG;
    }
    memset(f, 0, sizeof(*f));
    if (size < READ_FONT_HEADER_SIZE) {
        return READ_FONT_ERR_TRUNC;
    }
    if (rf_u32(data) != READ_FONT_MAGIC) {
        return READ_FONT_ERR_MAGIC;
    }
    if (rf_u32(data + 4) != READ_FONT_VERSION) {
        return READ_FONT_ERR_VER;
    }
    uint32_t count = rf_u32(data + 8);
    uint32_t pixel_size = rf_u32(data + 12);
    uint32_t bpp = rf_u32(data + 16);
    uint32_t index_off = rf_u32(data + 20);
    uint32_t bitmap_off = rf_u32(data + 24);

    /* 索引表必须整个落在文件里 */
    uint64_t index_bytes = (uint64_t)count * READ_FONT_INDEX_ENTRY;
    if (index_off < READ_FONT_HEADER_SIZE || bitmap_off < READ_FONT_HEADER_SIZE) {
        return READ_FONT_ERR_TRUNC;
    }
    if ((uint64_t)index_off + index_bytes > (uint64_t)size) {
        return READ_FONT_ERR_TRUNC;
    }
    if (bitmap_off > size) {
        return READ_FONT_ERR_TRUNC;
    }
    /* bpp 只认 4（LVGL 的 4bpp 布局） */
    if (bpp != 4u || pixel_size == 0u) {
        return READ_FONT_ERR_ARG;
    }

    f->data = data;
    f->size = size;
    f->count = count;
    f->pixel_size = pixel_size;
    f->bpp = bpp;
    f->index_off = index_off;
    f->bitmap_off = bitmap_off;
    /* 行高 = 字号 + 2（与界面字库的观感一致；具体值以后按真机观感调） */
    f->adv_h = (uint16_t)(pixel_size + 2u);
    return READ_FONT_OK;
}

bool read_font_find(const read_font_t *f, uint32_t code, read_glyph_t *out)
{
    if (f == NULL || f->data == NULL || out == NULL || f->count == 0u) {
        return false;
    }
    /* 索引表按 code 升序 → 二分查找 */
    uint32_t lo = 0;
    uint32_t hi = f->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        const uint8_t *e = f->data + f->index_off + (size_t)mid * READ_FONT_INDEX_ENTRY;
        uint32_t c = rf_u32(e);
        if (c == code) {
            uint32_t bit_off = rf_u32(e + 4);
            uint16_t adv_w = rf_u16(e + 8);
            uint16_t box_w = rf_u16(e + 10);
            uint16_t box_h = rf_u16(e + 12);
            int8_t ofs_x = rf_i8(e + 14);
            int8_t ofs_y = rf_i8(e + 15);
            /* 位图区边界校验：box_w×box_h×4bpp/8 字节必须落在文件里 */
            uint64_t need = ((uint64_t)box_w * box_h * 4u + 7u) / 8u;
            if ((uint64_t)f->bitmap_off + bit_off + need > (uint64_t)f->size) {
                return false;   /* 索引坏了 → 当作没有这个字，走 fallback */
            }
            out->adv_w = adv_w;
            out->adv_h = f->adv_h;
            out->box_w = box_w;
            out->box_h = box_h;
            out->ofs_x = ofs_x;
            out->ofs_y = ofs_y;
            out->bpp = (uint8_t)f->bpp;
            out->bitmap = (box_w > 0u && box_h > 0u)
                          ? (f->data + f->bitmap_off + bit_off) : NULL;
            return true;
        }
        if (c < code) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return false;
}
