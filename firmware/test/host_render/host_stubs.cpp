/*
 * host 渲染器的硬件侧桩 —— 让**固件 UI 本体**能在 host 上链接并渲染
 *
 * 定位（PLAN-sim-echo-architecture.md）：
 *   固件 UI 代码（src/ui/*.cpp）**一行不改**，在 host 上跑。
 *   这里只补上固件里那些"硬件/网络侧"的实现 —— 它们在真机上是 ESP32 驱动，
 *   在 host 上换成假实现。UI 的绘制逻辑完全不参与这些函数。
 *
 * 原则：
 *   - 只实现"UI 会调用到"的函数签名，与固件头文件一致。
 *   - 假实现返回安全的默认值（不崩、不越界）。
 *   - 若某个函数 UI 根本不会调，**不要写** —— 链接器会告诉你缺什么。
 */
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>   /* rmdir / remove —— 递归删目录用 */

#include "Arduino.h"
#include "esp_heap_caps.h"

#include "hal_interfaces.h"
#include "hal_shared.h"
#include "preview_pool.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "storage_io.h"
#include "ui_storage_state.h"
#include "ui_storage_space.h"
#include "ota_client.h"
#include "voice_capture.h"
#include "net_client.h"
#include "sim_state.h"
#include "wifi_sim.h"
#include "host_clock.h"

/* ------------------------------------------------------------------ Arduino 桩 */

StubSerial Serial;

/* ------------------------------------------------------------------ 可控时钟
 *
 * 固件 UI 的日期/课表/宵禁/番茄钟全走 time(NULL) + localtime_r。
 * host 上默认吃系统时钟 → 与真机（NTP 校时，UTC+8）可能差一天/一分钟，
 * 同一份固件画出不同像素。
 * 这里覆盖 libc 的 time()：未钉死时**原样返回系统时间**（行为不变），
 * 钉死后返回指定时刻，让 host 与真机可以对齐到同一秒。
 *
 * 时区不在这里处理：localtime_r 走进程的 TZ 环境变量，
 * host 进程用 Asia/Shanghai（= UTC+8），与真机 configTime(8*3600) 同语义。
 */
static int64_t s_clock_fixed_epoch = 0; /* <=0 = 用系统时间 */

void host_clock_set_fixed(int64_t epoch)
{
    s_clock_fixed_epoch = epoch;
}

int host_clock_is_fixed(void)
{
    return s_clock_fixed_epoch > 0 ? 1 : 0;
}

int64_t host_clock_now(void)
{
    if (s_clock_fixed_epoch > 0) {
        return s_clock_fixed_epoch;
    }
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec;
}

extern "C" time_t time(time_t *out)
{
    time_t v = (time_t)host_clock_now();
    if (out) {
        *out = v;
    }
    return v;
}

size_t StubSerial::printf(const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    int n = vprintf(format, ap);
    va_end(ap);
    return (size_t)n;
}
size_t StubSerial::print(const char *s) { return fputs(s, stdout), strlen(s); }
size_t StubSerial::print(unsigned long n) { return printf("%lu", n); }

/* ------------------------------------------------------------------ HAL 桩 */

hal_status_t hal_audio_init(void) { return HAL_OK; }
hal_status_t hal_audio_start_record(void) { return HAL_OK; }
hal_status_t hal_audio_stop_record(void) { return HAL_OK; }
hal_status_t hal_audio_play_wav_file(const char *path) { (void)path; return HAL_OK; }
hal_status_t hal_audio_set_volume(uint8_t level) { (void)level; return HAL_OK; }
hal_status_t hal_audio_stop_playback(void) { return HAL_OK; }
hal_status_t hal_audio_play_tone(uint16_t freq_hz, uint16_t duration_ms)
{
    (void)freq_hz; (void)duration_ms; return HAL_OK;
}
hal_status_t hal_audio_request_tone(uint16_t freq_hz, uint16_t duration_ms)
{
    (void)freq_hz; (void)duration_ms; return HAL_OK;
}

hal_status_t hal_audio_request_ding(void)
{
    return HAL_OK;
}

/* 流式播报（边下边播）：host 渲染器不碰音频通路，链接得上、行为自洽即可。 */
hal_status_t hal_audio_request_stream_begin(uint32_t voice_gen) { (void)voice_gen; return HAL_OK; }
hal_status_t hal_audio_request_stream_end(uint32_t voice_gen, bool report_done)
{
    (void)voice_gen; (void)report_done; return HAL_OK;
}
hal_status_t hal_audio_write_pcm(const int16_t *pcm, size_t samples)
{
    (void)pcm; (void)samples; return HAL_OK;
}
void hal_audio_end_pcm_stream(uint32_t voice_gen) { (void)voice_gen; }

/*
 * 语音代次（F4-5）—— host 上没有真录音/真播放，用一个计数器模拟「用户抢占」。
 * host 渲染器只画界面，不碰音频通路，这里只需要链接得上、行为自洽。
 */
static uint32_t s_voice_gen = 0;
uint32_t hal_voice_gen_bump(void) { return ++s_voice_gen; }
uint32_t hal_voice_gen_get(void) { return s_voice_gen; }

hal_status_t hal_joystick_init(void) { return HAL_OK; }
hal_status_t hal_joystick_poll(void) { return HAL_OK; }

