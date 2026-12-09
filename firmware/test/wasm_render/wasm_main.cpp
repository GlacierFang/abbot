/*
 * WASM 目标 —— 浏览器内直接跑固件 UI 本体（Step 3 终态）
 *
 * 存在理由（PLAN-sim-echo-architecture.md「三步落地」Step 3）:
 *   Step 2 的 host 渲染器要靠服务端中转帧（浏览器 → 服务端 → host 进程 → 帧 → 浏览器），
 *   延迟高、链路长。终态是把**同一份固件 UI**编成 WASM，浏览器内直接渲染，
 *   帧与手势都不再往返服务端。
 *
 * 接缝与 host 侧**完全相同**（这是本文件最重要的性质）:
 *   src/ui/ui_display_port.cpp 的 ui_flush_cb → hal_display_blit_rgb565(x,y,w,h,rgb565)
 *   → 本文件写进内存帧缓冲 s_fb（与 test/host_render/host_render.cpp 同一套字节序）。
 *   浏览器侧 JS 从 WASM 堆里读这段帧缓冲 → 解码 → 贴 canvas。
 *   换句话说：**帧的生产路径与 host 完全一致**，只是搬运方式从 pipe 变成 WASM 内存。
 *   固件 UI 的绘制逻辑一行不用改，LVGL 8.3.11 与 include/lv_conf.h 也不改。
 *
 * 输入侧同理：浏览器键鼠 → JS → abbotsim_gesture() → ui_router_handle_gesture()
 *   （固件源码里的真入口，不是另写一套导航逻辑）。
 *
 * 与 host 渲染器的差别只有三处:
 *   1. 编译目标 native → wasm32（emcc）
 *   2. 帧出口 pipe → WASM 内存（JS 直接读）
 *   3. 时间源 真实单调时钟 → emscripten_get_now()（JS 单调时钟）
 */
#include <emscripten/emscripten.h>
#include <emscripten/html5.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "Arduino.h" /* host_stubs/Arduino.h */
#include "esp_heap_caps.h"

#include "board_config.h"
#include "hal_interfaces.h"
#include "lvgl.h"
#include "sim_state.h"
#include "ui_display_port.h"
#include "ui_pages.h"
#include "ui_router.h"

#define WASM_SCREEN_W LCD_WIDTH
#define WASM_SCREEN_H LCD_HEIGHT
#define WASM_FRAME_BYTES (WASM_SCREEN_W * WASM_SCREEN_H * 2)

/* ------------------------------------------------------------------ 帧缓冲 */

/*
 * RGB565 小端（与 LV_COLOR_16_SWAP=1 + ST7796 的写入顺序一致）——
 * 与 test/host_render/host_render.cpp 的 put_px() 逐字节相同。
 * 浏览器侧解码见 server/web/index.html 的同一口径：
 *   byte0 = RRRRR GGG(高3位)、byte1 = GGG(低3位) BBBBB
 */
static uint8_t s_fb[WASM_FRAME_BYTES];
static uint32_t s_fb_touched = 0;

static inline void put_px(int x, int y, uint16_t rgb565)
{
    if (x < 0 || y < 0 || x >= WASM_SCREEN_W || y >= WASM_SCREEN_H) {
        return;
    }
    size_t off = ((size_t)y * WASM_SCREEN_W + (size_t)x) * 2;
    s_fb[off + 0] = (uint8_t)(rgb565 & 0xFF);
    s_fb[off + 1] = (uint8_t)(rgb565 >> 8);
    s_fb_touched++;
}

/* ------------------------------------------------------------------ HAL 桩 */

extern "C" {

/* UI 层的像素出口 —— 写进内存帧缓冲，不碰 SPI。 */
void hal_display_blit_rgb565(int x, int y, int w, int h, const uint16_t *pixels)
{
    if (!pixels || w <= 0 || h <= 0) {
        return;
    }
    for (int row = 0; row < h; row++) {
        const uint16_t *src = pixels + (size_t)row * (size_t)w;
        for (int col = 0; col < w; col++) {
            put_px(x + col, y + row, src[col]);
        }
    }
}

hal_status_t hal_display_init(void) { return HAL_OK; }
hal_status_t hal_display_flush(void) { return HAL_OK; }
hal_status_t hal_display_set_backlight(uint8_t level) { (void)level; return HAL_OK; }
uint8_t hal_display_get_backlight(void) { return 3; }

} /* extern "C" */

