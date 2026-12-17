#include "epub_reader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "miniz.h"
#include <new>
#include "JPEGDEC.h"

#define MAX_PAGES 1024
#define MAX_ITEMS 1024
#define MAX_PATH_LEN 160

static mz_zip_archive s_zip;
static bool s_zip_open = false;
static char (*s_pages)[MAX_PATH_LEN] = NULL; /* PSRAM 页图路径表 */
static int s_page_count = 0;
static bool s_rtl = false;
static uint16_t *s_fb = NULL;      /* 320x424 RGB565 PSRAM */
static uint8_t *s_img_buf = NULL;  /* 压缩页图缓冲 PSRAM */
static size_t s_img_cap = 0;
static JPEGDEC *s_jpg = NULL;

static void *ps_alloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = malloc(n);
    }
    return p;
}

/* ---- miniz 自定义分配：zip 状态一律放 PSRAM ---- */
static void *mz_alloc_cb(void *opaque, size_t items, size_t size)
{
    (void)opaque;
    return heap_caps_malloc(items * size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
static void mz_free_cb(void *opaque, void *p)
{
    (void)opaque;
    if (p != NULL) {
        heap_caps_free(p);
    }
}
static void *mz_realloc_cb(void *opaque, void *p, size_t items, size_t size)
{
    (void)opaque;
    return heap_caps_realloc(p, items * size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static bool ends_with_ci(const char *s, const char *suf)
{
    size_t n = strlen(s);
    size_t m = strlen(suf);
    if (m > n) {
        return false;
    }
    for (size_t i = 0; i < m; i++) {
        char a = s[n - m + i];
        char b = suf[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

/* 在 [start, end) 之间找 attr="value"，写进 out。 */
static bool find_attr(const char *start, const char *end, const char *attr, char *out, size_t cap)
{
    size_t alen = strlen(attr);
    const char *p = start;
    while (p < end) {
        const char *hit = strstr(p, attr);
        if (hit == NULL || hit >= end) {
            return false;
        }
        const char *q = hit - 1;
        if (q < start || (*q != ' ' && *q != '	' && *q != 10 && *q != 13)) {
            p = hit + alen;
            continue;
        }
        const char *v = hit + alen;
        while (v < end && (*v == ' ' || *v == '=')) {
            v++;
        }
        if (v >= end || *v != '"') {
            p = hit + alen;
            continue;
        }
        v++;
        const char *e = strchr(v, '"');
        if (e == NULL || e >= end) {
            return false;
        }
        size_t n = (size_t)(e - v);
        if (n >= cap) n = cap - 1;
        memcpy(out, v, n);
        out[n] = 0;
        return true;
    }
    return false;
}

/*
 * 解压一个 ZIP 成员到 buf。
 *
 * 不能用 mz_zip_reader_extract_to_mem：它内部走的 to_callback 把
 * tinfl_decompressor（约 11KB）摆在**栈上**；而本模块在 UI 任务里调用
 * （任务栈 8192 字节）→ 一解压就栈溢出（真机表现：点开漫画立刻重启/打不开，
 * 但同一份文件在主机上（8MB 栈）能正常打开 225 页）。
 * 迭代器 API 的解压状态随 iterator 结构一起走 pZip->m_pAlloc（本模块指向 PSRAM），
 * 栈上只剩几十字节。
 */
static bool extract_member_to_buf(int idx, void *buf, size_t n)
{
    mz_zip_reader_extract_iter_state *it =
        mz_zip_reader_extract_iter_new(&s_zip, (mz_uint)idx, 0);
    if (it == NULL) {
        return false;
    }
    uint8_t *out = (uint8_t *)buf;
    size_t done = 0;
    while (done < n) {
        size_t got = mz_zip_reader_extract_iter_read(it, out + done, n - done);
        if (got == 0) {
            break;
        }
        done += got;
    }
    bool ok = mz_zip_reader_extract_iter_free(it);
    return ok && done == n;
}

static uint8_t *read_member(const char *name, size_t *out_len)
{
    int idx = mz_zip_reader_locate_file(&s_zip, name, NULL, 0);
    if (idx < 0) {
        return NULL;
    }
    mz_zip_archive_file_stat st;
    if (!mz_zip_reader_file_stat(&s_zip, idx, &st)) {
        return NULL;
    }
    size_t n = (size_t)st.m_uncomp_size;
    uint8_t *buf = (uint8_t *)ps_alloc(n + 1);
    if (buf == NULL) {
        return NULL;
    }
    if (!extract_member_to_buf(idx, buf, n)) {
        heap_caps_free(buf);
        return NULL;
    }
    buf[n] = 0;
    if (out_len != NULL) {
        *out_len = n;
    }
    return buf;
}

static void resolve_rel(const char *base_dir, const char *rel, char *out, size_t cap)
{
    char tmp[MAX_PATH_LEN * 2];
    if (rel[0] == '/') {
        snprintf(tmp, sizeof tmp, "%s", rel + 1);
    } else if (base_dir != NULL && base_dir[0] != 0) {
        snprintf(tmp, sizeof tmp, "%s/%s", base_dir, rel);
    } else {
        snprintf(tmp, sizeof tmp, "%s", rel);
    }
    /* 归一化 . 和 .. 段 */
    char parts[24][48];
    int n = 0;
    char *save = NULL;
    char *tok = strtok_r(tmp, "/", &save);
    while (tok != NULL && n < 24) {
        if (strcmp(tok, ".") == 0 || tok[0] == 0) {
            /* skip */
        } else if (strcmp(tok, "..") == 0) {
            if (n > 0) n--;
        } else {
            snprintf(parts[n], sizeof parts[n], "%s", tok);
            n++;
        }
        tok = strtok_r(NULL, "/", &save);
    }
    out[0] = 0;
    size_t used = 0;
    for (int i = 0; i < n; i++) {
        int k = snprintf(out + used, cap - used, "%s%s", (i > 0) ? "/" : "", parts[i]);
        if (k <= 0 || (size_t)k >= cap - used) break;
        used += (size_t)k;
    }
}

static void dir_of(const char *path, char *out, size_t cap)
{
    const char *slash = strrchr(path, '/');
    if (slash == NULL) {
        out[0] = 0;
        return;
    }
    size_t n = (size_t)(slash - path);
    if (n >= cap) n = cap - 1;
    memcpy(out, path, n);
    out[n] = 0;
}

static int draw_mcus(JPEGDRAW *d)
{
    if (s_fb == NULL) {
        return 0;
    }
    for (int row = 0; row < d->iHeight; row++) {
        int y = d->y + row;
        if (y < 0 || y >= EPUB_PAGE_H) {
            continue;
        }
        int x = d->x;
        int w = d->iWidth;
        if (x < 0) {
            w += x;
            x = 0;
        }
        if (x + w > EPUB_PAGE_W) {
            w = EPUB_PAGE_W - x;
        }
        if (w <= 0) {
            continue;
        }
        memcpy(&s_fb[y * EPUB_PAGE_W + x], &d->pPixels[row * d->iWidth], (size_t)w * 2u);
    }
    return 1;
}

static void fb_fill(uint16_t color)
{
    if (s_fb == NULL) {
        return;
    }
    for (int i = 0; i < EPUB_PAGE_W * EPUB_PAGE_H; i++) {
        s_fb[i] = color;
    }
}

static bool ensure_fb(void)
{
    if (s_fb == NULL) {
        s_fb = (uint16_t *)ps_alloc((size_t)EPUB_PAGE_W * EPUB_PAGE_H * 2u);
    }
    return s_fb != NULL;
}

static bool ensure_jpeg(void)
{
    if (s_jpg == NULL) {
        void *p = ps_alloc(sizeof(JPEGDEC));
        if (p != NULL) {
            s_jpg = new (p) JPEGDEC();
        }
    }
    return s_jpg != NULL;
}

bool epub_open(const char *path)
{
    epub_close();
    if (path == NULL || path[0] == 0) {
        return false;
    }
    if (!ensure_fb()) {
        return false;
    }
    fb_fill(0x0000);
    if (!ensure_jpeg()) {
        return false;
    }

    char vfs[192];
    #ifndef EPUB_VFS_PREFIX
#define EPUB_VFS_PREFIX "/sdcard"
#endif
    snprintf(vfs, sizeof vfs, "%s%s", EPUB_VFS_PREFIX, path);
    memset(&s_zip, 0, sizeof s_zip);
    s_zip.m_pAlloc = mz_alloc_cb;
    s_zip.m_pFree = mz_free_cb;
    s_zip.m_pRealloc = mz_realloc_cb;
    if (!mz_zip_reader_init_file(&s_zip, vfs, 0)) {
        return false;
    }
    s_zip_open = true;

    char opf_path[MAX_PATH_LEN] = { 0 };
    {
        size_t n = 0;
        uint8_t *c = read_member("META-INF/container.xml", &n);
        if (c == NULL) {
            epub_close();
            return false;
        }
        const char *s = (const char *)c;
        if (!find_attr(s, s + n, "full-path", opf_path, sizeof opf_path)) {
            free(c);
            epub_close();
            return false;
        }
        free(c);
    }

    size_t opf_len = 0;
    uint8_t *opf = read_member(opf_path, &opf_len);
    if (opf == NULL) {
        epub_close();
        return false;
    }
    const char *s = (const char *)opf;
    const char *send = s + opf_len;

    const char *sp = strstr(s, "<spine");
    if (sp != NULL && sp < send) {
        const char *spe = strstr(sp, ">");
        char dir[24] = { 0 };
        if (spe != NULL && find_attr(sp, spe, "page-progression-direction", dir, sizeof dir)) {
            s_rtl = (strcmp(dir, "rtl") == 0);
        }
    }

    char (*ids)[32] = (char (*)[32])ps_alloc((size_t)MAX_ITEMS * 32u);
    char (*hrefs)[MAX_PATH_LEN] = (char (*)[MAX_PATH_LEN])ps_alloc((size_t)MAX_ITEMS * MAX_PATH_LEN);
    int n_items = 0;
    if (ids == NULL || hrefs == NULL) {
        free(ids); free(hrefs); free(opf);
        epub_close();
        return false;
    }
    const char *man = strstr(s, "<manifest");
    const char *mane = strstr(s, "</manifest>");
    if (man == NULL || mane == NULL || mane > send) {
        free(ids); free(hrefs); free(opf);
        epub_close();
        return false;
    }
    const char *p = man;
    while (n_items < MAX_ITEMS) {
        const char *it = strstr(p, "<item ");
        if (it == NULL || it >= mane) break;
        const char *ite = strchr(it, '>');
        if (ite == NULL) break;
        char id[32] = { 0 };
        char href[MAX_PATH_LEN] = { 0 };
        if (find_attr(it, ite, "id", id, sizeof id) &&
            find_attr(it, ite, "href", href, sizeof href)) {
            snprintf(ids[n_items], 32, "%s", id);
            snprintf(hrefs[n_items], MAX_PATH_LEN, "%s", href);
            n_items++;
        }
        p = ite + 1;
    }

    /* spine idref 顺序 → href → 页图路径 */
    s_pages = (char (*)[MAX_PATH_LEN])ps_alloc((size_t)MAX_PAGES * MAX_PATH_LEN);
    s_page_count = 0;
    if (s_pages == NULL) {
        free(ids); free(hrefs); free(opf);
        epub_close();
        return false;
    }
    char opf_dir[MAX_PATH_LEN] = { 0 };
    dir_of(opf_path, opf_dir, sizeof opf_dir);

    if (sp != NULL && sp < send) {
        const char *spine_end = strstr(sp, "</spine>");
        if (spine_end == NULL) spine_end = send;
        const char *q = sp;
        while (s_page_count < MAX_PAGES) {
            const char *ir = strstr(q, "<itemref");
            if (ir == NULL || ir >= spine_end) break;
            const char *ire = strchr(ir, '>');
            if (ire == NULL) break;
            char idref[32] = { 0 };
            if (find_attr(ir, ire, "idref", idref, sizeof idref)) {
                for (int i = 0; i < n_items; i++) {
                    if (strcmp(ids[i], idref) == 0) {
                        const char *href = hrefs[i];
                        if (ends_with_ci(href, ".jpg") || ends_with_ci(href, ".jpeg") ||
                            ends_with_ci(href, ".png")) {
                            char resolved[MAX_PATH_LEN] = { 0 };
                            resolve_rel(opf_dir, href, resolved, sizeof resolved);
                            snprintf(s_pages[s_page_count], MAX_PATH_LEN, "%s", resolved);
                            s_page_count++;
                        } else {
                            /* XHTML 页面：找里面的第一张 <img src> / <image href> */
                            char page_path[MAX_PATH_LEN] = { 0 };
                            resolve_rel(opf_dir, href, page_path, sizeof page_path);
                            size_t pn = 0;
                            uint8_t *pt = read_member(page_path, &pn);
                            if (pt != NULL) {
                                const char *ps2 = (const char *)pt;
                                const char *img = strstr(ps2, "<img");
                                char img_src[MAX_PATH_LEN] = { 0 };
                                bool got = false;
                                if (img != NULL) {
                                    const char *ige = strchr(img, '>');
                                    if (ige != NULL) {
                                        got = find_attr(img, ige, "src", img_src, sizeof img_src);
                                    }
                                }
                                if (!got) {
                                    const char *iv = strstr(ps2, "<image");
                                    if (iv != NULL) {
                                        const char *ive = strchr(iv, '>');
                                        if (ive != NULL && find_attr(iv, ive, "href", img_src, sizeof img_src)) {
                                            got = true;
                                        }
                                    }
                                }
                                if (got) {
                                    char pdir[MAX_PATH_LEN] = { 0 };
                                    dir_of(page_path, pdir, sizeof pdir);
                                    char resolved[MAX_PATH_LEN] = { 0 };
                                    resolve_rel(pdir, img_src, resolved, sizeof resolved);
                                    snprintf(s_pages[s_page_count], MAX_PATH_LEN, "%s", resolved);
                                    s_page_count++;
                                }
                                free(pt);
                            }
                        }
                        break;
                    }
                }
            }
            q = ire + 1;
        }
    }
    free(ids);
    free(hrefs);
    free(opf);
    if (s_page_count == 0) {
        epub_close();
        return false;
    }
    return true;
}


bool epub_render_page(int index)
{
    if (!ensure_fb()) {
        return false;
    }
    fb_fill(0x0000);
    if (index < 0 || index >= s_page_count || s_pages == NULL) {
        return false;
    }
    const char *name = s_pages[index];
    bool is_jpg = ends_with_ci(name, ".jpg") || ends_with_ci(name, ".jpeg");
    if (!is_jpg) {
        fb_fill(0xFFFF); /* PNG/其他：占位白页 */
        return false;
    }
    int idx = mz_zip_reader_locate_file(&s_zip, name, NULL, 0);
    if (idx < 0) {
        fb_fill(0xFFFF);
        return false;
    }
    mz_zip_archive_file_stat st;
    if (!mz_zip_reader_file_stat(&s_zip, idx, &st)) {
        fb_fill(0xFFFF);
        return false;
    }
    size_t n = (size_t)st.m_uncomp_size;
    if (n == 0) {
        fb_fill(0xFFFF);
        return false;
    }
    if (s_img_cap < n + 1) {
        uint8_t *nb = (uint8_t *)ps_alloc(n + 1);
        if (nb == NULL) {
            fb_fill(0xFFFF);
            return false;
        }
        if (s_img_buf != NULL) {
            free(s_img_buf);
        }
        s_img_buf = nb;
        s_img_cap = n + 1;
    }
    if (!extract_member_to_buf(idx, s_img_buf, n)) {
        fb_fill(0xFFFF);
        return false;
    }
    if (!ensure_jpeg()) {
        fb_fill(0xFFFF);
        return false;
    }
    JPEGDEC *j = s_jpg;
    if (!j->openRAM(s_img_buf, (int)n, draw_mcus)) {
        fb_fill(0xFFFF);
        return false;
    }
    int iw = j->getWidth();
    int ih = j->getHeight();
    int scale = 1;
    int options = 0;
    if (iw > EPUB_PAGE_W || ih > EPUB_PAGE_H) {
        if (iw / 2 <= EPUB_PAGE_W && ih / 2 <= EPUB_PAGE_H) {
            scale = 2;
            options = JPEG_SCALE_HALF;
        } else if (iw / 4 <= EPUB_PAGE_W && ih / 4 <= EPUB_PAGE_H) {
            scale = 4;
            options = JPEG_SCALE_QUARTER;
        } else {
            scale = 8;
            options = JPEG_SCALE_EIGHTH;
        }
    }
    int dw = iw / scale;
    int dh = ih / scale;
    int x0 = (EPUB_PAGE_W - dw) / 2;
    int y0 = (EPUB_PAGE_H - dh) / 2;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    j->setPixelType(RGB565_BIG_ENDIAN);
    int ok = j->decode(x0, y0, options);
    j->close();
    return ok != 0;
}
void epub_close(void)
{
    if (s_zip_open) {
        mz_zip_reader_end(&s_zip);
        s_zip_open = false;
    }
    if (s_pages != NULL) {
        free(s_pages);
        s_pages = NULL;
    }
    s_page_count = 0;
}

int epub_page_count(void) { return s_page_count; }
bool epub_is_rtl(void) { return s_rtl; }
const uint16_t *epub_framebuffer(void) { return s_fb; }