hal_status_t hal_power_init(void) { return HAL_OK; }
hal_status_t hal_power_read_battery(float *out_volts, uint8_t *out_soc)
{
    if (out_volts) *out_volts = 4.0f;
    if (out_soc) *out_soc = 80;
    return HAL_OK;
}
hal_status_t hal_power_enter_light_sleep(void) { return HAL_OK; }
hal_status_t hal_power_enter_deep_sleep(void) { return HAL_OK; }
static int s_host_sleep_minutes = 10;
void hal_power_set_sleep_minutes(int minutes) { s_host_sleep_minutes = minutes; }
int hal_power_get_sleep_minutes(void) { return s_host_sleep_minutes; }
hal_status_t hal_recover_after_sleep(void) { return HAL_OK; }
/* 休眠/唤醒路径会请求整屏重绘；host 只画界面，给个空实现。 */
void hal_display_request_redraw(void) {}
void hal_display_note_redraw_done(void) {}
void hal_display_note_redraw_if_requested(void) {}
void hal_display_wait_redraw_done(void) {}
hal_status_t hal_display_fade_out_backlight(uint16_t steps) { (void)steps; return HAL_OK; }

hal_status_t hal_storage_init_and_scaffold(void) { return HAL_OK; }

/*
 * ------------------------------------------------------------------ 真实存储
 *
 * 原来这些桩一律返回"空"：课表/设置/学科包/电子书全是空的，
 * 调试台只能看空壳首页 —— 这正是"没有硬件也能调固件内容"最缺的那块。
 *
 * 现在改成**指向一个真实目录**（环境变量 ABBOT_SIM_STORAGE，默认
 * server/storage/sim）：把真机 TF 卡上的目录结构摆进去，固件**自己的解析器**
 * （ui_data_parse_schedule / cards / 书库）就会照常跑，页面自然渲染出来。
 * 固件代码一行不用改 —— 这里只提供"TF 卡"。
 *
 * 路径映射：固件用 "/config/schedule.json" 这种 TF 卡绝对路径，
 * 这里去掉开头的 '/' 拼到根目录下面。
 */
static const char *sim_storage_root(void)
{
    static char root[512];
    if (root[0] == '\0') {
        const char *env = getenv("ABBOT_SIM_STORAGE");
        if (env && *env) {
            snprintf(root, sizeof(root), "%s", env);
        } else {
            snprintf(root, sizeof(root), "%s",
                     "/mnt/openclaw/.openclaw/workspace/abbot/server/storage/sim");
        }
    }
    return root;
}

/* TF 卡路径 → host 上的真实文件路径。返回 0 表示越界/构造失败。 */
static int sim_storage_path(const char *path, char *out, size_t out_cap)
{
    if (path == NULL || out == NULL || out_cap == 0) {
        return 0;
    }
    while (*path == '/') {
        path++;
    }
    int n = snprintf(out, out_cap, "%s/%s", sim_storage_root(), path);
    if (n < 0 || (size_t)n >= out_cap) {
        return 0;
    }
    /* 不许逃出根目录 */
    const char *root = sim_storage_root();
    size_t root_len = strlen(root);
    if (strncmp(out, root, root_len) != 0) {
        return 0;
    }
    return 1;
}

hal_status_t hal_storage_get_file_size(const char *path, uint32_t *out_size)
{
    char p[768];
    if (out_size) {
        *out_size = 0;
    }
    if (!sim_storage_path(path, p, sizeof(p))) {
        return HAL_ERR_INVALID;
    }
    FILE *f = fopen(p, "rb");
    if (f == NULL) {
        return HAL_ERR_NOT_FOUND;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fclose(f);
    if (sz < 0) {
        return HAL_ERR_IO;
    }
    if (out_size) {
        *out_size = (uint32_t)sz;
    }
    return HAL_OK;
}

hal_status_t hal_storage_read_range(const char *path, uint32_t offset, uint8_t *buf, uint32_t len, uint32_t *out_read)
{
    char p[768];
    if (out_read) {
        *out_read = 0;
    }
    if (buf == NULL || len == 0) {
        return HAL_ERR_INVALID;
    }
    if (!sim_storage_path(path, p, sizeof(p))) {
        return HAL_ERR_INVALID;
    }
    FILE *f = fopen(p, "rb");
    if (f == NULL) {
        return HAL_ERR_NOT_FOUND;
    }
    if (fseek(f, (long)offset, SEEK_SET) != 0) {
        fclose(f);
        return HAL_ERR_IO;
    }
    size_t got = fread(buf, 1, len, f);
    fclose(f);
    if (out_read) {
        *out_read = (uint32_t)got;
    }
    return (got == len) ? HAL_OK : HAL_ERR_IO;
}

hal_status_t hal_storage_read_text(const char *path, char *buf, uint32_t max_len, uint32_t *out_len)
{
    char p[768];
    if (out_len) {
        *out_len = 0;
    }
    if (buf == NULL || max_len < 2) {
        return HAL_ERR_INVALID;
    }
    if (!sim_storage_path(path, p, sizeof(p))) {
        return HAL_ERR_INVALID;
    }
    FILE *f = fopen(p, "rb");
    if (f == NULL) {
        buf[0] = '\0';
        return HAL_ERR_NOT_FOUND;
    }
    size_t got = fread(buf, 1, max_len - 1, f);
    fclose(f);
    buf[got] = '\0';
    if (out_len) {
        *out_len = (uint32_t)got;
    }
    return HAL_OK;
}

hal_status_t hal_storage_atomic_write_text(const char *path, const char *text, uint32_t len)
{
    char p[768];
    if (text == NULL) {
        return HAL_ERR_INVALID;
    }
    if (!sim_storage_path(path, p, sizeof(p))) {
        return HAL_ERR_INVALID;
    }
    FILE *f = fopen(p, "wb");
    if (f == NULL) {
        return HAL_ERR_IO;
    }
    size_t wrote = fwrite(text, 1, len, f);
    fclose(f);
    return (wrote == len) ? HAL_OK : HAL_ERR_IO;
}

hal_status_t hal_storage_list_files(const char *dir_path, void (*cb)(const char *name, void *ctx), void *ctx)
{
    char p[768];
    if (!sim_storage_path(dir_path, p, sizeof(p))) {
        return HAL_ERR_INVALID;
    }
    DIR *d = opendir(p);
    if (d == NULL) {
        return HAL_ERR_NOT_FOUND;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        if (cb) {
            cb(e->d_name, ctx);
        }
    }
    closedir(d);
    return HAL_OK;
}

hal_status_t hal_storage_delete_file(const char *path)
{
    char p[768];
    if (!sim_storage_path(path, p, sizeof(p))) {
        return HAL_ERR_INVALID;
    }
    return (remove(p) == 0) ? HAL_OK : HAL_ERR_IO;
}

/* 递归删目录（模拟 TF 卡）：先删里面所有文件，再删目录本身。
   真机版在 hal_storage.cpp（用 SD_MMC.remove）。 */
static int sim_rm_rf(const char *path)
{
    DIR *d = opendir(path);
    if (d != NULL) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
                continue;
            }
            char sub[900];
            snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
            struct stat st;
            if (stat(sub, &st) == 0 && S_ISDIR(st.st_mode)) {
                sim_rm_rf(sub);
            } else {
                remove(sub);
            }
        }
        closedir(d);
        return rmdir(path);
    }
    return remove(path);
}