/* LVGL 断言失败处理器（lvconf/lv_conf.h 里把 LV_ASSERT_HANDLER 指向这里） */
extern "C" void lv_host_assert_fail(const char *file, int line)
{
    fprintf(stderr, "LVGL 断言失败: %s:%d\n", file ? file : "?", line);
    fflush(stderr);
    abort();
}

/* esp_heap_caps 桩的实现（host_stubs/esp_heap_caps.h 只声明，未声明 C 链接） */
void *heap_caps_malloc(size_t size, uint32_t caps)
{
    (void)caps;
    return malloc(size);
}
void *heap_caps_realloc(void *ptr, size_t size, uint32_t caps)
{
    (void)caps;
    return realloc(ptr, size);
}
void heap_caps_free(void *ptr) { free(ptr); }
size_t heap_caps_get_free_size(uint32_t caps)
{
    (void)caps;
    return 32u * 1024u * 1024u;
}

/* ------------------------------------------------------------------ Arduino 桩实现 */

bool psramFound(void) { return false; } /* 无 PSRAM → 走 SRAM 分支 */

/* 真实单调时钟 —— 固件里的超时/长按计时都读 millis()。 */
unsigned long millis(void)
{
    return (unsigned long)emscripten_get_now();
}
void delay(unsigned long ms)
{
    /* WASM 里没有真阻塞等待；用 busy wait 会拖死事件循环。
     * 固件 UI 里的 delay() 只出现在启动序列，交由调用方的 tick 推进。 */
    (void)ms;
}
uint32_t esp_get_free_heap_size(void) { return 200u * 1024u; }
uint32_t esp_get_minimum_free_heap_size(void) { return 150u * 1024u; }

/* ------------------------------------------------------------------ JS 接口 */

/*
 * 导出的接口（emcc -s EXPORTED_FUNCTIONS）：
 *   abbotsim_init()        初始化显示口 + 页面 + 路由，并先跑若干帧完成布局
 *   abbotsim_tick(ms)      推进固件时间线并重绘（JS 定时器调用）
 *   abbotsim_gesture(code) 注入手势（code 与 ui_gesture_t 一致）
 *   abbotsim_set_wifi()    设置模拟设备的 WiFi 状态（顶栏那格的来源）
 *   abbotsim_frame()       返回帧缓冲在 WASM 堆里的指针
 *   abbotsim_frame_len()   帧缓冲字节数（320*480*2）
 *   abbotsim_page()        当前页面号（调试用）
 *   abbotsim_pixels()      已刷像素数（自检用）
 */

