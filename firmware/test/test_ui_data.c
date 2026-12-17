/**
 * test_ui_data.c —— UI 数据读取层的**主机侧**单元测试（纯 C）
 *
 * 覆盖 doc/07 §3 的两条硬约束：
 *   1. UTF-8 边界对齐（多字节字符绝不切坏）；
 *   2. 正文排版折行与向前翻页回溯。
 * 以及 doc/04 §3.2 的课表解析规则（单双周 / 调课 / 节假日 / 周末）。
 *
 * 这一层不碰 TF 卡：这里只测**纯逻辑**（解析 + 排版 + 边界），
 * 读卡通道（请求/应答）在固件里跑，host 侧只保证算法正确。
 *
 * 编译（在 firmware/ 目录下）：
 *   gcc -Wall -Wextra -Werror -I include -I src test/test_ui_data.c src/ui/ui_data.c -o /tmp/test_ui_data
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui_data.h"

/* ============================================================
 * 主机侧的假后端
 *
 * 固件里 TF 卡由 task_storage 单线程串行化，UI 侧经队列请求/应答。
 * 这里给 host 测试塞一个**假存储任务**：队列收到请求就地应答，
 * 数据放在内存里的假 TF 卡上 —— 于是请求/应答通道本身也能被测到。
 * ============================================================ */
#include "storage_io.h"

/* --- 假 TF 卡 --- */
typedef struct {
    char path[72];
    char data[4096];
    uint32_t len;
    int used;
} fake_file_t;

#define FAKE_MAX_FILES 8
static fake_file_t g_files[FAKE_MAX_FILES];
static int g_fake_mounted = 1;

static fake_file_t *fake_find(const char *path)
{
    int i;
    for (i = 0; i < FAKE_MAX_FILES; i++) {
        if (g_files[i].used && strcmp(g_files[i].path, path) == 0) {
            return &g_files[i];
        }
    }
    return NULL;
}

static fake_file_t *fake_add(const char *path)
{
    int i;
    for (i = 0; i < FAKE_MAX_FILES; i++) {
        if (!g_files[i].used) {
            g_files[i].used = 1;
            snprintf(g_files[i].path, sizeof(g_files[i].path), "%s", path);
            g_files[i].len = 0;
            g_files[i].data[0] = '\0';
            return &g_files[i];
        }
    }
    return NULL;
}

/** 假存储任务：就地处理一条请求（等价固件里 task_storage 的 switch）。 */
static void fake_service(storage_req_t *req)
{
    storage_io_t *io = req->io;
    if (io == NULL) {
        return;
    }
    switch (req->op) {
    case 5: { /* 读文本 */
        fake_file_t *f = fake_find(req->path);
        if (f == NULL) {
            io->result = UI_DATA_ERR_NOT_FOUND;
            break;
        }
        uint32_t n = f->len;
        if (n > io->buf_cap - 1) {
            n = io->buf_cap - 1;
        }
        memcpy(io->buf, f->data, n);
        io->buf[n] = '\0';
        io->out_len = n;
        io->result = UI_DATA_OK;
        break;
    }
    case 6: { /* 读区间 */
        fake_file_t *f = fake_find(req->path);
        if (f == NULL) {
            io->result = UI_DATA_ERR_NOT_FOUND;
            break;
        }
        if (req->offset >= f->len) {
            io->out_len = 0;
            io->result = UI_DATA_ERR_IO; /* 固件里 EOF 也是 IO 错 */
            break;
        }
        uint32_t n = f->len - req->offset;
        if (n > io->buf_cap) {
            n = io->buf_cap;
        }
        memcpy(io->buf, f->data + req->offset, n);
        io->out_len = n;
        io->result = UI_DATA_OK;
        break;
    }
    case 8: { /* 文件大小 */
        fake_file_t *f = fake_find(req->path);
        if (f == NULL) {
            io->result = UI_DATA_ERR_NOT_FOUND;
            break;
        }
        io->out_size = f->len;
        io->result = UI_DATA_OK;
        break;
    }
    case 9: { /* 原子写 */
        fake_file_t *f = fake_find(req->path);
        if (f == NULL) {
            f = fake_add(req->path);
        }
        if (f == NULL) {
            io->result = UI_DATA_ERR_NO_SPACE;
            break;
        }
        uint32_t n = req->len;
        if (n > sizeof(f->data) - 1) {
            n = (uint32_t)sizeof(f->data) - 1;
        }
        memcpy(f->data, req->text, n);
        f->data[n] = '\0';
        f->len = n;
        io->result = UI_DATA_OK;
        break;
    }
    case 11: /* 是否挂载 */
        io->mounted = (uint8_t)(g_fake_mounted ? 1 : 0);
        io->result = UI_DATA_OK;
        break;
    default:
        io->result = UI_DATA_ERR_UNSUPPORTED;
        break;
    }
    /* 应答信号量必须给（等价固件里 task_storage 末尾的 xSemaphoreGive） */
    if (req->reply != NULL) {
        xSemaphoreGive(req->reply);
    }
}

/* --- FreeRTOS 假实现（固件里由 IDF 提供） --- */
typedef struct {
    int given;
} fake_sem_t;

static QueueHandle_t g_fake_queue = (QueueHandle_t)0x1;

QueueHandle_t hal_storage_req_queue(void)
{
    return g_fake_queue;
}

BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait)
{
    (void)q;
    (void)wait;
    if (item == NULL) {
        return pdFALSE;
    }
    fake_service((storage_req_t *)item);
    return pdTRUE;
}

BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait)
{
    (void)q;
    (void)item;
    (void)wait;
    return pdFALSE;
}

SemaphoreHandle_t xSemaphoreCreateBinary(void)
{
    fake_sem_t *s = (fake_sem_t *)calloc(1, sizeof(fake_sem_t));
    return (SemaphoreHandle_t)s;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    fake_sem_t *fs = (fake_sem_t *)s;
    if (fs != NULL) {
        fs->given = 1;
    }
    return pdTRUE;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t wait)
{
    (void)wait;
    fake_sem_t *fs = (fake_sem_t *)s;
    if (fs != NULL && fs->given) {
        fs->given = 0;
        return pdTRUE;
    }
    return pdFALSE;
}

void vSemaphoreDelete(SemaphoreHandle_t s)
{
    free(s);
}

static int g_fail = 0;
static int g_checks = 0;

#define CHECK(cond, ...)                                                      \
    do {                                                                      \
        g_checks++;                                                           \
        if (!(cond)) {                                                        \
            g_fail++;                                                         \
            printf("FAIL %s:%d ", __FILE__, __LINE__);                       \
            printf(__VA_ARGS__);                                              \
            printf("\n");                                                     \
        }                                                                     \
    } while (0)

/* ---------- UTF-8 边界 ---------- */