hal_status_t hal_storage_delete_dir(const char *path)
{
    char p[768];
    if (!sim_storage_path(path, p, sizeof(p))) {
        return HAL_ERR_INVALID;
    }
    return (sim_rm_rf(p) == 0) ? HAL_OK : HAL_ERR_IO;
}
/* 存储卡管理（2026-12-11）：host 端把「整卡」当成 sim 目录处理。 */
hal_status_t hal_storage_format_card(void)
{
    /* host 没有真卡：清掉 sim 目录下的内容目录，等价于「整卡重写」。 */
    hal_storage_clear_content();
    return HAL_OK;
}

hal_status_t hal_storage_clear_content(void)
{
    static const char *kDirs[] = {"/books", "/subjects", "/records", "/cache"};
    for (size_t i = 0; i < sizeof(kDirs) / sizeof(kDirs[0]); i++) {
        hal_storage_delete_dir(kDirs[i]);
    }
    return HAL_OK;
}

hal_status_t hal_storage_factory_reset(void)
{
    hal_storage_clear_content();
    return HAL_OK;
}

hal_status_t hal_storage_get_space(uint64_t *out_total, uint64_t *out_used)
{
    if (out_total) *out_total = 32ULL * 1024ULL * 1024ULL * 1024ULL;
    if (out_used) *out_used = 4ULL * 1024ULL * 1024ULL * 1024ULL;
    return HAL_OK;
}

hal_status_t hal_storage_get_dir_usage(const char *dir_path, uint64_t *out_bytes)
{
    (void)dir_path;
    if (out_bytes) *out_bytes = 0;
    return HAL_OK;
}
hal_status_t hal_storage_get_file_mtime(const char *path, uint32_t *out_epoch)
{
    (void)path;
    if (out_epoch) *out_epoch = 0;
    return HAL_OK;
}
bool hal_storage_is_mounted(void) { return true; }

#include <math.h>

#ifdef HOST_NET_MODE
/* host 网络任务给的 OTA 状态（真问网关的结果） */
extern "C" void host_net_ota_status(ota_status_t *out);
#endif

/* ------------------------------------------------------------------ 门禁模式的网络桩
 *
 * 为什么需要它（2026-12-09 修）：
 *   host 构建有两种模式：
 *     --net  = 模拟器模式，编入 host_net.cpp（真加密 + 真 HTTP + 真网关）
 *     默认    = **门禁模式**：零系统包、自足，CI 跑的就是它。
 *   但 host_stubs.cpp / host_render.cpp 里引用了 host_net_* 与
 *   host_test_jpeg（模拟相机的测试图）—— 这两个只在 --net 模式里才有实现。
 *   于是门禁模式链接必红（undefined reference: host_net_queue ...），
 *   CI 从 2026-12-08 起就一直红 —— **固件其实一个都没出出来**。
 *
 * 这里的桩让门禁模式也能链接：网络请求一律「投递失败」，
 * 相机测试图给一张 1×1 的最小 JPEG。
 * 门禁只验「固件 UI 原样编到 host 能编得过」，不需要真联网。
 */
#ifndef HOST_NET_MODE

/* 门禁模式的网络队列：给一个**非空**的哨兵地址。
 * 必须是��空 —— xQueueSend() 里用 `q == host_net_queue()` 判断，
 * 两边都 NULL 会让存储队列的分支被误判。 */
static char s_gate_net_queue_marker = 0;
extern "C" QueueHandle_t host_net_queue(void) { return (QueueHandle_t)&s_gate_net_queue_marker; }
extern "C" bool host_net_push(const net_request_t *req) { (void)req; return false; }
extern "C" void host_net_init(void) {}
extern "C" bool host_net_pump(void) { return false; }
extern "C" void host_net_ota_status(ota_status_t *out)
{
    if (out != nullptr) {
        memset(out, 0, sizeof(*out));
    }
}

