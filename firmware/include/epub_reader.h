/*
 * epub_reader.h —— 漫画 EPUB（固定版式）直读器
 *
 * 原文件放 TF 卡 /books 下的 .epub，设备端解 ZIP + OPF/spine 找图 → JPEGDEC 缩放解码。
 * 只支持「每页一张图」的固定版式漫画；纯文字 epub 继续走服务端清洗成 txt。
 * 所有大缓冲（zip 状态 / 页表 / JPEG / RGB565 帧缓冲）都在 PSRAM —— 内部 RAM
 * 要留给摄像头 30KB 连续 DMA 块。
 */
#ifndef ABBOT_EPUB_READER_H
#define ABBOT_EPUB_READER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EPUB_PAGE_W 320
#define EPUB_PAGE_H 424 /* 内容区高度（480 - 状态栏 - 底栏提示） */

/** 打开一本 epub（path 形如 /books/xxx.epub）。成功返回 true（页表在该文件内建好）。 */
bool epub_open(const char *path);

/** 关闭当前书（释放 PSRAM 页表/zip 状态；帧缓冲保留复用）。 */
void epub_close(void);

int epub_page_count(void);

/** 是否日漫右翻（spine page-progression-direction="rtl"）。 */
bool epub_is_rtl(void);

/** 解析并渲染第 index 页到内部 RGB565 帧缓冲（320x424）。返回 false=该页无图/失败。 */
bool epub_render_page(int index);

/** 帧缓冲指针（RGB565，字节序与 LV_COLOR_16_SWAP=1 一致，可直接喂 lv_img）。 */
const uint16_t *epub_framebuffer(void);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_EPUB_READER_H */