extern "C" {

EMSCRIPTEN_KEEPALIVE void abbotsim_init(void)
{
    /* 1. 起 LVGL 显示口（固件原文件，只把 flush 目标换成内存帧缓冲） */
    ui_display_port_init();

    /* 2. 用当前活动屏幕当页面根容器 —— 与固件 ui_router_init() 完全一致 */
    lv_obj_t *root = lv_scr_act();
    lv_obj_set_size(root, WASM_SCREEN_W, WASM_SCREEN_H);
    lv_obj_set_style_pad_all(root, 0, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);

    /* 3. 页面与路由 */
    ui_pages_init(root);
    ui_router_go(PAGE_HOME);

    /* 4. 跑若干帧，让 LVGL 完成布局与绘制 */
    for (int i = 0; i < 12; i++) {
        lv_timer_handler();
        lv_tick_inc(20);
    }
    lv_refr_now(NULL);
}

EMSCRIPTEN_KEEPALIVE void abbotsim_tick(uint32_t ms)
{
    /* 让固件自己的时间线往前走：lv_tick 推进 + ui_router 周期任务 */
    lv_tick_inc(ms);
    ui_router_tick();
    for (int i = 0; i < 6; i++) {
        lv_timer_handler();
    }
    /* 强制同步重绘 —— 与 host serve 循环同一处理 */
    lv_refr_now(NULL);
}

EMSCRIPTEN_KEEPALIVE void abbotsim_gesture(int code)
{
    if (code <= GESTURE_NONE || code > GESTURE_LONG) {
        return;
    }
    ui_router_handle_gesture((ui_gesture_t)code);

    /* 手势之后必须重绘 —— 与 host serve 循环完全同一处理。
     * 少了这段，手势已经改了固件内部状态，但帧缓冲还是旧的 → 画面看起来没动。 */
    ui_router_tick();
    for (int i = 0; i < 6; i++) {
        lv_timer_handler();
    }
    lv_refr_now(NULL);
}

EMSCRIPTEN_KEEPALIVE void abbotsim_inject_reply(int32_t biz_code, int payload_ptr, int payload_len)
{
    /* 网络应答注入口 —— 模拟屏代劳「传输」的那一跳。
     *
     * 真机：  net 层收到回包 → ui_router_handle_net_reply()
     * 模拟屏：浏览器从服务端拿到明文应答 → 写进 WASM 堆 → 本函数 →
     *         同样进 ui_router_handle_net_reply()
     *
     * 所以固件的解析（nr_parse_weather）、状态机（UI_WX_*）与显示策略
     * 一行不用改 —— 本函数存在的全部意义就是省掉真机的网络栈。
     */
    if (payload_ptr == 0 || payload_len <= 0) {
        return;
    }
    char *payload = (char *)(uintptr_t)payload_ptr;
    ui_router_handle_net_reply(biz_code, payload, (uint32_t)payload_len);

    /* 应答可能改了天气显示 → 重绘（与手势后同一处理） */
    ui_router_tick();
    for (int i = 0; i < 6; i++) {
        lv_timer_handler();
    }
    lv_refr_now(NULL);
}

EMSCRIPTEN_KEEPALIVE void abbotsim_set_wifi(int connected, int ssid_ptr, int ssid_len)
{
    /* 模拟设备的 WiFi 状态 —— 顶栏中格的来源。
     *
     * 真机：  ESP32 驱动 → net_api 的 g_wifi_state → 状态快照
     *         → wifi_model_format_chip() → 顶栏文案
     * 模拟屏：浏览器告知「这段链路通不通 + SSID 叫什么」→ 本函数写入模拟状态
     *         → 桩的 net_get_device_status() 读它 → 同一条固件链路出文案
     *
     * 固件侧零改动：文案仍是固件的 wifi_model_format_chip() 生成的。
     */
    char ssid[33];
    if (ssid_ptr != 0 && ssid_len > 0) {
        int n = ssid_len < 32 ? ssid_len : 32;
        memcpy(ssid, (const void *)(uintptr_t)ssid_ptr, (size_t)n);
        ssid[n] = '\0';
    } else {
        ssid[0] = '\0';
    }
    sim_state_set_wifi(connected, ssid);

    /* 顶栏每秒刷一次（ui_router_tick 内）—— 这里立刻走一次 tick + 重绘，
     * 让状态变化马上上屏，不必等下一个 1 秒周期。 */
    ui_router_tick();
    for (int i = 0; i < 6; i++) {
        lv_timer_handler();
    }
    lv_refr_now(NULL);
}

EMSCRIPTEN_KEEPALIVE const uint8_t *abbotsim_frame(void)
{
    return s_fb;
}

EMSCRIPTEN_KEEPALIVE int abbotsim_frame_len(void)
{
    return (int)sizeof(s_fb);
}

EMSCRIPTEN_KEEPALIVE int abbotsim_page(void)
{
    return (int)ui_router_current();
}

EMSCRIPTEN_KEEPALIVE int abbotsim_pixels(void)
{
    return (int)s_fb_touched;
}

} /* extern "C" */