/* 模拟相机的测试图：门禁模式给一张最小的合法 JPEG（1×1 灰点） */
extern "C" const unsigned char host_test_jpeg[] = {
    0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 0x4a, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x00, 0x00, 0x01,
    0x00, 0x01, 0x00, 0x00, 0xff, 0xdb, 0x00, 0x43, 0x00, 0x10, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0xff, 0xc0, 0x00, 0x0b, 0x08, 0x00, 0x01, 0x00,
    0x01, 0x01, 0x01, 0x11, 0x00, 0xff, 0xc4, 0x00, 0x1f, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04,
    0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0xff, 0xc4, 0x00, 0x14, 0x10, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xda, 0x00, 0x08, 0x01, 0x01, 0x00,
    0x00, 0x3f, 0x00, 0x7b, 0xff, 0xd9,
};
extern "C" const unsigned int host_test_jpeg_len = sizeof(host_test_jpeg);

#endif /* HOST_NET_MODE */

/* ------------------------------------------------------------------ FreeRTOS 桩 */

/* ------------------------------------------------------------------ 存储服务
 *
 * 固件读卡走的是队列：ui_data.c → ui_data_call() → hal_storage_req_queue()
 * → 存储任务 → hal_storage_read_text() 等。
 *
 * host 上没有那个任务，队列是空壳（xQueueSend 什么都不做、xSemaphoreTake 立刻返回），
 * 于是 io.result 恒为 0（=OK）、out_len 恒为 0 → 固件读到的是"成功的空文件"。
 * 这就是为什么调试台只能看空壳首页。
 *
 * 现在把队列真正服务起来：**在 xQueueSend 里就地处理**（host 是单线程，
 * 没有并发，语义上与"投递→存储任务处理→回执"等价），把结果写进调用方的
 * io 缓冲，再给信号量。固件代码一行不用改。
 */
static int s_storage_queue_marker = 0;
static QueueHandle_t s_storage_queue = (QueueHandle_t)&s_storage_queue_marker;

/* 列目录 → io->list_buf（每行一个名字，'\n' 分隔），与固件解析格式一致。 */
static hal_status_t sim_storage_list_into_io(const char *path, storage_io_t *io)
{
    char p[768];
    if (!sim_storage_path(path, p, sizeof(p))) {
        return HAL_ERR_INVALID;
    }
    DIR *d = opendir(p);
    if (d == NULL) {
        return HAL_ERR_NOT_FOUND;
    }
    uint32_t used = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        size_t n = strlen(e->d_name);
        if (used + n + 2 > io->list_cap) {
            break;
        }
        memcpy(io->list_buf + used, e->d_name, n);
        used += (uint32_t)n;
        io->list_buf[used++] = '\n';
    }
    closedir(d);
    io->out_len = used;
    io->list_count = 0; /* 由固件侧解析填 */
    return HAL_OK;
}

static void sim_storage_service(storage_req_t *req)
{
    if (req == NULL || req->io == NULL) {
        return;
    }
    storage_io_t *io = req->io;
    int32_t rc = HAL_OK;

    switch (req->op) {
    case STORAGE_OP_DELETE:
        rc = hal_storage_delete_file(req->path);
        break;
    case STORAGE_OP_DELETE_DIR:
        rc = hal_storage_delete_dir(req->path);
        break;
    case STORAGE_OP_READ_TEXT_IO:
        rc = hal_storage_read_text(req->path, (char *)io->buf, io->buf_cap, &io->out_len);
        break;
    case STORAGE_OP_READ_RANGE:
        rc = hal_storage_read_range(req->path, req->offset, io->buf, req->len, &io->out_len);
        break;
    case STORAGE_OP_LIST_FILES:
        rc = sim_storage_list_into_io(req->path, io);
        break;
    case STORAGE_OP_GET_SIZE:
        rc = hal_storage_get_file_size(req->path, &io->out_size);
        break;
    case STORAGE_OP_WRITE_TEXT_IO:
        rc = hal_storage_atomic_write_text(req->path, req->text, req->len);
        break;
    case STORAGE_OP_DIR_USAGE:
        rc = HAL_OK;
        io->dir_bytes = 0;
        break;
    case STORAGE_OP_IS_MOUNTED:
        io->mounted = 1;
        rc = HAL_OK;
        break;
    case STORAGE_OP_FORMAT_CARD:
        rc = hal_storage_format_card();
        break;
    case STORAGE_OP_CLEAR_CONTENT:
        rc = hal_storage_clear_content();
        break;
    case STORAGE_OP_FACTORY_RESET:
        rc = hal_storage_factory_reset();
        break;
    case STORAGE_OP_GET_SPACE:
        rc = hal_storage_get_space(&io->total_bytes, &io->used_bytes);
        break;
    default:
        rc = HAL_ERR_UNSUPPORTED;
        break;
    }
    io->result = rc;
}

QueueHandle_t xQueueCreate(UBaseType_t length, UBaseType_t item_size)
{
    (void)length; (void)item_size;
    return (QueueHandle_t)calloc(1, sizeof(void *));
}
/* 网络请求队列：host 侧**真队列**（host_net.cpp 提供），
   否则 UI 投递的请求会丢在地上 —— 端云功能在模拟器里就永远跑不起来。 */
extern "C" QueueHandle_t host_net_queue(void);
extern "C" bool host_net_push(const net_request_t *req);

/* 异步读空间：真机上由存储任务发布结果（tasks.cpp 的 case 15），
 * host 是单线程、就地执行完 —— 这里补上同一件事，
 * 否则模拟屏上的容量永远停在「读取中」。 */
static void sim_publish_space(uint8_t op)
{
    if (op != STORAGE_OP_GET_SPACE) {
        return;
    }
    uint64_t total = 0;
    uint64_t used = 0;
    if (hal_storage_get_space(&total, &used) == HAL_OK) {
        ui_storage_space_publish(total, used);
    }
}

BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait)
{
    (void)wait;
    if (q == s_storage_queue) {
        /* 存储请求：就地服务（host 单线程，等价于真机的存储任务） */
        sim_storage_service((storage_req_t *)item);
        sim_publish_space(((storage_req_t *)item)->op);
        /* 回执信号量：host 的 xSemaphoreTake 恒成功，这里无需额外 give。 */
        return pdTRUE;
    }
    if (q == host_net_queue()) {
        /* 网络请求：进真队列，由 host_net 的网络任务取走并发到网关 */
        const net_request_t *r = (const net_request_t *)item;
        fprintf(stderr, "[net] 投递请求 op=%u\n", r ? (unsigned)r->op : 999u);
        return host_net_push(r) ? pdTRUE : pdFALSE;
    }
    (void)q; (void)item;
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait)
{
    (void)q; (void)item; (void)wait;
    return pdFALSE;
}
SemaphoreHandle_t xSemaphoreCreateBinary(void) { return (SemaphoreHandle_t)calloc(1, 4); }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return (SemaphoreHandle_t)calloc(1, 4); }
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t wait) { (void)s; (void)wait; return pdTRUE; }
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { (void)s; return pdTRUE; }
void vSemaphoreDelete(SemaphoreHandle_t s) { free(s); }

/* ------------------------------------------------------------------ 存储/OTA/录音桩 */

QueueHandle_t hal_storage_req_queue(void) { return s_storage_queue; }

/* 异步投递：host 单线程，就地服务即可（等价于真机的存储任务同步执行完）。 */
bool hal_storage_post_async(uint8_t op)
{
    storage_req_t req;
    memset(&req, 0, sizeof(req));
    req.op = op;
    storage_io_t io;
    memset(&io, 0, sizeof(io));
    req.io = &io;
    sim_storage_service(&req);
    sim_publish_space(op);
    /* 真机上这一步由**存储任务**执行完时写跨核状态，UI 轮询取。
     * host 是单线程，存储任务被就地跑掉了 —— 状态没人写的话，
     * UI 会永远停在「处理中，请勿拔卡」，后续操作全被拒。 */
    ui_storage_state_finish(io.result == HAL_OK, io.result, (uint32_t)millis());
    return true;
}

void ota_get_status(ota_status_t *out)
{
    if (!out) { return; }
#ifdef HOST_NET_MODE
    /* 模拟器模式：返回 host 网络任务真问网关得到的升级状态 */
    host_net_ota_status(out);
#else
    memset(out, 0, sizeof(*out));
#endif
}

/* 录音 —— host 侧永远不真录，但签名要与固件一致 */
/*
 * 模拟录音：host 没有麦克风，但「语音提问」要真的走一遍
 * （录音 → PCM → net 请求 → ASR → 大模型 → 回答）。
 * 这里生成 0.8 秒的 16k 单声道测试音（440Hz），当作录到的语音。
 */
static bool s_voice_busy = false;
static uint32_t s_voice_start_ms = 0;

bool voice_capture_start(const voice_context_t *ctx)
{
    (void)ctx;
    s_voice_busy = true;
    s_voice_start_ms = (uint32_t)millis();
    return true;
}

void voice_capture_stop(void)
{
    if (!s_voice_busy) {
        return;
    }
    s_voice_busy = false;
    const uint32_t samples = 12800;                 /* 0.8 秒 @16k */
    int16_t *pcm = (int16_t *)malloc(samples * sizeof(int16_t));
    if (pcm == NULL) {
        return;
    }
    for (uint32_t i = 0; i < samples; i++) {
        double t = (double)i / 16000.0;
        pcm[i] = (int16_t)(3000.0 * sin(6.28318530718 * 440.0 * t));
    }
    net_request_t req = {};
    req.op = NET_OP_VOICE;
    snprintf(req.context_page, sizeof(req.context_page), "%s", "HOME");
    req.pcm = pcm;
    req.pcm_bytes = samples * sizeof(int16_t);
    if (xQueueSend(hal_net_request_queue(), &req, 0) != pdTRUE) {
        free(pcm);
    }
}

void voice_capture_cancel(void) { s_voice_busy = false; }
bool voice_capture_busy(void)
{
    if (!s_voice_busy) {
        return false;
    }
    /* 与真机同口径（src/voice_capture.cpp）：满 10 秒自动停。
     * 不做这一步，面板上的录音浮层会一直挂着 —— 真机上这一刻早就结束了。 */
    if (((uint32_t)millis() - s_voice_start_ms) >= VOICE_MAX_MS) {
        s_voice_busy = false;
        return false;
    }
    return true;
}
uint32_t voice_capture_elapsed_ms(void)
{
    if (!s_voice_busy) {
        return 0;
    }
    uint32_t e = (uint32_t)millis() - s_voice_start_ms;
    return (e > VOICE_MAX_MS) ? VOICE_MAX_MS : e;
}
uint8_t voice_capture_level(void) { return s_voice_busy ? 3 : 0; }

