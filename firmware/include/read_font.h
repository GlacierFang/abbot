/**
 * read_font.h —— **卡上阅读字库**的格式与解析（纯 C，不依赖 Arduino.h / LVGL）
 *
 * 为什么有它（F7-2 走查的结论 + 产品定 2026-12-07）：
 *   - 界面字库 `ui_font_cn_*` 是**界面文案子集**（979 字）——界面够用，**书正文远远不够**，
 *     真书正文会大面积渲染成方块；
 *   - 一套 GB2312 一级常用字（3755 字）编进固件 ≈ **2.1MB Flash**（按补充字库实测密度 0.57KB/字外推）——太贵；
 *   - **产品定：字库放 TF 卡**，运行时按需加载 → Flash 零代价。
 *
 * 这一层只做**格式解析**（纯 C，可主机侧单测）；
 * 「怎么把文件从卡上读进内存」「怎么挂成 LVGL 的动态字体」是上层的事（见 §二 F7-3）。
 *
 * ===================== 文件格式（.bin，小端） =====================
 *
 *   偏移   大小   内容
 *   0      4     magic "RFNT"（0x52 0x46 0x4E 0x54）
 *   4      4     version = 1（u32）
 *   8      4     glyph_count（u32）
 *   12     4     pixel_size（u32，12）
 *   16     4     bpp（u32，4）
 *   20     4     index_offset（u32，索引表起点）
 *   24     4     bitmap_offset（u32，位图区起点）
 *   28     4     reserved（0）
 *   32     ...   索引表：每字 **16 字节**，**按 code 升序**（二分查找）
 *                 0..3   code（u32，Unicode 码位）
 *                 4..7   bit_off（u32，该字位图在位图区的字节偏移）
 *                 8..9   adv_w（u16，前进宽度，像素）
 *                 10..11 box_w（u16，字形包围盒宽）
 *                 12..13 box_h（u16，字形包围盒高）
 *                 14     ofs_x（int8，字形在前进框内的偏移）
 *                 15     ofs_y（int8）
 *   ...    ...   位图区：每字 box_w×box_h×bpp/8 字节（4bpp，每字节两个像素，高位在前）
 *
 * 约定：
 *   - 找不到的字 → 调用方回退到界面字库（LVGL 的 fallback 链已经能接）；
 *   - 解析器**只做边界校验**，不拷贝位图（位图指针直接指进整份 .bin 缓冲）。
 */
#ifndef ABBOT_READ_FONT_H
#define ABBOT_READ_FONT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 文件头固定长度（magic..reserved） */
#define READ_FONT_HEADER_SIZE 32u
/* 索引表每字字节数 */
#define READ_FONT_INDEX_ENTRY 16u
/* magic 与版本 */
#define READ_FONT_MAGIC   0x544E4652u   /* "RFNT"（小端读出的 u32） */
#define READ_FONT_VERSION 1u

/* 解析结果码 */
#define READ_FONT_OK        0
#define READ_FONT_ERR_ARG   (-1)   /* 参数不对 */
#define READ_FONT_ERR_MAGIC (-2)   /* 不是字库文件 */
#define READ_FONT_ERR_VER   (-3)   /* 版本不认识 */
#define READ_FONT_ERR_TRUNC (-4)   /* 文件被截断 / 索引或位图越界 */

/** 一个字形（位图指针直接指进整份 .bin，不拷贝）。 */
typedef struct {
    uint16_t adv_w;      /* 前进宽度 */
    uint16_t adv_h;      /* 行高（整份字库同一个值） */
    uint16_t box_w;      /* 包围盒宽 */
    uint16_t box_h;      /* 包围盒高 */
    int16_t ofs_x;       /* 包围盒相对前进框的偏移 */
    int16_t ofs_y;
    uint8_t bpp;         /* 每像素位数（4） */
    const uint8_t *bitmap; /* 位图（NULL = 空白字形） */
} read_glyph_t;

/** 打开一份字库（只校验，不拷贝）。 */
typedef struct {
    const uint8_t *data;  /* 整份 .bin 缓冲 */
    uint32_t size;        /* 缓冲长度 */
    uint32_t count;       /* 字数 */
    uint32_t pixel_size;  /* 字号 */
    uint32_t bpp;         /* 每像素位数 */
    uint32_t index_off;   /* 索引表起点 */
    uint32_t bitmap_off;  /* 位图区起点 */
    uint16_t adv_h;       /* 整份字库的行高 */
} read_font_t;

/**
 * 校验并打开一份字库。
 *
 * @param f    出参（打开后的字库）
 * @param data 整份 .bin 的缓冲（**整个文件读进内存**，位图指针会指着它）
 * @param size 缓冲长度
 * @return READ_FONT_OK 或上面的错误码
 */
int read_font_open(read_font_t *f, const uint8_t *data, uint32_t size);

/**
 * 按 Unicode 码位找字形（索引表二分查找）。
 *
 * @return 找到返回 true，并把字形写进 out；没找到返回 false（调用方该走 fallback）。
 */
bool read_font_find(const read_font_t *f, uint32_t code, read_glyph_t *out);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_READ_FONT_H */