static void test_utf8_align(void)
{
    /* "中" = E4 B8 AD（三字节），"𠮷" = F0 A0 AE B7（四字节） */
    const uint8_t buf[] = {
        'a', 0xE4, 0xB8, 0xAD, 'b', 0xF0, 0xA0, 0xAE, 0xB7, 'c'
    };
    uint32_t len = (uint32_t)sizeof(buf);

    /* 落在 '中' 的中间字节上 -> 向前对齐到下一个字符首字节 */
    CHECK(ui_data_utf8_align_forward(buf, len, 2) == 4, "forward(2) 应为 4");
    /* 落在 4 字节字符的中间 -> 向前对齐 */
    CHECK(ui_data_utf8_align_forward(buf, len, 7) == 9, "forward(7) 应为 9");
    /* 本来就在首字节 -> 不动 */
    CHECK(ui_data_utf8_align_forward(buf, len, 1) == 1, "forward(1) 应为 1");

    /* 向后对齐：落在中间字节 -> 退回该字符首字节 */
    CHECK(ui_data_utf8_align_backward(buf, len, 3) == 1, "backward(3) 应为 1");
    CHECK(ui_data_utf8_align_backward(buf, len, 8) == 5, "backward(8) 应为 5");
    CHECK(ui_data_utf8_align_backward(buf, len, 0) == 0, "backward(0) 应为 0");
}

/* ---------- 排版折行 ---------- */

static void test_layout(void)
{
    /* 30 个全角汉字：每字 2 单位，一行装 UI_DATA_LINE_UNITS/2 个字 */
    const char *text =
        "一二三四五六七八九十一二三四五六七八九十"
        "一二三四五六七八九十";
    uint32_t consumed = 0;
    int lines = 0;
    char out[256];
    int per_line = UI_DATA_LINE_UNITS / 2;      /* 一行几个全角字 */
    int expect_lines = (30 + per_line - 1) / per_line;

    CHECK(ui_data_layout_page((const uint8_t *)text, (uint32_t)strlen(text), &consumed,
                               &lines, out, (uint32_t)sizeof(out)) == UI_DATA_OK,
          "layout 应成功");

    /* 折成若干行：第一行 per_line 字，剩下的进第二行 */
    CHECK(lines == expect_lines, "应折成 %d 行，实际 %d", expect_lines, lines);
    /* 两行合计 30 字 × 3 字节 = 90 字节 */
    CHECK(consumed == 90, "本页应消耗 90 字节，实际 %u", (unsigned)consumed);

    /* 折行点必须落在字符边界：第 per_line 个字后是换行 */
    CHECK((uint8_t)out[per_line * 3] == (uint8_t)'\n', "第 %d 字后应为换行", per_line);

    /* 空输入 */
    CHECK(ui_data_layout_page((const uint8_t *)"", 0, &consumed, &lines, out,
                               (uint32_t)sizeof(out)) == UI_DATA_OK,
          "空输入应成功");
    CHECK(lines == 0, "空输入 0 行");
    CHECK(consumed == 0, "空输入消耗 0 字节");
}

/** 折行不得把多字节字符切坏：把一页的输出再对齐一次应不变。 */
static void test_layout_no_split(void)
{
    const char *text = "中文中文中文中文中文中文中文中文中文中文";
    uint32_t consumed = 0;
    int lines = 0;
    char out[256];
    CHECK(ui_data_layout_page((const uint8_t *)text, (uint32_t)strlen(text), &consumed,
                               &lines, out, (uint32_t)sizeof(out)) == UI_DATA_OK,
          "layout 应成功");
    /* consumed 必须是完整字符的整数倍 */
    CHECK(consumed % 3 == 0, "消耗字节数应为 3 的倍数，实际 %u", (unsigned)consumed);
}

/* ---------- 向前翻页回溯 ---------- */

/** 往假 TF 卡里塞一个文件（字节内容）。 */
static int fake_put(const char *path, const uint8_t *data, uint32_t len)
{
    fake_file_t *f = fake_find(path);
    if (f == NULL) {
        f = fake_add(path);
    }
    if (f == NULL) {
        return -1;
    }
    if (len > sizeof(f->data) - 1) {
        len = (uint32_t)sizeof(f->data) - 1;
    }
    memcpy(f->data, data, len);
    f->len = len;
    return 0;
}

/**
 * 走一遍 layout，把各页起点收集起来。
 * 页步长随内容混排而变（doc/07 §3.3：14 行 × 38 半角单位），**不能硬编码**。
 */
static uint32_t collect_page_starts(const uint8_t *text, uint32_t len, uint32_t *starts,
                                    uint32_t max_starts)
{
    uint32_t n = 0;
    uint32_t offset = 0;
    while (offset < len && n < max_starts) {
        uint32_t consumed = 0;
        int lines = 0;
        char out[2048];
        if (ui_data_layout_page(text + offset, len - offset, &consumed, &lines, out,
                                (uint32_t)sizeof(out)) != UI_DATA_OK) {
            break;
        }
        if (consumed == 0) {
            break;
        }
        starts[n++] = offset;
        offset += consumed;
    }
    return n;
}

static void test_prev_start(void)
{
    /* 一页容量 = UI_DATA_PAGE_LINES 行 × (UI_DATA_LINE_UNITS/2) 个全角字。
     * 正文取**4 页**的量（容量变了也照样跨 4 页 —— 断言与版面规格解耦）。
     * 页起点不硬编码，用 layout 前向走一遍反推。
     * "中" = E4 B8 AD（三字节），直接写字节避免多字符常量。 */
    static const uint8_t han[3] = { 0xE4, 0xB8, 0xAD };
    int per_page = UI_DATA_PAGE_LINES * (UI_DATA_LINE_UNITS / 2);
    int n_chars = per_page * 4;
    uint8_t text[24000];
    int i;
    for (i = 0; i < n_chars; i++) {
        memcpy(text + i * 3, han, 3);
    }
    uint32_t len = (uint32_t)n_chars * 3;

    uint32_t starts[16];
    uint32_t pages = collect_page_starts(text, len, starts, 16);
    CHECK(pages >= 4, "长文本应至少 4 页，实际 %u", (unsigned)pages);
    CHECK(starts[0] == 0, "第一页起点应为 0");

    /* 不变量 ①：一页消耗不得超过单次读缓冲（doc/07 §3） */
    for (i = 1; i < (int)pages; i++) {
        uint32_t consumed = 0;
        int lines = 0;
        char out[2048];
        uint32_t off = starts[i - 1];
        CHECK(ui_data_layout_page(text + off, len - off, &consumed, &lines, out,
                                  (uint32_t)sizeof(out)) == UI_DATA_OK,
              "第 %d 页 layout 应成功", i);
        CHECK(consumed <= UI_DATA_PAGE_BYTES,
              "第 %d 页消耗 %u 超过读缓冲 %d", i, (unsigned)consumed,
              (int)UI_DATA_PAGE_BYTES);
        CHECK(consumed % 3 == 0, "第 %d 页消耗应为 3 的倍数，实际 %u", i,
              (unsigned)consumed);
    }

    /* 不变量 ②：页起点必须落在 UTF-8 字符首字节上（多字节字符不被切坏） */
    for (i = 0; i < (int)pages; i++) {
        CHECK((text[starts[i]] & 0xC0) != 0x80,
              "第 %d 页起点 %u 落在字符中间", i + 1, (unsigned)starts[i]);
    }
}