/* ================= Wi-Fi 配网仿真（F3-3 走查） =================
 *
 * 原本这里全是空实现（扫描恒 0 个热点、连接结果序号恒为 0），
 * 于是「扫描 → 选网 → 输密码 → 连接 → 成功/失败」这条链路在 host 上
 * **一步都走不动**：列表永远是空的、连接永远不出结果。
 *
 * 现在改成「**默认行为不变 + 可注入**」：
 *   - 默认（宿主没注入热点）→ 与改动前**同形**：扫描不出结果、连接序号恒 0。
 *     所以 golden 基准帧一个像素都不会动。
 *   - 宿主注入热点后 → 扫描出结果、连接按设定的成败出结果，
 *     固件 UI 代码（ui_pages / ui_router）**一行不改**地跑完整条链路。
 *
 * 语义对齐真机（src/net/net_api.cpp）：
 *   - 扫描请求 → 下一个 tick 才出结果（真机：网络任务扫完再推过来）；
 *   - 连接请求 → 延后 2 个 tick 才出结果（真机：网络任务发起连接再轮询）；
 *   - **连上才**记成「已保存」（真机：连上才写 NVS），并把顶栏 Wi-Fi 改成已连接。
 */
#define SIM_WIFI_MAX_APS 8
static struct WifiApInfo s_sim_aps[SIM_WIFI_MAX_APS];
static int s_sim_ap_count = 0;
static bool s_sim_scan_pending = false;   /* 宿主请求过扫描，等着出结果 */
static bool s_sim_scan_ready = false;     /* 有结果可读 */
static uint32_t s_sim_scan_seq = 0;
static bool s_sim_conn_pending = false;   /* 已提交连接，等着出结果 */
static int s_sim_conn_wait = 0;           /* 还要几格才出结果 */
static bool s_sim_conn_ok = false;        /* 这次连接的结果 */
static char s_sim_conn_ssid[33] = { 0 };
static uint32_t s_sim_conn_seq = 0;
static int s_sim_conn_result = 0;         /* 1 = 连上，-1 = 没连上 */
static char s_sim_saved_ssid[33] = { 0 }; /* 连上之后写下的 SSID */
static bool s_sim_scan_injected = false; /* 宿主注入过热点（哪怕是空串）*/

void wifi_sim_set_aps(const char *csv)
{
    s_sim_scan_injected = true;
    s_sim_ap_count = 0;
    s_sim_scan_ready = false;
    s_sim_scan_pending = false;
    if (csv == NULL || csv[0] == '\0') {
        return;
    }
    const char *p = csv;
    while (*p != '\0' && s_sim_ap_count < SIM_WIFI_MAX_APS) {
        char ssid[33] = { 0 };
        int rssi = -60;
        int enc = 1;
        int n = 0;
        /* 形如 "Home_WiFi:-45:1" —— SSID 不含 ':' 与 ';' */
        while (*p != '\0' && *p != ':' && *p != ';' && n < (int)sizeof(ssid) - 1) {
            ssid[n++] = *p++;
        }
        ssid[n] = '\0';
        if (*p == ':') {
            p++;
            rssi = atoi(p);
            while (*p != '\0' && *p != ':' && *p != ';') {
                p++;
            }
        }
        if (*p == ':') {
            p++;
            enc = (atoi(p) != 0) ? 1 : 0;
            while (*p != '\0' && *p != ':' && *p != ';') {
                p++;
            }
        }
        if (*p == ';') {
            p++;
        }
        if (n == 0) {
            continue;
        }
        struct WifiApInfo *ap = &s_sim_aps[s_sim_ap_count++];
        memset(ap, 0, sizeof(*ap));
        snprintf(ap->ssid, sizeof(ap->ssid), "%s", ssid);
        ap->rssi = rssi;
        ap->is_encrypted = (enc != 0);
        ap->is_saved = false;
    }
}

void wifi_sim_set_connect_result(int ok)
{
    s_sim_conn_ok = (ok != 0);
}

void wifi_sim_reset(void)
{
    memset(s_sim_aps, 0, sizeof(s_sim_aps));
    s_sim_ap_count = 0;
    s_sim_scan_pending = false;
    s_sim_scan_ready = false;
    s_sim_scan_seq = 0;
    s_sim_conn_pending = false;
    s_sim_conn_wait = 0;
    s_sim_conn_ok = false;
    s_sim_conn_seq = 0;
    s_sim_conn_result = 0;
    s_sim_saved_ssid[0] = '\0';
    s_sim_scan_injected = false;
}

void wifi_sim_set_saved_ssid(const char *ssid)
{
    if (ssid == NULL || ssid[0] == '\0') {
        s_sim_saved_ssid[0] = '\0';
        sim_state_set_wifi(0, "");
        return;
    }
    snprintf(s_sim_saved_ssid, sizeof(s_sim_saved_ssid), "%s", ssid);
    /* 顶栏也跟着变：真机上「连上了」与「已保存」是一起发生的。 */
    sim_state_set_wifi(1, s_sim_saved_ssid);
}

void wifi_sim_tick(void)
{
    /* 扫描出结果（真机：网络任务扫完 → 缓存发布 + 序号 +1） */
    if (s_sim_scan_pending) {
        s_sim_scan_pending = false;
        s_sim_scan_ready = true;
        s_sim_scan_seq++;
    }
    /* 连接出结果（真机：网络任务轮询到连上/超时 → 结果序号 +1） */
    if (s_sim_conn_pending) {
        s_sim_conn_wait--;
        if (s_sim_conn_wait <= 0) {
            s_sim_conn_pending = false;
            if (s_sim_conn_ok) {
                s_sim_conn_result = 1;
                snprintf(s_sim_saved_ssid, sizeof(s_sim_saved_ssid), "%s", s_sim_conn_ssid);
                /* 顶栏也跟着变（真机：net_poll_device_status 上报已连接） */
                sim_state_set_wifi(1, s_sim_saved_ssid);
            } else {
                s_sim_conn_result = -1;
                sim_state_set_wifi(0, "");
            }
            s_sim_conn_seq++;
        }
    }
}

