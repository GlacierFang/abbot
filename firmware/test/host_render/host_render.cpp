/*
 * host 侧模拟器 —— 把**固件 UI 本体**渲染出来的 LVGL 帧缓冲导出为 PNG
 *
 * 存在理由（abbot/doc + PLAN-sim-echo-architecture.md）:
 *   模拟屏不再维护一套手写 JS 界面去"复刻"固件 UI，而是**回显固件自己的输出**。
 *   本文件是这条链路的最小闭环：同一份 LVGL 8.3.11 + 同一份内嵌位图字体 +
 *   同一份 src/ui/*.cpp，在 host 上渲染成 PNG。
 *   改一行固件 UI → 这里重新编译 → PNG 立刻变。不存在第二份 UI 实现。
 *
 * 接缝在哪:
 *   src/ui/ui_display_port.cpp 的 ui_flush_cb 把像素搬运委托给
 *   hal_display_blit_rgb565(x, y, w, h, rgb565) —— UI 层不碰 SPI。
 *   所以 host 侧只需实现 hal_display_blit_rgb565 写进内存帧缓冲，
 *   **固件 UI 的绘制逻辑一行都不用改**。
 *
 * 用法:
 *   bash test/host_render/build.sh              # 编译 + 渲染 + 转 PNG
 */
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#include "Arduino.h" /* host_stubs/Arduino.h */
#include "esp_heap_caps.h"

#include "board_config.h"
#include "host_clock.h"
#include "hal_interfaces.h"
#include "hal_shared.h"
#include "lvgl.h"
#include "ui_display_port.h"
#include "ui_boot_screen.h"
#include "ui_pages.h"

/* 模拟设备的网络任务（host_net.cpp）—— 真联网关：登记 + 真 HTTP + 真加密 */
extern "C" void host_net_init(void);
extern "C" bool host_net_pump(void);
#include "ui_router.h"
#include "wifi_sim.h"

/* ------------------------------------------------------------------ 帧缓冲 */

#define HOST_SCREEN_W LCD_WIDTH
#define HOST_SCREEN_H LCD_HEIGHT

/* RGB565 小端（与 LV_COLOR_16_SWAP=1 + ST7796 的写入顺序一致） */
static uint8_t s_fb[HOST_SCREEN_W * HOST_SCREEN_H * 2];
static uint32_t s_fb_touched = 0; /* 被刷过的像素数，用于自检 */

static inline void put_px(int x, int y, uint16_t rgb565)
{
    if (x < 0 || y < 0 || x >= HOST_SCREEN_W || y >= HOST_SCREEN_H) {
        return;
    }
    size_t off = ((size_t)y * HOST_SCREEN_W + (size_t)x) * 2;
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
    _exit(8);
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

/* 真实单调时钟 —— 固件里的超时/长按计时都读 millis()，
 * 用假计数器会让「60 秒无操作退出」这类逻辑永远不触发。 */
static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

unsigned long millis(void)
{
    static uint64_t s_boot = 0;
    uint64_t n = now_ms();
    if (s_boot == 0) {
        s_boot = n;
    }
    return (unsigned long)(n - s_boot);
}
void delay(unsigned long ms) { (void)ms; }
uint32_t esp_get_free_heap_size(void) { return 200u * 1024u; }
uint32_t esp_get_minimum_free_heap_size(void) { return 150u * 1024u; }

/* ------------------------------------------------------------------ 死转看门狗 */

/*
 * LVGL 8 的 LV_ASSERT_HANDLER 默认 while(1)，加上固件 lv_conf.h 里 LV_USE_LOG 0，
 * 任何失败都会**静默死转**。host 渲染绝不允许挂住构建 —— 这里装一个看门狗，
 * 到点就把真实调用栈打出来（配合 -g / -rdynamic，符号名是准的）。
 */
static void host_watchdog(int)
{
    void *frames[64];
    int n = backtrace(frames, 64);
    fprintf(stderr, "\n=== host_render 看门狗触发：疑似死转，真实调用栈 ===\n");
    backtrace_symbols_fd(frames, n, STDERR_FILENO);
    fprintf(stderr, "=== 栈结束 ===\n");
    _exit(9);
}

static void host_install_watchdog(unsigned seconds)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = host_watchdog;
    sigaction(SIGALRM, &sa, nullptr);
    alarm(seconds);
}