/** 端到端：读卡版的 prev_page_offset 必须给出**真页起点**（不是近似值）。 */
static void test_prev_page_offset_real(void)
{
    static const uint8_t han[3] = { 0xE4, 0xB8, 0xAD };
    int per_page = UI_DATA_PAGE_LINES * (UI_DATA_LINE_UNITS / 2);
    int n_chars = per_page * 4;
    uint8_t text[24000];
    const char *path = "/books/prev.txt";
    int i;
    for (i = 0; i < n_chars; i++) {
        memcpy(text + i * 3, han, 3);
    }
    uint32_t len = (uint32_t)n_chars * 3;
    CHECK(fake_put(path, text, len) == 0, "假卡应能写入测试书");

    uint32_t starts[16];
    uint32_t pages = collect_page_starts(text, len, starts, 16);
    CHECK(pages >= 4, "长文本应至少 4 页，实际 %u", (unsigned)pages);

    for (i = 1; i < (int)pages; i++) {
        uint32_t prev = 999;
        CHECK(ui_data_prev_page_offset(path, starts[i], &prev) == UI_DATA_OK,
              "第 %d 页 prev_page_offset 应成功", i);
        CHECK(prev == starts[i - 1],
              "第 %d 页往前应是 %u，实际 %u", i, (unsigned)starts[i - 1],
              (unsigned)prev);
    }

    /* 第一页往前应是 0 */
    uint32_t prev = 999;
    CHECK(ui_data_prev_page_offset(path, 0, &prev) == UI_DATA_OK, "首页 prev 应成功");
    CHECK(prev == 0, "首页往前应是 0，实际 %u", (unsigned)prev);

    /* 混排内容（半角+全角）下页边界同样必须精确 */
    {
        /* 每个混排单元 = 1 个半角 + 1 个全角 = 3 单位；一行能放下
         * UI_DATA_LINE_UNITS/3 个单元（不足一个单元的余量放不下），取两页的量。 */
        int n_mix = ((UI_DATA_LINE_UNITS / 3) * UI_DATA_PAGE_LINES) * 2;
        uint8_t mix[12000];
        uint32_t m = 0;
        for (i = 0; i < n_mix; i++) {
            mix[m++] = 'A';
            memcpy(mix + m, han, 3);
            m += 3;
        }
        CHECK(fake_put("/books/mix.txt", mix, m) == 0, "假卡应能写入混排书");
        uint32_t mstarts[16];
        uint32_t mpages = collect_page_starts(mix, m, mstarts, 16);
        CHECK(mpages >= 2, "混排文本应至少 2 页，实际 %u", (unsigned)mpages);
        for (i = 1; i < (int)mpages; i++) {
            uint32_t mp = 999;
            CHECK(ui_data_prev_page_offset("/books/mix.txt", mstarts[i], &mp) == UI_DATA_OK,
                  "混排第 %d 页 prev 应成功", i);
            CHECK(mp == mstarts[i - 1],
                  "混排第 %d 页往前应是 %u，实际 %u", i, (unsigned)mstarts[i - 1],
                  (unsigned)mp);
        }
    }
}

/* ---------- 课表解析（doc/04 §3.2） ---------- */

static const char *kSchedule =
    "{"
    "\"schema_version\": 1,"
    "\"semester_start_date\": \"2026-09-01\","
    "\"weekend\": [6, 7],"
    "\"holidays\": [\"2026-11-26\"],"
    "\"period_times\": ["
    "{\"period\": 1, \"start\": \"08:00\", \"end\": \"08:45\"},"
    "{\"period\": 2, \"start\": \"08:55\", \"end\": \"09:40\"}"
    "],"
    "\"days\": {"
    "\"3\": ["
    "{\"period\": 1, \"subject\": \"语文\", \"week_type\": \"ALL\"},"
    "{\"period\": 2, \"subject\": \"数学\", \"week_type\": \"ODD\"}"
    "]"
    "},"
    "\"override_days\": {"
    "\"2026-11-25\": ["
    "{\"period\": 1, \"subject\": \"物理实验\", \"week_type\": \"ALL\"}"
    "]"
    "}"
    "}";

static void test_schedule(void)
{
    ui_data_lesson_t lessons[8];
    uint32_t count = 0;

    /* 2026-11-25 是周三，且有调课表 -> 取 override_days */
    ui_data_date_t d = { 2026, 11, 25 };
    CHECK(ui_data_parse_schedule(kSchedule, strlen(kSchedule), &d, lessons, 8, &count) == UI_DATA_OK,
          "解析调课日应成功");
    CHECK(count == 1, "调课日应有 1 节课，实际 %u", (unsigned)count);
    if (count == 1) {
        CHECK(strcmp(lessons[0].subject, "物理实验") == 0, "科目应为物理实验，实际 %s",
              lessons[0].subject);
        CHECK(strcmp(lessons[0].start, "08:00") == 0, "开始时间应为 08:00，实际 %s",
              lessons[0].start);
    }

    /* 2026-12-02 是周三（两周后）-> 取 days，ODD 的数学按教学周奇偶过滤 */
    ui_data_date_t d2 = { 2026, 12, 2 };
    count = 0;
    CHECK(ui_data_parse_schedule(kSchedule, strlen(kSchedule), &d2, lessons, 8, &count) == UI_DATA_OK,
          "解析普通周三应成功");
    /* semester 2026-09-01 到 2026-12-02 共 92 天 -> 第 14 周（偶数周）-> ODD 课被过滤 */
    CHECK(count == 1, "偶数周应只剩 1 节（ODD 被过滤），实际 %u", (unsigned)count);
    if (count == 1) {
        CHECK(strcmp(lessons[0].subject, "语文") == 0, "科目应为语文，实际 %s", lessons[0].subject);
    }

    /* 2026-11-26 是周四且在 holidays 里 -> 休息日 */
    ui_data_date_t d3 = { 2026, 11, 26 };
    count = 0;
    CHECK(ui_data_parse_schedule(kSchedule, strlen(kSchedule), &d3, lessons, 8, &count) == UI_DATA_OK,
          "解析节假日应成功");
    CHECK(count == 0, "节假日应 0 节课，实际 %u", (unsigned)count);

    /* 2026-11-28 是周六，但 days 里没有周六的课 -> 0 节（不再靠 weekend 拦） */
    ui_data_date_t d4 = { 2026, 11, 28 };
    count = 0;
    CHECK(ui_data_parse_schedule(kSchedule, strlen(kSchedule), &d4, lessons, 8, &count) == UI_DATA_OK,
          "解析周末应成功");
    CHECK(count == 0, "周末应 0 节课，实际 %u", (unsigned)count);
}

/*
 * 课表 `days` 的键：**数字星期**（"1"~"7"）是正规口径，
 * 但服务端历史文件 / AI 解析结果里出现过**中文星期**（"周三"）——
 * 两种都得认，否则设备永远查不到当天的课（首页那块就一直不显示）。
 */

