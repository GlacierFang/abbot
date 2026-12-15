/**
 * esp_sleep.h —— **主机侧 stub**，只为让 `src/hal/hal_power.cpp` 能在 host g++ 上做语法检查。
 *
 * 签名抄自 ESP-IDF **4.4** 的 `components/esp_sleep/include/esp_sleep.h`：
 *   - `esp_sleep_enable_ext0_wakeup(gpio_num_t, int)`    —— 外部引脚唤醒源
 *   - `esp_sleep_enable_timer_wakeup(uint64_t)`          —— 定时唤醒源（微秒）
 *   - `esp_light_sleep_start(void)` / `esp_deep_sleep_start(void)`
 * 主机侧只做 `-fsyntax-only`，不链接、不实现。
 */
#ifndef ABBOT_STUB_ESP_SLEEP_H
#define ABBOT_STUB_ESP_SLEEP_H

#include <stdint.h>
#include "esp_err.h"

/* ESP-IDF 的 gpio_num_t 通常是枚举；stub 只要类型完整、转换合法即可。 */
typedef enum {
    GPIO_NUM_0 = 0,
} gpio_num_t;

typedef enum {
    ESP_SLEEP_WAKEUP_UNDEFINED = 0,
} esp_sleep_wakeup_cause_t;

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t esp_sleep_enable_ext0_wakeup(gpio_num_t gpio_num, int level);
esp_err_t esp_sleep_enable_timer_wakeup(uint64_t time_in_us);
esp_err_t esp_light_sleep_start(void);
void esp_deep_sleep_start(void);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_STUB_ESP_SLEEP_H */