/* serve 模式下不能一装就 alarm(25) —— 空闲等命令会被误杀。
 * 改成每条命令前重新武装，处理完立刻解除。 */
static void host_arm_watchdog(unsigned seconds)
{
    alarm(seconds);
}
static void host_disarm_watchdog(void)
{
    alarm(0);
}

/* ------------------------------------------------------------------ 对象树自检 */

static void dump_top(lv_obj_t * root, const char * tag)
{
    uint32_t n = lv_obj_get_child_cnt(root);
    fprintf(stderr, "--- %s: root %dx%d, 顶层子节点 %u 个 ---\n", tag,
            (int)lv_obj_get_width(root), (int)lv_obj_get_height(root), n);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *c = lv_obj_get_child(root, i);
        fprintf(stderr, "  [%2u] hidden=%d size=%dx%d children=%u\n", i,
                lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN) ? 1 : 0,
                (int)lv_obj_get_width(c), (int)lv_obj_get_height(c),
                lv_obj_get_child_cnt(c));
    }
}

/* ------------------------------------------------------------------ 渲染主流程 */

static void dump_raw(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "host_render: 无法写 %s\n", path);
        exit(2);
    }
    fwrite(s_fb, 1, sizeof(s_fb), f);
    fclose(f);
    fprintf(stderr, "host_render: 帧缓冲 %dx%d RGB565 → %s（被刷像素 %u）\n",
            HOST_SCREEN_W, HOST_SCREEN_H, path, s_fb_touched);
}

/* ------------------------------------------------------------------ 帧通道 */

/*
 * 帧与日志必须分道：
 *   固件里的 Serial.printf（host_stubs 里映射成 printf）写的是 **stdout**，
 *   如果帧也走 stdout，二进制帧里会混进 ASCII 文本 → 浏览器看到花屏。
 *   所以：stdout 整体重定向到 stderr，帧改走**专用 fd**（客户端用 pipe 传入，
 *   fd 号由环境变量 ABBOT_FRAME_FD 指定，默认 3）。
 */
static int s_frame_fd = 3;

static void host_open_frame_channel(void)
{
    const char *env = getenv("ABBOT_FRAME_FD");
    if (env && *env) {
        s_frame_fd = (int)strtol(env, nullptr, 10);
    }
    /* 文本日志全部转到 stderr */
    dup2(STDERR_FILENO, STDOUT_FILENO);
    if (fcntl(s_frame_fd, F_GETFD) == -1) {
        fprintf(stderr, "[serve] 错误：未提供帧通道 fd %d\n", s_frame_fd);
        exit(2);
    }
}

/* 写满 n 字节才算写成功（pipe 短写是常态） */
static void host_write_frame(const void *buf, size_t n)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (n > 0) {
        ssize_t w = write(s_frame_fd, p, n);
        if (w <= 0) {
            fprintf(stderr, "[serve] 帧写入失败\n");
            exit(3);
        }
        p += w;
        n -= (size_t)w;
    }
}

/*
 * 迁移期回显协议（stdin 命令 → stdout 帧）:
 *   stdin 每行一条命令；处理完立刻把**一整帧** RGB565（320*480*2 字节）写到 stdout。
 *   固定长度 → 服务端按长度读，永远不会错位；调试信息一律走 stderr。
 *
 *   gesture CLICK|UP|DOWN|LEFT|RIGHT|LONG   注入固件自己的手势入口
 *                                           ui_router_handle_gesture()
 *   tick                                    只推进时间并重绘
 *   quit                                    退出
 *
 * 注意：手势注入点是**固件源码里的真入口**，不是另写一套导航逻辑。
 * 摇杆/键盘最终都汇到同一个 ui_router_handle_gesture()。
 */