/*
 * 周六日**可以排课**（2026-12-14）。
 *
 * 旧行为：`weekend: [6,7]` 直接把当天判成"休息日"并提前返回 ——
 * 周六日就算排了课也永远不显示。现在不再按星期几拦，
 * 某天有没有课只看 `days` 里有没有条目。
 */
static void test_schedule_weekend_arrangeable(void)
{
    static const char kSat[] =
        "{"
        "\"weekend\": [6, 7],"
        "\"days\": {"
        "\"6\": [ {\"period\": 1, \"subject\": \"体育\"} ],"
        "\"7\": [ {\"period\": 2, \"subject\": \"自习\"} ]"
        "}"
        "}";
    ui_data_lesson_t lessons[8];
    uint32_t count = 0;

    ui_data_date_t sat = { 2026, 12, 5 };   /* 周六 */
    CHECK(ui_data_parse_schedule(kSat, strlen(kSat), &sat, lessons, 8, &count) == UI_DATA_OK,
          "解析周六应成功");
    CHECK(count == 1, "周六排了课就该显示 1 节，实际 %u", (unsigned)count);
    if (count == 1) {
        CHECK(strcmp(lessons[0].subject, "体育") == 0, "周六科目应为体育，实际 %s", lessons[0].subject);
    }

    ui_data_date_t sun = { 2026, 12, 6 };   /* 周日 */
    count = 0;
    CHECK(ui_data_parse_schedule(kSat, strlen(kSat), &sun, lessons, 8, &count) == UI_DATA_OK,
          "解析周日应成功");
    CHECK(count == 1, "周日排了课就该显示 1 节，实际 %u", (unsigned)count);

    /* 没课的那天：仍返回 OK + 0 节 —— 首页据此显示「今日休息」 */
    ui_data_date_t mon = { 2026, 12, 7 };
    count = 0;
    CHECK(ui_data_parse_schedule(kSat, strlen(kSat), &mon, lessons, 8, &count) == UI_DATA_OK,
          "没课的日子也应返回 OK");
    CHECK(count == 0, "没课的日子应为 0 节，实际 %u", (unsigned)count);
}
static void test_schedule_day_key_forms(void)
{
    ui_data_lesson_t lessons[8];
    uint32_t count = 0;

    /* 中文键：2026-12-02 是周三（weekday=3） */
    static const char *kCnDays =
        "{\"semester_start_date\": \"2026-09-01\","
        "\"weekend\": [6, 7],\"holidays\": [],"
        "\"period_times\": [],"
        "\"days\": {\"周三\": ["
        "{\"period\": 1, \"subject\": \"化学\", \"week_type\": \"ALL\"}]}}";
    ui_data_date_t d = { 2026, 12, 2 };
    count = 0;
    CHECK(ui_data_parse_schedule(kCnDays, strlen(kCnDays), &d, lessons, 8, &count) == UI_DATA_OK,
          "解析中文星期键的课表应成功");
    CHECK(count == 1, "中文星期键应查到 1 节课，实际 %u", (unsigned)count);
    if (count == 1) {
        CHECK(strcmp(lessons[0].subject, "化学") == 0,
              "中文星期键的科目应为化学，实际 %s", lessons[0].subject);
    }

    /* 数字键：正规口径仍然要能查（别被中文兜底带坏） */
    static const char *kNumDays =
        "{\"semester_start_date\": \"2026-09-01\","
        "\"weekend\": [6, 7],\"holidays\": [],"
        "\"period_times\": [],"
        "\"days\": {\"3\": ["
        "{\"period\": 1, \"subject\": \"生物\", \"week_type\": \"ALL\"}]}}";
    count = 0;
    CHECK(ui_data_parse_schedule(kNumDays, strlen(kNumDays), &d, lessons, 8, &count) == UI_DATA_OK,
          "解析数字星期键的课表应成功");
    CHECK(count == 1, "数字星期键应查到 1 节课，实际 %u", (unsigned)count);
    if (count == 1) {
        CHECK(strcmp(lessons[0].subject, "生物") == 0,
              "数字星期键的科目应为生物，实际 %s", lessons[0].subject);
    }

    /* 中文键但那天没课（周三键、查周四）→ 0 节，不是报错 */
    ui_data_date_t d2 = { 2026, 12, 3 };   /* 周四 */
    count = 0;
    CHECK(ui_data_parse_schedule(kCnDays, strlen(kCnDays), &d2, lessons, 8, &count) == UI_DATA_OK,
          "中文星期键查别的日子也应成功");
    CHECK(count == 0, "没排课的日子应 0 节课，实际 %u", (unsigned)count);
}

/* ---------- 设置解析 ---------- */

static void test_settings(void)
{
    CHECK(ui_data_parse_focus_minutes("{\"focus_minutes\": 30}", 21, 25) == 30, "应解析出 30");
    CHECK(ui_data_parse_focus_minutes("{\"focus_minutes\": 30}", 21, 25) == 30, "应解析出 30");
    CHECK(ui_data_parse_focus_minutes("{}", 2, 25) == 25, "缺字段应回退默认");
    CHECK(ui_data_parse_focus_minutes("{\"focus_minutes\": 999}", 23, 25) == 60, "超上限应夹到 60");
    CHECK(ui_data_parse_focus_minutes("{\"focus_minutes\": 1}", 21, 25) == 5, "低于下限应夹到 5");
    CHECK(ui_data_parse_focus_minutes(NULL, 0, 25) == 25, "NULL 应回退默认");
}

/* ---------- 日期 ---------- */

static void test_date(void)
{
    ui_data_date_t d = { 0, 0, 0 };
    /* 不测「今天」（依赖主机时钟），只测接口不崩 */
    (void)ui_data_today(&d);
    (void)ui_data_today(NULL);
}

/* ---------- 城市读写（settings.json 的读-改-写） ---------- */