/* 网络状态 —— host 侧默认返回"未配网"的稳态，让首页进正常分支；
 * 配网仿真注入之后，这里才会返回真实的保存/结果状态。 */
bool net_wifi_get_saved_ssid(char *out, size_t cap)
{
    if (out && cap) out[0] = '\0';
    if (s_sim_saved_ssid[0] == '\0') {
        return false;
    }
    snprintf(out, cap, "%s", s_sim_saved_ssid);
    return true;
}
bool net_is_paired(void) { return false; }
uint32_t net_wifi_connect_result_seq(void) { return s_sim_conn_seq; }
int net_wifi_connect_result(void) { return s_sim_conn_result; }
void net_wifi_request_scan(void)
{
    /* 宿主从没注入过热点 → 保持改动前的行为：不出结果（golden 基准帧不变）。
     * 注入过之后：每次扫描都要出结果（可能是 0 个 —— 真机「扫完一个都没扫到」
     * 也是一种结果，UI 要能显示「附近没搜到无线网络」）。 */
    if (s_sim_scan_injected) {
        s_sim_scan_pending = true;
        s_sim_scan_ready = false;
    }
}
int net_wifi_service_scan(void) { return 0; }
int net_wifi_get_cached_scan(struct WifiApInfo *out, int max_count)
{
    if (out == NULL || max_count <= 0) {
        return 0;
    }
    if (!s_sim_scan_ready) {
        return 0;
    }
    int n = (s_sim_ap_count < max_count) ? s_sim_ap_count : max_count;
    memcpy(out, s_sim_aps, (size_t)n * sizeof(struct WifiApInfo));
    return n;
}
bool net_wifi_scan_cache_ready(void) { return s_sim_scan_ready; }
uint32_t net_wifi_scan_seq(void) { return s_sim_scan_seq; }
bool net_wifi_submit_connect(const char *ssid, const char *password)
{
    (void)password;
    if (ssid == NULL || ssid[0] == '\0') {
        return false;
    }
    snprintf(s_sim_conn_ssid, sizeof(s_sim_conn_ssid), "%s", ssid);
    s_sim_conn_pending = true;
    s_sim_conn_wait = 2;   /* 延后 2 格出结果：中间那几帧是"正在连接" */
    return true;
}
/* ---- 模拟设备的自身状态（WiFi / 电量）----
 *
 * 真机上这份快照由网络任务写（`net_poll_device_status()`，src/net/net_api.cpp:725），
 * 但 host / WASM 根本没编 net_api.cpp —— 整个 net 层被本文件替代。
 * 所以「设备自身状态」由 sim_state.h 承担：宿主写、这里读。
 *
 * 返回 true = 有一份有效快照（UI 会用它更新顶栏）。
 * 返回 false = 快照无效，UI 沿用上一份（与真机撞上写入时同义）。
 */
bool net_get_device_status(net_device_status_t *out)
{
    if (out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));

    char ssid[33] = { 0 };
    int connected = sim_state_get_wifi(ssid, (int)sizeof(ssid));
    /* WifiConnState 的数值与 wifi_model.c 的 WIFI_CHIP_* 一致（0..3 对齐），
     * 固件那边直接把它喂给 wifi_model_format_chip()，不在这里翻译文案。 */
    out->wifi_state = connected ? 3 /* WIFI_STATE_CONNECTED */ : 0 /* WIFI_STATE_DISCONNECTED */;
    memcpy(out->ssid, ssid, sizeof(out->ssid));
    out->battery_soc = sim_state_battery_soc();
    return true;
}
void voice_capture_interrupt(void) {}

QueueHandle_t hal_net_request_queue(void) { return host_net_queue(); }

/* ---- 取景预览帧池（F4-1）：host 没有摄像头，造一张测试图 ---- */
/* 测试图 = 竖直渐变 + 绿色边框 + 红色十字。像素按 **LVGL 缓冲的字节序**写
   （byte0 = 高字节），这样 host 出图的颜色与真机走同一条通道。 */
static uint8_t s_preview_pattern[PREVIEW_BYTES];
static bool s_preview_pattern_ready = false;

static void preview_pattern_build(void)
{
    if (s_preview_pattern_ready) {
        return;
    }
    s_preview_pattern_ready = true;
    int x;
    int y;
    for (y = 0; y < PREVIEW_H; y++) {
        for (x = 0; x < PREVIEW_W; x++) {
            uint8_t r = (uint8_t)(x * 255 / (PREVIEW_W - 1));
            uint8_t g = (uint8_t)(y * 255 / (PREVIEW_H - 1));
            uint8_t b = 128;
            if (x < 3 || x >= PREVIEW_W - 3 || y < 3 || y >= PREVIEW_H - 3) {
                r = 22; g = 101; b = 52;
            }
            if ((abs(x - PREVIEW_W / 2) < 30 && abs(y - PREVIEW_H / 2) < 3) ||
                (abs(y - PREVIEW_H / 2) < 30 && abs(x - PREVIEW_W / 2) < 3)) {
                r = 180; g = 35; b = 24;
            }
            uint16_t c = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
            size_t o = (size_t)(y * PREVIEW_W + x) * 2;
            s_preview_pattern[o] = (uint8_t)(c >> 8);
            s_preview_pattern[o + 1] = (uint8_t)(c & 0xFF);
        }
    }
}

bool preview_pool_take(uint8_t *out_index)
{
    preview_pattern_build();
    if (out_index == NULL) {
        return false;
    }
    *out_index = 0;
    return true;
}

uint8_t *preview_pool_pixels(uint8_t index)
{
    preview_pattern_build();
    (void)index;
    return s_preview_pattern;
}