static bool gesture_from_name(const char *name, ui_gesture_t *out)
{
    if (!name) {
        return false;
    }
    if (strcmp(name, "CLICK") == 0) { *out = GESTURE_CLICK; return true; }
    if (strcmp(name, "UP") == 0)    { *out = GESTURE_UP;    return true; }
    if (strcmp(name, "DOWN") == 0)  { *out = GESTURE_DOWN;  return true; }
    if (strcmp(name, "LEFT") == 0)  { *out = GESTURE_LEFT;  return true; }
    if (strcmp(name, "RIGHT") == 0) { *out = GESTURE_RIGHT; return true; }
    if (strcmp(name, "LONG") == 0)  { *out = GESTURE_LONG;  return true; }
    return false;
}

/*
 * 摇杆事件层 —— 与真机 hal_joystick.cpp 的事件类型一一对应。
 *
 * 为什么不在浏览器里直接发 gesture：
 *   真机的链路是 HAL(hal_joystick) → joystick_event_t → ui_router_handle_joystick()
 *   → ui_router_handle_gesture()。HAL 那一层负责**按压归类**（30ms 消抖、
 *   400ms 进入连发、150ms 连发周期、600ms 长按），UI 层严禁自行计时。
 *   如果浏览器直接发 gesture，就等于把 HAL 的职责搬到了浏览器 —— 迟早与真机分家。
 *   所以这里提供 **joy** 命令：浏览器描述"用户做了什么"（按住/松开/长按），
 *   由 host 侧按 HAL 的同一套规则生成 joystick_event_t，再喂进同一个入口。
 */
static bool joy_event_from_name(const char *name, joystick_event_type_t *out)
{
    if (name == NULL) {
        return false;
    }
    if (strcmp(name, "UP") == 0)    { *out = JOY_EVENT_UP; return true; }
    if (strcmp(name, "DOWN") == 0)  { *out = JOY_EVENT_DOWN; return true; }
    if (strcmp(name, "LEFT") == 0)  { *out = JOY_EVENT_LEFT; return true; }
    if (strcmp(name, "RIGHT") == 0) { *out = JOY_EVENT_RIGHT; return true; }
    if (strcmp(name, "REPEAT") == 0) { *out = JOY_EVENT_REPEAT; return true; }
    if (strcmp(name, "CLICK") == 0) { *out = JOY_EVENT_CLICK; return true; }
    if (strcmp(name, "LONG_PRESS_START") == 0) { *out = JOY_EVENT_LONG_PRESS_START; return true; }
    if (strcmp(name, "LONG_PRESS_END") == 0)   { *out = JOY_EVENT_LONG_PRESS_END; return true; }
    return false;
}

/* 复位后要不要在这一帧刷开机画面（见 serve 循环末尾） */
static bool s_boot_pending = false;