static void test_city(void)
{
    char city[64];

    /* 还没设置过城市时，读出来应是空串而不是报错 */
    memset(city, 'x', sizeof(city));
    CHECK(ui_data_city_get(city, sizeof(city)) == UI_DATA_OK, "未设置城市时读应成功");
    CHECK(city[0] == '\0', "未设置城市时应读到空串，实际 \"%s\"", city);

    /* 写入城市 */
    CHECK(ui_data_city_set("Shanghai") == UI_DATA_OK, "写城市应成功");
    memset(city, 0, sizeof(city));
    CHECK(ui_data_city_get(city, sizeof(city)) == UI_DATA_OK, "读回城市应成功");
    CHECK(strcmp(city, "Shanghai") == 0, "应读到 Shanghai，实际 \"%s\"", city);

    /* 读-改-写不能把别的字段弄丢（专注时长要保住） */
    int minutes = 0;
    CHECK(ui_data_focus_minutes_get(&minutes) == UI_DATA_OK, "读专注时长应成功");
    CHECK(minutes == 30, "写城市不应弄丢 focus_minutes，实际 %d", minutes);

    /* 改城市：专注时长仍在 */
    CHECK(ui_data_city_set("Beijing") == UI_DATA_OK, "改城市应成功");
    memset(city, 0, sizeof(city));
    CHECK(ui_data_city_get(city, sizeof(city)) == UI_DATA_OK, "读回新城市应成功");
    CHECK(strcmp(city, "Beijing") == 0, "应读到 Beijing，实际 \"%s\"", city);
    minutes = 0;
    CHECK(ui_data_focus_minutes_get(&minutes) == UI_DATA_OK, "读专注时长应成功");
    CHECK(minutes == 30, "改城市后 focus_minutes 应还在，实际 %d", minutes);

    /* 空城市要拒绝（不能把已有城市抹成空） */
    CHECK(ui_data_city_set("") == UI_DATA_ERR_INVALID, "空城市应被拒");
    CHECK(ui_data_city_set(NULL) == UI_DATA_ERR_INVALID, "NULL 城市应被拒");
    memset(city, 0, sizeof(city));
    CHECK(ui_data_city_get(city, sizeof(city)) == UI_DATA_OK, "读城市应成功");
    CHECK(strcmp(city, "Beijing") == 0, "被拒的写入不应改动原值，实际 \"%s\"", city);

    /* 参数不合法 */
    CHECK(ui_data_city_get(NULL, 10) == UI_DATA_ERR_INVALID, "NULL 缓冲应被拒");
    CHECK(ui_data_city_get(city, 0) == UI_DATA_ERR_INVALID, "零容量应被拒");
}

/* ---------- 城市行政区划码（F9-3：city_code 与 city 一起落盘） ---------- */

static void test_city_code(void)
{
    char city[64];
    char code[64];

    /* 还没设置过时：码也是空串，不是错误 */
    memset(code, 'x', sizeof(code));
    CHECK(ui_data_city_code_get(code, sizeof(code)) == UI_DATA_OK, "未设置城市时读码应成功");
    CHECK(code[0] == '\0', "未设置城市时应读到空码，实际 \"%s\"", code);

    /* 中文名 + 行政区划码一起写 */
    CHECK(ui_data_city_set_ex("石家庄", "1301") == UI_DATA_OK, "写城市+码应成功");
    memset(city, 0, sizeof(city));
    memset(code, 0, sizeof(code));
    CHECK(ui_data_city_get(city, sizeof(city)) == UI_DATA_OK, "读城市应成功");
    CHECK(strcmp(city, "石家庄") == 0, "应读到中文名，实际 \"%s\"", city);
    CHECK(ui_data_city_code_get(code, sizeof(code)) == UI_DATA_OK, "读码应成功");
    CHECK(strcmp(code, "1301") == 0, "应读到行政区划码，实际 \"%s\"", code);

    /* 读-改-写不能把别的字段弄丢（专注时长要保住） */
    int minutes = 0;
    CHECK(ui_data_focus_minutes_get(&minutes) == UI_DATA_OK, "读专注时长应成功");
    CHECK(minutes == 30, "写城市码不应弄丢 focus_minutes，实际 %d", minutes);

    /* 只改中文名（不传码）→ 旧码要保住 */
    CHECK(ui_data_city_set("唐山") == UI_DATA_OK, "只改城市名应成功");
    memset(code, 0, sizeof(code));
    CHECK(ui_data_city_code_get(code, sizeof(code)) == UI_DATA_OK, "读码应成功");
    CHECK(strcmp(code, "1301") == 0, "只改名字时旧码应保留，实际 \"%s\"", code);

    /* 台湾条目：码是 GeoNames 第三方 id，照原样存 */
    CHECK(ui_data_city_set_ex("台中市", "tw1665194") == UI_DATA_OK, "写台湾城市应成功");
    memset(code, 0, sizeof(code));
    CHECK(ui_data_city_code_get(code, sizeof(code)) == UI_DATA_OK, "读码应成功");
    CHECK(strcmp(code, "tw1665194") == 0, "台湾第三方 id 应照原样存，实际 \"%s\"", code);

    /* 参数不合法 */
    CHECK(ui_data_city_set_ex(NULL, "1301") == UI_DATA_ERR_INVALID, "NULL 城市应被拒");
    CHECK(ui_data_city_set_ex("", "1301") == UI_DATA_ERR_INVALID, "空城市应被拒");
    CHECK(ui_data_city_code_get(NULL, 10) == UI_DATA_ERR_INVALID, "NULL 缓冲应被拒");
    CHECK(ui_data_city_code_get(code, 0) == UI_DATA_ERR_INVALID, "零容量应被拒");
}

/* ---------- 天气缓存（离线兜底） ---------- */

static void test_weather_cache(void)
{
    char buf[256];
    uint32_t len = 0;

    /* 还没缓存过天气时，读应温和失败 */
    CHECK(ui_data_weather_cache_get(buf, sizeof(buf), &len) != UI_DATA_OK,
          "没有天气缓存时应失败而不是崩");

    /* 写入服务端下发的天气片段 */
    const char *frag = "{\"weather\":{\"temp\":8,\"text\":\"阴\"}}";
    CHECK(ui_data_weather_cache_set(frag, (uint32_t)strlen(frag)) == UI_DATA_OK,
          "写天气缓存应成功");

    memset(buf, 0, sizeof(buf));
    len = 0;
    CHECK(ui_data_weather_cache_get(buf, sizeof(buf), &len) == UI_DATA_OK, "读天气缓存应成功");
    CHECK(len == (uint32_t)strlen(frag), "长度应为 %u，实际 %u",
          (unsigned)strlen(frag), (unsigned)len);
    CHECK(strcmp(buf, frag) == 0, "内容应原样读回");

    /* 空内容要拒绝 */
    CHECK(ui_data_weather_cache_set(NULL, 4) == UI_DATA_ERR_INVALID, "NULL 内容应被拒");
    CHECK(ui_data_weather_cache_set(frag, 0) == UI_DATA_ERR_INVALID, "零长度应被拒");
    CHECK(ui_data_weather_cache_get(NULL, 10, &len) == UI_DATA_ERR_INVALID, "NULL 缓冲应被拒");
}

/* ---------- 段落首行缩进（中文排版） ---------- */

