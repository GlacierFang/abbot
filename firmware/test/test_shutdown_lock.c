/**
 * test_shutdown_lock.c —— 关机锁的主机侧单测（hal_power.cpp 的真实实现 + 外部桩）
 *
 * 为什么单独测：用户真机现象「确认关机后屏幕黑了一下又亮白」。
 * 原因是关机流程里音频收尾 / 存储回包 / 残余事件仍在调
 * hal_power_note_activity()，把已经淡出的背光又点亮了。
 *
 * 不变式（关机确认 → 深睡之间）：
 *   1. hal_power_set_shutdown_lock(true) 之后，note_activity 不再点背光；
 *   2. 锁定时 tick_idle 不再降暗/进浅休眠（浅休眠唤醒会恢复背光 = 白屏）；
 *   3. 锁起来前，note_activity 的恢复行为不变（不能一刀切死背光）。
 *
 * 编译（CI 里同款命令）:
 *   gcc -Wall -Wextra -Werror -I test/host_stubs -I include -I src \
 *       test/test_shutdown_lock.c src/hal/hal_power.cpp \
 *       -o /tmp/test_shutdown_lock -lstdc++ -lm
 */
#include <stdio.h>
#include <string.h>

/* 这些头自带 extern "C" 保护 */
#include "hal_shared.h"
#include "hal_interfaces.h"
#include "preview_pool.h"
#include "esp_sleep.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, msg)                                                        \
    do {                                                                        \
        g_checks++;                                                             \
        if (!(cond)) {                                                          \
            g_failures++;                                                       \
            printf("FAIL line %d: %s\n", __LINE__, (msg));                      \
        }                                                                       \
    } while (0)

/* ---------- 桩：被 hal_power.cpp 调用的外部符号 ---------- */
static unsigned long g_now_ms = 0;
static int g_backlight_level = 3;
static int g_set_backlight_calls = 0;
static int g_light_sleep_calls = 0;

/* StubSerial 桩（Arduino.h 只声明，链接需要定义） */
StubSerial Serial;
size_t StubSerial::printf(const char *format, ...)
{
    (void)format;
    return 0;
}
size_t StubSerial::print(const char *s) { (void)s; return 0; }
size_t StubSerial::print(unsigned long n) { (void)n; return 0; }
size_t StubSerial::println(const char *s) { (void)s; return 0; }
size_t StubSerial::println(const char *s, int n) { (void)s; (void)n; return 0; }

BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait)
{
    (void)q; (void)item; (void)wait;
    return pdTRUE;
}

unsigned long millis(void) { return g_now_ms; }
void delay(unsigned long ms) { g_now_ms += ms; }

hal_status_t hal_display_set_backlight(uint8_t level)
{
    g_backlight_level = level;
    g_set_backlight_calls++;
    return HAL_OK;
}
uint8_t hal_display_get_backlight(void) { return (uint8_t)g_backlight_level; }
hal_status_t hal_display_init(void) { return HAL_OK; }
void hal_display_request_redraw(void) {}

bool hal_i2c_acquire(void) { return true; }
void hal_i2c_release(void) {}
void hal_i2c_reinstall(void) {}
bool hal_i2c_read_reg8_raw(uint8_t dev, uint8_t reg, uint8_t *out, size_t len)
{
    (void)dev;
    if (out == NULL || len < 2) return false;
    /* MAX17043：VCELL(0x02) 给 ~4.0V（原始值 51200 = 4.0V），SOC(0x04) 给 80%
     * —— 正常电量，避免 hal_power_init 走「低电保护」深睡分支。 */
    if (reg == 0x02) { out[0] = (uint8_t)(51200 >> 8); out[1] = (uint8_t)(51200 & 0xFF); }
    else if (reg == 0x04) { out[0] = (uint8_t)((80 * 256) >> 8); out[1] = (uint8_t)((80 * 256) & 0xFF); }
    else { out[0] = 0; out[1] = 0; }
    return true;
}
hal_status_t hal_audio_init(void) { return HAL_OK; }
void hal_joystick_flush_after_wake(void) {}
void preview_pool_set_active(bool active) { (void)active; }
QueueHandle_t hal_ui_command_queue(void) { return NULL; }
void hal_recover_after_sleep_stub(void) {}

/* esp_sleep 桩：浅休眠计数，深睡不返回（主机侧只记录） */
extern "C" {
esp_err_t esp_sleep_enable_ext0_wakeup(gpio_num_t gpio_num, int level)
{ (void)gpio_num; (void)level; return ESP_OK; }
esp_err_t esp_sleep_enable_timer_wakeup(uint64_t time_in_us)
{ (void)time_in_us; return ESP_OK; }
esp_err_t esp_light_sleep_start(void) { g_light_sleep_calls++; return ESP_OK; }
void esp_deep_sleep_start(void) {}
}

/* hal_recover_after_sleep 在 hal_power.cpp 内真实实现，但浅休眠桩不会真的唤醒；
 * 这里只关注「锁定时不进入浅休眠」。 */

static void reset(void)
{
    g_now_ms = 0;
    g_backlight_level = 3;
    g_set_backlight_calls = 0;
    g_light_sleep_calls = 0;
    hal_power_init();
    hal_power_set_sleep_minutes(10);       /* 文件级静态：init 不复位，显式恢复默认 */
    g_set_backlight_calls = 0;
    g_light_sleep_calls = 0;
}

int main(void)
{
    /* 1) 锁起来后，活动不再点背光 */
    reset();
    hal_display_set_backlight(0);          /* 模拟淡出到全黑 */
    g_set_backlight_calls = 0;
    hal_power_set_shutdown_lock(true);
    hal_power_note_activity();
    CHECK(g_set_backlight_calls == 0, "锁定后 note_activity 不应再动背光");
    CHECK(hal_display_get_backlight() == 0, "锁定后背光应保持全黑");

    /* 2) 锁起来后，空闲计时不降暗、不进浅休眠 */
    hal_power_set_sleep_minutes(1);
    g_now_ms += 300000;                    /* 5 分钟无操作 */
    hal_power_tick_idle();
    CHECK(g_light_sleep_calls == 0, "锁定后 tick_idle 不应进浅休眠");
    CHECK(hal_display_get_backlight() == 0, "锁定后 tick_idle 不应点亮背光");

    /* 3) 解锁（init 复位）后行为恢复：note_activity 仍会恢复背光
     *    休眠时长用默认 10 分钟 → 70s 只到「降暗」不到「休眠」。 */
    reset();
    g_now_ms += 70000;                     /* 70s：进入降暗态 */
    hal_power_tick_idle();
    CHECK(hal_display_get_backlight() == 1, "未锁定时 60s 后应降暗到 1 档");
    hal_power_note_activity();
    CHECK(hal_display_get_backlight() == 3, "未锁定时活动应恢复背光到原档位");

    /* 4) 已经是锁定状态的读数一致 */
    hal_power_set_shutdown_lock(true);
    CHECK(hal_power_is_shutdown_locked(), "is_shutdown_locked 应返回 true");
    hal_power_set_shutdown_lock(false);
    CHECK(!hal_power_is_shutdown_locked(), "解锁后应返回 false");

    printf("shutdown_lock: %d checks, %d failures\n", g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