static bool s_preview_active = false;

void preview_pool_set_active(bool active)
{
    s_preview_active = active;
}

bool preview_pool_is_active(void)
{
    return s_preview_active;
}

void preview_pool_release(uint8_t index)
{
    (void)index;
}

/* ---- AF 状态机（L-3）：host 没有摄像头，桩成「永远对焦中」 ---- */
static int s_af_polls = 0;

hal_status_t hal_camera_af_start(void) { s_af_polls = 0; return HAL_OK; }

af_state_t hal_camera_af_state(void)
{
    /* host 没有摄像头：造状态 —— 第 1 次查 = 对焦中，之后 = 已合焦。
       这样基准帧能看到对焦框的两种视觉（黄框 / 绿框收紧）。 */
    s_af_polls++;
    return (s_af_polls == 1) ? AF_STATE_FOCUSING : AF_STATE_FOCUSED;
}

/*
 * 模拟相机：host 没有摄像头，但「拍题导学」必须真的走一遍
 * （相机 → JPEG → net 请求 → 网关 → 大模型 → 页面）。
 * 这里备一张固定的题目图（host_test_jpeg.c），当作抓拍结果投进网络队列。
 */
#include "host_test_jpeg.h"

hal_status_t hal_photo_request_submit(const char *session_id, uint8_t want_uxga, uint8_t identify,
                                      const char *pack_id, const char *card_id)
{
    (void)want_uxga;
    net_request_t req = {};
    req.op = NET_OP_SOLVE;
    if (session_id) { snprintf(req.session_id, sizeof(req.session_id), "%s", session_id); }
    if (pack_id) { snprintf(req.pack_id, sizeof(req.pack_id), "%s", pack_id); }
    if (card_id) { snprintf(req.card_id, sizeof(req.card_id), "%s", card_id); }
    req.jpg = (uint8_t *)malloc(host_test_jpeg_len);
    if (req.jpg == NULL) {
        return HAL_ERR_INVALID;
    }
    memcpy(req.jpg, host_test_jpeg, host_test_jpeg_len);
    req.jpg_len = host_test_jpeg_len;
    if (xQueueSend(hal_net_request_queue(), &req, 0) != pdTRUE) {
        free(req.jpg);
        return HAL_ERR_INVALID;
    }
    return HAL_OK;
}

/* ------------------------------------------------------------------ 协议层桩 */

/* net_req.c 的真实实现要用 net_client.c 的 base64（mbedtls 依赖太重，不进 host）。
 * 只在**上行编码**路径用到；下行解析（nr_parse_weather / nr_parse_solve_result）
 * 走的是 net_req.c 自己的 JSON 解析，**真实实现已在 build.sh 里编入**。 */
#ifndef HOST_NET_MODE
/* 门禁模式（默认）：host 不调用任何 mbedtls 函数，base64 用空壳桩，
   于是 host 构建**零系统包**、自足。
   模拟器模式（--net）：编入固件真实的 net_client.c —— 那里有真 base64。 */
nc_status_t nc_base64_encode(const uint8_t *in, size_t len, char *out, size_t out_cap, size_t *out_len)
{
    (void)in; (void)len;
    if (out && out_cap) out[0] = '\0';
    if (out_len) *out_len = 0;
    return NC_OK;
}
#endif

/* ------------------------------------------------------------------ 网络桩 */

#include "net_api.h"

bool net_clock_is_unverified(void) { return false; }

/* ------------------------------------------------------------------ 模拟设备状态
 *
 * 「模拟屏顶栏的 WiFi 格」代表**模拟屏到服务端这段链路**：
 * 浏览器能取到心跳应答 = 这段链路通。
 *
 * 默认未连接 —— 与改动前的画面完全一致；宿主显式设置后才变「已连接」。
 */
static int s_sim_wifi_connected = 0;
static char s_sim_wifi_ssid[33] = { 0 };

void sim_state_set_wifi(int connected, const char *ssid)
{
    s_sim_wifi_connected = connected ? 1 : 0;
    if (ssid == NULL) {
        s_sim_wifi_ssid[0] = '\0';
        return;
    }
    size_t n = strlen(ssid);
    if (n >= sizeof(s_sim_wifi_ssid)) {
        n = sizeof(s_sim_wifi_ssid) - 1;
    }
    memcpy(s_sim_wifi_ssid, ssid, n);
    s_sim_wifi_ssid[n] = '\0';
}

int sim_state_get_wifi(char *out_ssid, int out_cap)
{
    if (out_ssid != NULL && out_cap > 0) {
        size_t n = strlen(s_sim_wifi_ssid);
        if (n >= (size_t)out_cap) {
            n = (size_t)out_cap - 1;
        }
        memcpy(out_ssid, s_sim_wifi_ssid, n);
        out_ssid[n] = '\0';
    }
    return s_sim_wifi_connected;
}

int sim_state_battery_soc(void)
{
    /* 与 hal_power_read_battery() 桩返回的 soc 一致（80）——
     * 真机上电量走 I2C，host 侧没有那根总线。 */
    return 80;
}

/* EPUB 漫画阅读器：host 渲染器只画 UI 骨架，不真解 zip/JPEG（桩）。 */
#include "epub_reader.h"
extern "C" {
bool epub_open(const char *path) { (void)path; return false; }
void epub_close(void) {}
int epub_page_count(void) { return 0; }
bool epub_is_rtl(void) { return false; }
bool epub_render_page(int index) { (void)index; return false; }
const uint16_t *epub_framebuffer(void) { return NULL; }
}