static void test_para_indent(void)
{
    /* 缩进串 = 9 个半角空格（阅读字库里没有全角空格 U+3000） */
    static const char *IND = "         ";
    char out[512];
    uint32_t consumed = 0;
    int lines = 0;

    /* ① 空行之后的非空行 = 段落首行 → 加缩进；空行本身不加 */
    {
        const char *body = "\n第一段\n\n第二段\n";
        ui_data_set_para_indent(IND);
        CHECK(ui_data_layout_page((const uint8_t *)body, (uint32_t)strlen(body),
                                   &consumed, &lines, out, sizeof(out)) == UI_DATA_OK,
              "排版应成功");
        CHECK(strncmp(out, "\n         第一段\n", 16) == 0,
              "空行之后的行应缩进，实际 [%s]", out);
        CHECK(strstr(out, "\n\n         第二段") != NULL,
              "第二段首行应缩进，实际 [%s]", out);
        /* 空行不能被缩进（否则段落之间会多出一行空白） */
        CHECK(strstr(out, "         \n") == NULL,
              "空行不应被缩进，实际 [%s]", out);
    }

    /* ② 源行的续行不缩进（只有段首那一条缩进） */
    {
        /* 一条很长的源行会被折成两条显示行 —— 只有第一条缩进 */
        char body[256];
        int n = snprintf(body, sizeof(body), "\n");
        for (int i = 0; i < 40; i++) {
            n += snprintf(body + n, sizeof(body) - (size_t)n, "字");
        }
        snprintf(body + n, sizeof(body) - (size_t)n, "\n");
        ui_data_set_para_indent(IND);
        CHECK(ui_data_layout_page((const uint8_t *)body, (uint32_t)strlen(body),
                                   &consumed, &lines, out, sizeof(out)) == UI_DATA_OK,
              "长行排版应成功");
        CHECK(lines >= 2, "长行应折成多行，实际 %d", lines);
        CHECK(strncmp(out, "\n         字字字", 16) == 0,
              "段首行应缩进，实际 [%s]", out);
        CHECK(strstr(out, "\n字字字") != NULL,
              "续行不应缩进，实际 [%s]", out);
    }

    /* ③ 缩进串为空 = 不缩进（行为不变） */
    {
        const char *body = "\n某段\n";
        ui_data_set_para_indent("");
        CHECK(ui_data_layout_page((const uint8_t *)body, (uint32_t)strlen(body),
                                   &consumed, &lines, out, sizeof(out)) == UI_DATA_OK,
              "排版应成功");
        CHECK(strcmp(out, "\n某段\n") == 0, "空缩进串不应改变文本，实际 [%s]", out);
    }

    /* ④ 缩进**不占行宽预算** —— 折行位置与不缩进时完全一致
       （页网格由折行位置决定，两套实现必须一致） */
    {
        const char *body = "\n0123456789012345678901234567890123456789\n";
        uint32_t c1 = 0, c2 = 0;
        int l1 = 0, l2 = 0;
        char o2[512];
        ui_data_set_para_indent(IND);
        (void)ui_data_layout_page((const uint8_t *)body, (uint32_t)strlen(body),
                                   &c1, &l1, out, sizeof(out));
        ui_data_set_para_indent("");
        (void)ui_data_layout_page((const uint8_t *)body, (uint32_t)strlen(body),
                                   &c2, &l2, o2, sizeof(o2));
        CHECK(c1 == c2, "缩进不应改变消耗字节数（%u vs %u）",
              (unsigned)c1, (unsigned)c2);
        CHECK(l1 == l2, "缩进不应改变行数（%d vs %d）", l1, l2);
    }

    ui_data_set_para_indent(NULL);
}

/* ---------- 标题行顶格（章节标题不缩进） ---------- */

static void test_no_indent_offsets(void)
{
    char out[512];
    uint32_t consumed = 0;
    int lines = 0;
    /* 正文：\n第 11 章\n\n正文开始\n  —— 第 11 章 从偏移 1 开始 */
    const char *body = "\n第 11 章\n\n正文开始\n";
    uint32_t title_off = 1;   /* "第" 的起始字节 */

    /* ① 不设例外 → 标题也按段落规则缩进 */
    ui_data_set_para_indent("         ");
    ui_data_set_no_indent_offsets(NULL, 0);
    CHECK(ui_data_layout_page((const uint8_t *)body, (uint32_t)strlen(body),
                               &consumed, &lines, out, sizeof(out)) == UI_DATA_OK,
          "排版应成功");
    CHECK(strstr(out, "\n         第 11 章") != NULL,
          "没有例外时标题会被缩进，实际 [%s]", out);

    /* ② 设了例外 → 标题顶格 */
    ui_data_set_no_indent_offsets(&title_off, 1);
    CHECK(ui_data_layout_page((const uint8_t *)body, (uint32_t)strlen(body),
                               &consumed, &lines, out, sizeof(out)) == UI_DATA_OK,
          "排版应成功");
    CHECK(strstr(out, "\n第 11 章") != NULL,
          "标题应顶格不缩进，实际 [%s]", out);
    CHECK(strstr(out, "\n\n         正文开始") != NULL,
          "正文仍应缩进，实际 [%s]", out);

    ui_data_set_no_indent_offsets(NULL, 0);
    ui_data_set_para_indent(NULL);
}

/* ---------- 段落首行判定（回查文件前两个字节） ---------- */

static void test_is_para_start(void)
{
    const char *path = "/books/para.txt";
    const char *body = "\n\n第二段\n\n第三段\n";
    /* 先写进假卡 */
    CHECK(ui_data_write_text(path, body, (uint32_t)strlen(body)) == UI_DATA_OK,
          "写测试正文应成功");

    CHECK(ui_data_is_para_start(path, 0) == 1, "文件第一行应算段落首行");
    CHECK(ui_data_is_para_start(path, 1) == 1, "紧跟空行之后应是段落首行");
    CHECK(ui_data_is_para_start(path, 2) == 1, "连续空行之后应是段落首行");
    /* "第二段" 从偏移 2 开始（3 个汉字 = 9 字节）→ 偏移 11 是它后面的空行 */
    CHECK(ui_data_is_para_start(path, 2) == 1, "段落首字节应是段落首行");
    CHECK(ui_data_is_para_start(path, 11) == 0, "空行本身不应算段落首行");
    CHECK(ui_data_is_para_start(path, 13) == 1, "下一段首字节应是段落首行");
}


/* ===================== 百分比跳转与目录解析（doc/07 §3.4 / §6 第 3 条） ===================== */

static void test_percent_jump(void)
{
    /* 常规落点 */
    CHECK(ui_data_percent_to_offset(1000, 0) == 0, "0%% 应落在文件开头");
    CHECK(ui_data_percent_to_offset(1000, 50) == 500, "50%% 应落在文件中部");
    CHECK(ui_data_percent_to_offset(1000, 99) == 990, "99%% 应接近文件末尾");
    /* 100% 的末页保护：直接落到 EOF 会白屏，退 256 字节 */
    CHECK(ui_data_percent_to_offset(1000, 100) == 744, "100%% 应退 256 字节避开白屏");
    CHECK(ui_data_percent_to_offset(200, 100) == 0, "小文件 100%% 应落在开头");
    CHECK(ui_data_percent_to_offset(0, 50) == 0, "空文件应落在 0");
}