static int host_serve_loop(void)
{
    /* 行缓冲要放得下 "reply <biz> <json payload>" —— 云端应答是整段 JSON。 */
    char line[16384];
    uint64_t last_tick = now_ms();

    fprintf(stderr, "[serve] 就绪，等命令（gesture/tick/quit）\n");
    fflush(stderr);

    /* 先出一帧：客户端拿到第一帧就能显示，不靠命令触发。
     * 协议约定：**每条命令对应一帧**，客户端按固定长度读，永远不会错位。 */
    host_write_frame(s_fb, sizeof(s_fb));

    while (fgets(line, sizeof(line), stdin) != NULL) {
        char cmd[32] = {0};
        char arg[256] = {0};
        int n = sscanf(line, "%31s %255s", cmd, arg);
        if (n < 1) {
            continue;
        }
        if (strcmp(cmd, "quit") == 0) {
            break;
        }

        host_arm_watchdog(10);

        if (strcmp(cmd, "gesture") == 0) {
            ui_gesture_t g = GESTURE_NONE;
            if (!gesture_from_name(arg, &g)) {
                fprintf(stderr, "[serve] 未知手势: %s\n", arg);
                host_disarm_watchdog();
                continue;
            }
            ui_router_handle_gesture(g);
        }

        /* ---- 摇杆事件层（与真机 HAL 同一入口）----
         *
         * 浏览器描述"用户做了什么"，按压归类（消抖/连发/长按）由 HAL 规则决定。
         * 这里直接把 joystick_event_t 喂进 ui_router_handle_joystick()，
         * 与真机 tasks.cpp 的调用完全一致。 */
        if (strcmp(cmd, "joy") == 0) {
            joystick_event_type_t et = JOY_EVENT_NONE;
            if (!joy_event_from_name(arg, &et)) {
                fprintf(stderr, "[serve] 未知摇杆事件: %s\n", arg);
                host_disarm_watchdog();
                continue;
            }
            joystick_event_t ev;
            ev.type = et;
            ev.hold_ms = 0;
            ev.delta = 0;
            /* 可选：hold 毫秒数（长按时长），放在参数里 */
            unsigned long hold = 0;
            if (sscanf(line, "%*s %*s %lu", &hold) == 1) {
                ev.hold_ms = (uint32_t)hold;
            }
            ui_router_handle_joystick(&ev);
        }

        /* ---- 直达任意页面（调试用）----
         *
         * 走固件自己的 ui_router_go() / ui_router_go_book()，
         * 不绕过页面构建（cursor 复位、数据刷新都在函数里）。
         * id < 100 = 13 个主页面；>= 100 = 书籍子页面（PAGE_BOOKSHELF 起）。 */
        if (strcmp(cmd, "page") == 0) {
            long id = strtol(arg, nullptr, 10);
            if (id >= 100) {
                /*
                 * 书籍子页面的枚举值本身就是 100 起的
                 * （PAGE_BOOKSHELF = 100，见 include/ui_router.h），
                 * 而 ui_page_root_book() 用 `idx = page - PAGE_BOOKSHELF` 取下标。
                 * 所以这里**原样传**，不能再减 100 ——
                 * 减了会让 idx 变成负数 → root 为 NULL → 画面根本不变。
                 */
                ui_router_go_book((ui_book_page_t)id);
            } else if (id >= 0 && id < (long)PAGE_COUNT) {
                ui_router_go((ui_page_t)id);
            } else {
                fprintf(stderr, "[serve] 未知页面 id: %s\n", arg);
                host_disarm_watchdog();
                continue;
            }
        }

        /* ---- 灌一条云端应答（调试内容用）----
         *
         * 走固件自己的 ui_router_handle_net_reply() —— 与真机收到网关应答
         * 时的入口是同一个。payload 是整段 JSON（天气/解析结果/学科包…）。 */
        if (strcmp(cmd, "reply") == 0) {
            long biz = strtol(arg, nullptr, 10);
            /* payload = 命令行里第二个空格之后的全部内容（JSON 里也有空格） */
            const char *payload = NULL;
            const char *sp = strchr(line, ' ');
            if (sp) {
                sp = strchr(sp + 1, ' ');   /* 跳过 biz 码 */
                if (sp) {
                    payload = sp + 1;
                    while (*payload == ' ') {
                        payload++;
                    }
                }
            }
            if (payload == NULL || *payload == '\0') {
                fprintf(stderr, "[serve] reply 缺 payload\n");
                host_disarm_watchdog();
                continue;
            }
            /* UI 层接管 payload 所有权（真机上是 net 层 malloc 的） */
            size_t plen = strlen(payload);
            char *owned = (char *)malloc(plen + 1);
            if (owned == NULL) {
                fprintf(stderr, "[serve] reply payload 分配失败\n");
                host_disarm_watchdog();
                continue;
            }
            memcpy(owned, payload, plen + 1);
            ui_router_handle_net_reply((int32_t)biz, owned, (uint32_t)plen);
        }

        /* ---- 灌一个学科包（调试内容用）----
         *
         * 走固件自己的 ui_router_handle_cards() —— 与真机收到卡片集时同一个入口。
         * 用来把翻卡页驱动到「**有卡片**」的状态：这时菜单项应该出现、
         * 卡片正文应该显示题干。F6-1 的两态（空状态 / 有卡片）就是这么验的。 */
        if (strcmp(cmd, "cards") == 0) {
            int cn = (arg[0] != '\0') ? atoi(arg) : 3;
            if (cn < 1) { cn = 1; }
            if (cn > CARDS_MAX_COUNT) { cn = CARDS_MAX_COUNT; }
            card_pack_t *pack = (card_pack_t *)heap_caps_malloc(sizeof(card_pack_t), 0);
            if (pack == NULL) {
                fprintf(stderr, "[serve] cards 分配失败\n");
                host_disarm_watchdog();
                continue;
            }
            memset(pack, 0, sizeof(*pack));
            snprintf(pack->pack_id, sizeof(pack->pack_id), "m7_geo");
            pack->count = cn;
            for (int i = 0; i < cn; i++) {
                card_item_t *it = &pack->items[i];
                snprintf(it->id, sizeof(it->id), "ch1-c%d", i + 1);
                /* 用字库里有的字（tools/font_charset.txt）——
                   缺字形会显示成方块，污染基准帧。 */
                snprintf(it->question, sizeof(it->question), "求长方形的面积");
                snprintf(it->answer, sizeof(it->answer), "长宽的积等于面积。");
                snprintf(it->hint, sizeof(it->hint), "如同数格子一样。");
            }
            ui_router_handle_cards(pack, CARDS_OK);
        }

        /* ---- drive the voice status line (F4-4) ----
         *
         * Calls the firmware's own ui_router_set_voice_status() -- the same
         * entry the UI core uses when the net task reports progress (kind=8)
         * and when playback finishes (kind=7).
         * Usage: voice fetching | voice playing | voice failed | voice none */
        if (strcmp(cmd, "voice") == 0) {
            int vstate = UI_VOICE_STATE_NONE;
            if (strcmp(arg, "fetching") == 0) {
                vstate = UI_VOICE_STATE_FETCHING;
            } else if (strcmp(arg, "playing") == 0) {
                vstate = UI_VOICE_STATE_PLAYING;
            } else if (strcmp(arg, "failed") == 0) {
                vstate = UI_VOICE_STATE_FAILED;
            }
            ui_router_set_voice_status(vstate);
        }

        /* ---- 钉死时钟（像素级比对的前提）----
         *
         * epoch <= 0 → 回到系统实时钟（默认行为不变）。 */
        /* ---- 注入 Wi-Fi 配网仿真（F3-3 走查）----
         *
         * 用法:
         *   wifi aps "Home_WiFi:-45:1;Guest:-72:0"   注入扫描到的热点
         *   wifi connect ok | wifi connect fail        设定下一次连接的结果
         *
         * 走查「扫描 → 选网 → 输密码 → 连接 → 成功/失败」用；
         * 固件 UI 代码一行不改，跑的是固件自己的入口。 */
        /* ---- 模拟设备出厂状态：bare（裸机）/ online（已配网已联网）----
         *
         * 这不是「伪造设备界面」：界面与流程仍由固件自己的代码跑，
         * 这里只改**设备的初始状态**（像换了一台出厂裸机 / 一台用过的机器）。
         */
        if (strcmp(cmd, "device") == 0) {
            char sub[32] = {0};
            if (sscanf(line, "%*s %31s", sub) != 1) {
                fprintf(stderr, "[serve] device 缺子命令（bare|online）\n");
                host_disarm_watchdog();
                continue;
            }
            if (strcmp(sub, "bare") == 0) {
                wifi_sim_set_saved_ssid("");
                fprintf(stderr, "[serve] 模拟设备 = 裸机（未配网）\n");
            } else if (strcmp(sub, "online") == 0) {
                const char *sp = strchr(line, ' ');
                char buf[33] = {0};
                if (sp) {
                    sp = strchr(sp + 1, ' ');
                    if (sp) {
                        sp++;
                        while (*sp == ' ') { sp++; }
                        size_t n = 0;
                        while (sp[n] != '\0' && sp[n] != '\n' && sp[n] != '\r' && n < sizeof(buf) - 1) { n++; }
                        memcpy(buf, sp, n);
                        buf[n] = '\0';
                    }
                }
                wifi_sim_set_saved_ssid(buf[0] ? buf : "abbot-sim");
                fprintf(stderr, "[serve] 模拟设备 = 已配网已联网（%s）\n", buf);
            } else {
                fprintf(stderr, "[serve] 未知 device 子命令: %s\n", sub);
                host_disarm_watchdog();
                continue;
            }
        }

        if (strcmp(cmd, "wifi") == 0) {
            char sub[32] = {0};
            if (sscanf(line, "%*s %31s", sub) != 1) {
                fprintf(stderr, "[serve] wifi 缺子命令\n");
                host_disarm_watchdog();
                continue;
            }
            if (strcmp(sub, "aps") == 0) {
                /* 参数 = 行里第 3 个空格之后的全部内容。
                 * 注意 fgets 保留了行尾换行，且用户可能给 SSID 加了引号 ——
                 * 两者都要去掉，否则 "" 会被当成一个名叫「"」的热点。 */
                const char *sp = strchr(line, ' ');
                if (sp) {
                    sp = strchr(sp + 1, ' ');
                }
                char csv[512] = {0};
                if (sp) {
                    sp++;
                    while (*sp == ' ') {
                        sp++;
                    }
                    size_t n = 0;
                    while (sp[n] != '\0' && sp[n] != '\n' && sp[n] != '\r' && n < sizeof(csv) - 1) {
                        n++;
                    }
                    memcpy(csv, sp, n);
                    csv[n] = '\0';
                    /* 去掉包住整个参数的一对引号 */
                    if (n >= 2 && csv[0] == '"' && csv[n - 1] == '"') {
                        memmove(csv, csv + 1, n - 2);
                        csv[n - 2] = '\0';
                    }
                }
                wifi_sim_set_aps(csv);
                fprintf(stderr, "[serve] 已注入热点: %s\n", csv[0] ? csv : "(一个都没有)");
            } else if (strcmp(sub, "connect") == 0) {
                int ok = (strstr(line, "fail") != NULL) ? 0 : 1;
                wifi_sim_set_connect_result(ok);
                fprintf(stderr, "[serve] 下次连接结果: %s\n", ok ? "成功" : "失败");
            } else {
                fprintf(stderr, "[serve] 未知 wifi 子命令: %s\n", sub);
                host_disarm_watchdog();
                continue;
            }
        }

        if (strcmp(cmd, "clock") == 0) {
            long long epoch = strtoll(arg, nullptr, 10);
            host_clock_set_fixed((int64_t)epoch);
            fprintf(stderr, "[serve] 时钟 = %s\n",
                    epoch > 0 ? "已钉死" : "跟随系统");
        }

        /* ---- 复位到首页 ---- */
        if (strcmp(cmd, "reset") == 0) {
            /*
             * 复位 = 模拟一次重启，所以要把所有页面藏起来再进首页。
             *
             * 为什么不能只调 ui_router_go(PAGE_HOME)：
             *   固件的 ui_router_go() → ui_show_page() 只对**新**页面
             *   clear_flag(HIDDEN)，**不隐藏旧页**（只有 ui_router_go_book()
             *   会藏旧页）。旧页 root 是后来建的同级对象，绘制顺序在上面 ——
             *   于是"从后面某页回首页"时，画面上仍然是那一页。
             *   这是固件层的真实缺陷（真机同样如此，见 doc 待办），
             *   不是模拟屏的问题；但"复位"必须给出重启级的干净画面，
             *   所以这里显式藏掉全部页面再进首页。
             */
            for (int i = 0; i < (int)PAGE_COUNT; i++) {
                lv_obj_t *r = ui_page_root((ui_page_t)i);
                if (r != NULL) {
                    lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);
                }
            }
            for (int i = 0; i < (int)(PAGE_BOOK_COUNT - PAGE_BOOKSHELF); i++) {
                lv_obj_t *r = ui_page_root_book((ui_book_page_t)(PAGE_BOOKSHELF + i));
                if (r != NULL) {
                    lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);
                }
            }
            /* 复位 = 重启 → 重走**固件自己的**开机判定
             * （裸机 → 首次引导页；已配网 → 首页），
             * 不是这里硬跳首页 —— 否则复位就把首次开机流程跳没了。 */
            ui_router_boot_decide();
            ui_pages_home_reset();
            /* 这一帧给「开机画面」，下一帧重绘回首屏。
             * 开机图必须在**重绘之后**才刷（否则会被 LVGL 的重绘盖掉），
             * 所以这里只挂个标志，帧输出前再刷。 */
            lv_obj_invalidate(lv_scr_act());
            s_boot_pending = true;
        }

        /* 网络任务：取一个请求发给网关；回包到了就交给 UI（画面可能变化） */
        if (host_net_pump()) {
            /* UI 已更新 —— 强制整屏重绘（下面的 lv_refr_now 会把新画面刷出来） */
            lv_obj_invalidate(lv_scr_act());
        }

        /* 让固件自己的时间线往前走：lv_tick 推进 + ui_router 周期任务 */
        wifi_sim_tick();   /* Wi-Fi 配网仿真推进一格（真机：网络任务在跑） */
        uint64_t t = now_ms();
        uint64_t delta = t - last_tick;
        if (delta > 0) {
            lv_tick_inc((uint32_t)delta);
            last_tick = t;
        }
        ui_router_tick();
        for (int i = 0; i < 6; i++) {
            lv_timer_handler();
        }
        /* 强制同步重绘: lv_timer_handler 里的刷新定时器默认 ~30ms 才跑一次，
         * 连续两条命令落在同一毫秒内时不会触发 → 画面不更新。
         * lv_refr_now 立即把脏区画完，回显才是即时的。 */
        lv_refr_now(NULL);

        /* 复位后这一帧给「开机画面」（真机：重启 → 先开机图 → 再 UI 首屏） */
        if (s_boot_pending) {
            s_boot_pending = false;
            ui_boot_screen_show();
            /* 开机图盖住了屏 → 让 LVGL 下一帧把 UI 重绘回来 */
            lv_obj_invalidate(lv_scr_act());
        }

        /* 出一帧 */
        host_write_frame(s_fb, sizeof(s_fb));

        host_disarm_watchdog();
    }
    return 0;
}

