/*
阅读字库字形自检（F7-3 落地验证）。

**为什么要有这个**：F7-2 走查实测「真书正文大面积渲染成方块」——
根因是界面字库只有 979 字。F7-3 把 GB2312 全集（6763 汉字）做成
**内置固件**的阅读字库 ui_font_read_12。

**这个测试验什么**：不是「文件在不在」，而是「**每一个字都能真的画出位图**」。
lv_font_conv 的 --symbols 只决定**索引表**里有哪些码位，
位图数据可能仍缺 —— 只查符号表会漏掉这种情况。
所以直接调字库的 get_glyph_dsc 回调，逐字问「你画得出来吗」。

跑法（从 firmware/ 目录）：
    gcc -std=c11 -I include -I <lvgl> test/test_read_font_glyphs.c \
        src/ui/fonts/ui_font_read_12.c -o /tmp/tglyph && /tmp/tglyph
*/

#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "lvgl.h"

extern const lv_font_t ui_font_read_12;

/*
 * LVGL 的日志层要一个 tick —— 本测试不测时间，给个恒定值即可。
 * （不链整个 LVGL 运行时：只要字体模块 + utils + log 就够，
 *   否则会拖进 display/obj/event 那一大堆，编译慢且与本测试无关。）
 */
uint32_t lv_tick_get(void)
{
    return 0;
}

/* 读字符集文件（每行一个字符，# 开头是注释） */
static int load_chars(const char *path, uint32_t *out, int cap)
{
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        printf("打不开字符集文件: %s\n", path);
        return -1;
    }
    static char line[65536];
    int n = 0;
    while (fgets(line, sizeof(line), fp) != NULL) {
        int len = (int)strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0 || line[0] == '#') {
            continue;
        }
        /* 按 UTF-8 逐字符解码 */
        int i = 0;
        while (i < len) {
            unsigned char c = (unsigned char)line[i];
            uint32_t cp;
            int extra;
            if (c < 0x80) {
                cp = c;
                extra = 0;
            } else if ((c & 0xE0) == 0xC0) {
                cp = c & 0x1Fu;
                extra = 1;
            } else if ((c & 0xF0) == 0xE0) {
                cp = c & 0x0Fu;
                extra = 2;
            } else if ((c & 0xF8) == 0xF0) {
                cp = c & 0x07u;
                extra = 3;
            } else {
                i++;
                continue;
            }
            if (i + extra >= len) {
                break;
            }
            for (int k = 1; k <= extra; k++) {
                cp = (cp << 6) | ((unsigned char)line[i + k] & 0x3Fu);
            }
            i += extra + 1;
            if (n < cap) {
                out[n++] = cp;
            }
        }
    }
    fclose(fp);
    return n;
}

int main(int argc, char **argv)
{
    const char *charset = (argc > 1) ? argv[1] : "tools/font_charset_reading.txt";
    static uint32_t chars[20000];
    int n = load_chars(charset, chars, 20000);
    if (n <= 0) {
        printf("FAIL 字符集读不到字\n");
        return 1;
    }
    printf("字符集：%d 个字符\n", n);
    printf("字库：line_height=%d base_line=%d\n",
           (int)ui_font_read_12.line_height,
           (int)ui_font_read_12.base_line);

    int missing = 0;
    int blank = 0;
    int first_missing[20];
    int nm = 0;
    for (int i = 0; i < n; i++) {
        uint32_t cp = chars[i];
        /* 空格这类本来就无位图，跳过（LVGL 约定） */
        if (cp == 0x20 || cp == 0x09 || cp == 0x0A || cp == 0x0D) {
            continue;
        }
        /*
         * 直接调字库**自己的回调**，不经过 lv_font_get_glyph_dsc()：
         * 那个包装函数会走 fallback 链与日志，链接整个 LVGL 运行时；
         * 而我们要问的是「这个字库自己画不画得出来」。
         */
        lv_font_glyph_dsc_t dsc;
        bool ok = ui_font_read_12.get_glyph_dsc(&ui_font_read_12, &dsc, cp, 0);
        if (!ok) {
            if (nm < 20) {
                first_missing[nm++] = (int)cp;
            }
            missing++;
            continue;
        }
        /* 有描述但位图为空 → 也是「画不出来」 */
        if (dsc.box_w == 0 || dsc.box_h == 0) {
            blank++;
            if (nm < 20) {
                first_missing[nm++] = (int)cp;
            }
            continue;
        }
        /* 真的去取位图指针 —— 索引表里有、位图区却没有，就是「画出来是方块」 */
        {
            const uint8_t *bmp = ui_font_read_12.get_glyph_bitmap(&ui_font_read_12, cp);
            if (bmp == NULL) {
                blank++;
                if (nm < 20) {
                    first_missing[nm++] = (int)cp;
                }
            }
        }
    }

    printf("\n");
    if (missing == 0 && blank == 0) {
        printf("PASS  %d 个字符**全部有可绘制位图**（无一缺字、无一空图）\n", n);
        return 0;
    }
    printf("FAIL  缺字 %d 个，空位图 %d 个\n", missing, blank);
    for (int i = 0; i < nm; i++) {
        printf("  U+%04X\n", (unsigned)first_missing[i]);
    }
    return 1;
}