static void test_toc_parse(void)
{
    ui_data_toc_item_t it;

    /* 正常行 */
    CHECK(ui_data_parse_toc("第一章|100", strlen("第一章|100"), 1000, &it) == 1,
          "正常行应解析成功");
    CHECK(it.offset == 100, "偏移量应正确，实际 %u", it.offset);
    CHECK(strcmp(it.title, "第一章") == 0, "标题应正确，实际 %s", it.title);

    /* 标题本身含竖线：取最后一个 | 作分隔符 */
    {
        const char *ln = "第一章|插叙|200";
        CHECK(ui_data_parse_toc(ln, strlen(ln), 1000, &it) == 1, "标题含竖线应解析成功");
        CHECK(it.offset == 200, "含竖线行的偏移量应正确，实际 %u", it.offset);
        CHECK(strcmp(it.title, "第一章|插叙") == 0, "含竖线行的标题应保留竖线，实际 %s", it.title);
    }

    /* 异常行整行丢弃（doc/07 §6 第 3 条） */
    {
        const char *ln = "没有分隔符";
        CHECK(ui_data_parse_toc(ln, strlen(ln), 1000, &it) == 0, "无分隔符的脏行应被丢弃");
    }
    {
        const char *ln = "|100";
        CHECK(ui_data_parse_toc(ln, strlen(ln), 1000, &it) == 0, "标题为空的行应被丢弃");
    }
    {
        const char *ln = "第一章|abc";
        CHECK(ui_data_parse_toc(ln, strlen(ln), 1000, &it) == 0, "偏移量非数字应被丢弃");
    }
    {
        const char *ln = "第一章|5000";
        CHECK(ui_data_parse_toc(ln, strlen(ln), 1000, &it) == 0, "偏移量越过正文末尾应被丢弃");
    }

    /* CRLF 行尾 */
    {
        const char *ln = "第一章|300\r";
        CHECK(ui_data_parse_toc(ln, strlen(ln), 1000, &it) == 1, "CRLF 行尾应能解析");
        CHECK(it.offset == 300, "CRLF 行的偏移量应正确，实际 %u", it.offset);
    }

    /* 超长标题截断不能切半个字 */
    {
        char ln[80];
        int i;
        for (i = 0; i < 20; i++) {
            ln[i * 3 + 0] = (char)0xE7;
            ln[i * 3 + 1] = (char)0xAC;
            ln[i * 3 + 2] = (char)0xA0;   /* 「章」× 20 = 60 字节 */
        }
        memcpy(ln + 60, "|100", 4);
        CHECK(ui_data_parse_toc(ln, 64, 1000, &it) == 1, "超长标题应解析成功");
        CHECK(strlen(it.title) <= 31, "超长标题应被截断到 31 字节内，实际 %u", (unsigned)strlen(it.title));
        CHECK(strlen(it.title) % 3 == 0, "截断后的标题应是完整字符，实际 %u 字节",
              (unsigned)strlen(it.title));
    }

    /* 正文大小未知时不做上界检查 */
    {
        const char *ln = "第一章|5000";
        CHECK(ui_data_parse_toc(ln, strlen(ln), 0, &it) == 1, "大小未知时不做上界检查");
    }
}

/* ---------- 设备档位：音量 / 屏幕亮度（F9-2） ---------- */

/**
 * profile.json 里的 volume_level / brightness_level：
 *   - 读得到 → 读到真实档位；读不到 → 回默认值（不算错）；
 *   - 写回是**读-改-写**：paired / 宵禁 / 护栏等字段必须原样保留；
 *   - 读不到原档案时**不写**（不拿残缺文件盖掉原档案）。
 */
static void test_device_levels(void)
{
    const char *profile = "/config/profile.json";
    int volume = 0;
    int brightness = 0;

    /* 1) 档案还不存在 → 默认值 */
    CHECK(ui_data_device_levels_get(&volume, &brightness) == UI_DATA_OK,
          "读不存在的档案应回默认值");
    CHECK(volume == UI_DATA_VOLUME_DEFAULT, "默认音量应为 3，实际 %d", volume);
    CHECK(brightness == UI_DATA_BRIGHTNESS_DEFAULT, "默认亮度应为 3，实际 %d", brightness);

    /* 2) 读不到原档案时写 → 失败，且不落一份残缺文件 */
    CHECK(ui_data_device_levels_set(5, 4) != UI_DATA_OK, "读不到原档案时不应写入");
    CHECK(fake_find(profile) == NULL, "读不到原档案时不该创建残缺文件");

    /* 3) 造一份带其它字段的档案（登记 / 宵禁 / 护栏） */
    const char *doc =
        "{\n  \"schema_version\": 1,\n  \"paired\": true,\n"
        "  \"curfew_start\": \"22:00\",\n  \"curfew_end\": \"06:30\",\n"
        "  \"daily_read_limit_min\": 45,\n"
        "  \"volume_level\": 5,\n  \"brightness_level\": 2\n}\n";
    fake_file_t *f = fake_add(profile);
    CHECK(f != NULL, "造档案失败");
    snprintf(f->data, sizeof(f->data), "%s", doc);
    f->len = (uint32_t)strlen(f->data);

    CHECK(ui_data_device_levels_get(&volume, &brightness) == UI_DATA_OK, "读档案应成功");
    CHECK(volume == 5, "应读到音量 5，实际 %d", volume);
    CHECK(brightness == 2, "应读到亮度 2，实际 %d", brightness);

    /* 4) 写回：只改那两个数字，其它字段原样保留 */
    CHECK(ui_data_device_levels_set(1, 4) == UI_DATA_OK, "写档位应成功");
    CHECK(strstr(f->data, "\"paired\": true") != NULL, "登记字段应保留");
    CHECK(strstr(f->data, "\"curfew_start\": \"22:00\"") != NULL, "宵禁字段应保留");
    CHECK(strstr(f->data, "\"daily_read_limit_min\": 45") != NULL, "护栏字段应保留");
    CHECK(strstr(f->data, "\"volume_level\": 1") != NULL, "音量应写成 1");
    CHECK(strstr(f->data, "\"brightness_level\": 4") != NULL, "亮度应写成 4");

    /* 5) 再读回来 → 落盘的值真的生效 */
    volume = 0;
    brightness = 0;
    CHECK(ui_data_device_levels_get(&volume, &brightness) == UI_DATA_OK, "再读档案应成功");
    CHECK(volume == 1, "应读到音量 1，实际 %d", volume);
    CHECK(brightness == 4, "应读到亮度 4，实际 %d", brightness);

    /* 6) 越界档位 → 拒绝，不写盘 */
    CHECK(ui_data_device_levels_set(0, 3) == UI_DATA_ERR_INVALID, "音量 0 档应被拒");
    CHECK(ui_data_device_levels_set(6, 3) == UI_DATA_ERR_INVALID, "音量 6 档应被拒");
    CHECK(ui_data_device_levels_set(3, 0) == UI_DATA_ERR_INVALID, "亮度 0 档应被拒");
    CHECK(ui_data_device_levels_set(3, 6) == UI_DATA_ERR_INVALID, "亮度 6 档应被拒");
    volume = 0;
    brightness = 0;
    (void)ui_data_device_levels_get(&volume, &brightness);
    CHECK(volume == 1 && brightness == 4, "越界写入不应改盘");

    /* 7) 档案里没有这两个字段 → 写的时候补上，原字段不动 */
    const char *doc2 = "{\n  \"schema_version\": 1,\n  \"paired\": false\n}\n";
    snprintf(f->data, sizeof(f->data), "%s", doc2);
    f->len = (uint32_t)strlen(f->data);
    CHECK(ui_data_device_levels_set(2, 5) == UI_DATA_OK, "补字段写档位应成功");
    CHECK(strstr(f->data, "\"volume_level\": 2") != NULL, "应补上 volume_level");
    CHECK(strstr(f->data, "\"brightness_level\": 5") != NULL, "应补上 brightness_level");
    CHECK(strstr(f->data, "\"paired\": false") != NULL, "原字段应保留");
    volume = 0;
    brightness = 0;
    (void)ui_data_device_levels_get(&volume, &brightness);
    CHECK(volume == 2 && brightness == 5, "补进去的字段应能读回来");
}