int main(int argc, char **argv)
{
    bool serve = false;
    bool verbose = false;
    const char *out_raw = "/tmp/abbot_host_home.rgb565";

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--serve") == 0) {
            serve = true;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            verbose = true;
        } else {
            out_raw = argv[i];
        }
    }

    if (!serve) {
        host_install_watchdog(25);
    } else {
        /* serve 模式：只装 handler，不装固定 alarm —— 空闲等命令不该被杀。
         * 每条命令前重新武装（host_arm_watchdog）。 */
        host_install_watchdog(0);
        host_open_frame_channel();
    }

    /* 模拟设备的网络任务（真联网关）：登记 + 后台发请求 */
    if (serve) {
        host_net_init();
    }

    fprintf(stderr, "[stage] 1 ui_display_port_init\n");
    /* 1. 起 LVGL 显示口（固件原文件，只把 flush 目标换成内存帧缓冲） */
    ui_display_port_init();

    fprintf(stderr, "[stage] 2 lv_scr_act\n");
    /* 2. 用**当前活动屏幕**当页面根容器 —— 与固件 ui_router_init() 完全一致
     *    （ui_router.cpp:1090 就是 lv_scr_act() → ui_pages_init(scr)）。
     *    注意: 不能用 lv_obj_create(NULL) —— LVGL 8 里那是**新建一块屏**，
     *    不是活动屏，页面挂在上面永远不会被渲染（表现为全屏单色）。
     */
    lv_obj_t *root = lv_scr_act();
    lv_obj_set_size(root, HOST_SCREEN_W, HOST_SCREEN_H);
    lv_obj_set_style_pad_all(root, 0, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);

    /*
     * 模拟设备的状态（host 侧仿真，不是固件逻辑）：
     *   默认「已配网 + 已联网」—— 面板的用途是硬件到位前**预览功能**，
     *   裸机（未配网）会停在首次引导页，功能一个都点不到。
     *   ABBOT_SIM_NO_WIFI=1 → 回到裸机：开机画面 → 首次引导 → 配网流程。
     */
    {
        const char *online = getenv("ABBOT_SIM_ONLINE");
        const char *ssid = getenv("ABBOT_SIM_SSID");
        if (online && online[0] == '1') {
            wifi_sim_set_saved_ssid((ssid && ssid[0]) ? ssid : "abbot-sim");
            fprintf(stderr, "[stage] 0 模拟设备 = 已配网已联网\n");
        } else {
            /* 默认**裸机**：未配网、未登记 —— 于是开机后走固件自己的
             * 首次引导 → 配网流程（面板要能复现整条开机链路）。
             * 想直接进首页：管理台「模拟设备环境」里点「已配网已联网」，
             * 或启动时给 ABBOT_SIM_ONLINE=1。 */
            wifi_sim_set_saved_ssid("");
            fprintf(stderr, "[stage] 0 模拟设备 = 裸机（首次开机流程）\n");
        }
    }

    fprintf(stderr, "[stage] 3 ui_router_init（固件自己的开机判定）\n");
    /*
     * 用**固件自己的开机入口** ui_router_init()：
     *   它按「NVS 里有没有已保存 Wi-Fi / 有没有登记」决定首屏
     *   （已配过网 → 首页；裸机 → 首次引导），真机走的就是这条路径。
     *   模拟屏不该另写一套开机逻辑（那才会与固件分家）。
     *   注意 ui_router_init() 内部会调 ui_pages_init(scr)，
     *   所以这里**不再**单独调 ui_pages_init（否则页面会建两遍）。
     */
    ui_router_init();

    fprintf(stderr, "[stage] 3.5 对象树（ui_router_init 后）\n");
    if (verbose) {
        dump_top(root, "after ui_router_init");
    }

    fprintf(stderr, "[stage] 5 lv_timer_handler loop\n");
    /* 3. 跑若干帧，让 LVGL 完成布局与绘制 */
    for (int i = 0; i < 12; i++) {
        lv_timer_handler();
        lv_tick_inc(20);
    }
    fprintf(stderr, "[stage] 6 dump\n");

    if (serve) {
        /*
         * 开机画面（doc/02 §3.1）：真机通电后先显示开机图，
         * 之后 UI 首帧盖住它 —— 顺序不能反。
         * 面板因此**从开机画面开始**，与真机开机顺序一致。
         *
         * blit 之后必须 invalidate 一次：LVGL 不知道被开机图盖住过，
         * 不让它重绘的话，首帧之后就一直是开机图，UI 首屏出不来。
         */
        fprintf(stderr, "[stage] 4 开机画面\n");
        ui_boot_screen_show();
        lv_obj_invalidate(lv_scr_act());
        return host_serve_loop();
    }

    dump_raw(out_raw);

    if (s_fb_touched == 0) {
        fprintf(stderr, "host_render: 失败 —— 一像素都没刷出来\n");
        return 3;
    }
    return 0;
}