/* ---------- 番茄钟时长预设（F8-1） ---------- */

/** 预设档位与「下一个预设」的取法。 */
static void test_focus_presets(void)
{
    CHECK(UI_DATA_FOCUS_PRESET_COUNT == 3, "预设应有 3 档");
    CHECK(UI_DATA_FOCUS_PRESETS[0] == 15 && UI_DATA_FOCUS_PRESETS[1] == 25 &&
          UI_DATA_FOCUS_PRESETS[2] == 45, "预设值应为 15 / 25 / 45");

    /* 在预设里 → 走相邻档 */
    CHECK(ui_data_focus_next_preset(25, 1) == 45, "25 的下一个预设应是 45");
    CHECK(ui_data_focus_next_preset(25, -1) == 15, "25 的上一个预设应是 15");
    /* 到头 → 绕回另一端 */
    CHECK(ui_data_focus_next_preset(45, 1) == 15, "45 再往上应绕回 15");
    CHECK(ui_data_focus_next_preset(15, -1) == 45, "15 再往下应绕回 45");
    /* 自定义值 → 取该方向上最近的一档 */
    CHECK(ui_data_focus_next_preset(30, 1) == 45, "30 的下一个预设应是 45");
    CHECK(ui_data_focus_next_preset(30, -1) == 25, "30 的上一个预设应是 25");
    CHECK(ui_data_focus_next_preset(5, 1) == 15, "5 的下一个预设应是 15");
    CHECK(ui_data_focus_next_preset(60, -1) == 45, "60 的上一个预设应是 45");
    /* delta = 0 → 不动 */
    CHECK(ui_data_focus_next_preset(30, 0) == 30, "delta=0 应原样返回");
}

static void test_toc_real_book(void)
{
    /* 《浮生六记》真实目录（server 侧 _build_toc 产出），正文 451294 字节。
     * 这本书整本用的是「【卷一】　闺房记乐」+「闺房记乐白话版」的中式分卷写法，
     * 旧规则一条都认不出来（整本退化成一个「正文」）。这份样本锁住识别结果。 */
    static const char *lines[] = {
        "序|0",
        "序|6834",
        "【卷一】　闺房记乐|7145",
        "闺房记乐白话版|36689",
        "【卷二】　闲情记趣|75509",
        "闲情记趣白话版|90422",
        "【卷三】　坎坷记愁|111849",
        "坎坷记愁白话版|138938",
        "【卷四】　浪游记快|176642",
        "浪游记快白话版|221839",
        "【五】　中山记历|284466",
        "中山记历白话版|328389",
        "【卷六】　养生记道|395225",
        "养生记道白话版|418399",
    };
    static const unsigned offsets[] = {
        0, 6834, 7145, 36689, 75509, 90422, 111849, 138938,
        176642, 221839, 284466, 328389, 395225, 418399,
    };
    const unsigned file_size = 451294;
    ui_data_toc_item_t it;
    int i;
    int ok_count = 0;

    printf("[toc] 《浮生六记》真实目录（%d 行）\n",
           (int)(sizeof(lines) / sizeof(lines[0])));

    for (i = 0; i < (int)(sizeof(lines) / sizeof(lines[0])); i++) {
        memset(&it, 0, sizeof it);
        if (ui_data_parse_toc(lines[i], (uint32_t)strlen(lines[i]), file_size, &it) == 1 &&
            it.offset == offsets[i] && it.title[0] != '\0') {
            ok_count++;
        } else {
            printf("       ✘ 第 %d 行解析失败：%s\n", i + 1, lines[i]);
        }
    }
    CHECK(ok_count == 14, "14 行目录全部解析成功（实际 %d）", ok_count);

    /* 抽查：中式分卷标题要原样进缓冲（含全角空格），末尾不切半个字 */
    CHECK(strcmp(ui_data_parse_toc(lines[2], (uint32_t)strlen(lines[2]), file_size, &it) == 1 ?
                 it.title : "", "【卷一】　闺房记乐") == 0,
          "【卷一】标题原样保留（含全角空格）");
    CHECK(ui_data_parse_toc(lines[10], (uint32_t)strlen(lines[10]), file_size, &it) == 1 &&
          it.offset == 284466, "【五】中山记历 偏移 = 284466");
    CHECK(ui_data_parse_toc(lines[13], (uint32_t)strlen(lines[13]), file_size, &it) == 1 &&
          it.offset == 418399, "最后一章偏移 = 418399（小于正文 451294）");
}
int main(void)
{
    test_utf8_align();
    test_layout();
    test_layout_no_split();
    test_prev_start();
    test_prev_page_offset_real();
    test_schedule();
    test_schedule_weekend_arrangeable();
    test_schedule_day_key_forms();
    test_settings();
    test_date();
    test_percent_jump();
    test_toc_parse();
    test_toc_real_book();

    /* ---------- 请求/应答通道（假存储任务） ---------- */
    {
        fake_file_t *f = fake_add("/config/settings.json");
        snprintf(f->data, sizeof(f->data), "{\"focus_minutes\": 45}");
        f->len = (uint32_t)strlen(f->data);

        int minutes = 0;
        CHECK(ui_data_focus_minutes_get(&minutes) == UI_DATA_OK, "读设置应成功");
        CHECK(minutes == 45, "应读到 45 分钟，实际 %d", minutes);

        CHECK(ui_data_focus_minutes_set(30) == UI_DATA_OK, "写设置应成功");
        minutes = 0;
        CHECK(ui_data_focus_minutes_get(&minutes) == UI_DATA_OK, "再读设置应成功");
        CHECK(minutes == 30, "写回后应读到 30 分钟，实际 %d", minutes);

        /* 读不存在的文件 -> 温和失败，不崩 */
        uint32_t size = 0;
        CHECK(ui_data_file_size("/config/nope.json", &size) == UI_DATA_ERR_NOT_FOUND,
              "不存在的文件应报 NOT_FOUND");
        CHECK(ui_data_file_exists("/config/settings.json") == UI_DATA_OK, "存在的文件应 OK");
        CHECK(ui_data_is_mounted() == 1, "假卡应处于挂载态");
    }

    /* ---------- 城市与天气缓存（依赖上面已建好的假 TF 卡） ---------- */
    test_city();
    test_device_levels();
    test_focus_presets();
    test_city_code();
    test_weather_cache();
    test_para_indent();
    test_no_indent_offsets();
    test_is_para_start();

    printf("ui_data host tests: %d checks, %d failures\n", g_checks, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
