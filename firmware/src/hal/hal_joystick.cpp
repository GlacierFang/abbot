/**
 * hal_joystick.cpp —— 双轴摇杆五向事件与防误触状态机
 *
 * 契约: abbot/doc/02 §3.4
 *   - VRx = GPIO2 (ADC1_CH1), VRy = GPIO3 (ADC1_CH2), SW = GPIO0 (INPUT_PULLUP)
 *   - 开机 300ms 内连采 20 次取均值作动态中点（机械回中误差自愈）
 *   - 死区 ±650 滞回判定（doc/02 §3.4 与 §五 防线表 #3）
 *   - 短按 30ms~600ms(不含) 于释放瞬间判定 CLICK；>=600ms 触发
 *     LONG_PRESS_START，松开瞬间触发 LONG_PRESS_END
 *   - **不产出双击事件**（doc/02 §3.4 已废除 250ms 双击窗口）
 *   - 开机屏蔽 SW 事件 500ms（与长按阈值无关，二者不可混用）
 *
 * 本文件是 HAL 唯一裁定按压归类的地方，UI 层严禁自行计时判定。
 */
#include <Arduino.h>

#include "board_config.h"
#include "hal_interfaces.h"
#include "hal_shared.h"

static const char *TAG = "hal_joy";

/* 死区滞回：进入方向用 ENTER，离开方向用 EXIT。
 * EXIT 比 ENTER 小一档，避免临界抖动来回跳。
 * （doc/02 §3.4 只锁定 ±650 这个进入阈值，退出阈值是实现细节） */
#define JOY_DEADBAND_ENTER JOY_ADC_DEADBAND
#define JOY_DEADBAND_EXIT  (JOY_ADC_DEADBAND - 200)

/* 方向连发：首次触发后等 400ms 进入连发，之后每 150ms 一次 */
#define JOY_REPEAT_DELAY_MS 400
#define JOY_REPEAT_PERIOD_MS 150

/* SW 消抖：短于 30ms 的按压视为抖动丢弃 */
#define JOY_DEBOUNCE_MS 30
/* 开机屏蔽 SW 事件的静默窗口 */
#define JOY_BOOT_BLIND_MS 500

enum { DIR_NONE = 0, DIR_UP, DIR_DOWN, DIR_LEFT, DIR_RIGHT };

static int s_center_x = JOY_ADC_CENTER;
static int s_center_y = JOY_ADC_CENTER;
static bool s_calibrated = false;

static int s_dir = DIR_NONE;
static uint32_t s_dir_first_ms = 0;
static uint32_t s_next_repeat_ms = 0;

static bool s_sw_pressed = false;
static bool s_sw_long_fired = false;
static bool s_sw_ignore_release = false;
static uint32_t s_sw_down_ms = 0;
static uint32_t s_boot_ms = 0;

static void joy_post(joystick_event_type_t type, uint32_t hold_ms, int32_t delta)
{
    joystick_event_t ev;
    ev.type = type;
    ev.hold_ms = hold_ms;
    ev.delta = delta;
    QueueHandle_t q = hal_joystick_queue();
    if (q == NULL) {
        return;
    }
    /* 队列满就丢弃本事件 —— 摇杆事件是瞬时信号，堆积没有意义，
     * 宁可丢也不阻塞采样任务（doc/02 §4.1：界面永不阻塞）。 */
    if (xQueueSend(q, &ev, 0) != pdTRUE) {
        Serial.printf("[%s] joystick queue full, drop %d\n", TAG, (int)type);
    }
}

hal_status_t hal_joystick_init(void)
{
    pinMode((uint8_t)JOY_PIN_SW, INPUT_PULLUP);
    analogSetPinAttenuation(JOY_PIN_VRX, ADC_11db);
    analogSetPinAttenuation(JOY_PIN_VRY, ADC_11db);

    s_boot_ms = millis();

    /* 动态中点校准：开机 300ms 内连采 20 次，取**中位数**。
     * 用中位数而不是均值：开机瞬间若手指搭在摇杆上，均值会被明显带偏，
     * 中位数只受少量异常样本影响。同时把离散度打出来，
     * 离散过大说明校准时摇杆没静止，下次开机建议松手。 */
    const uint32_t t0 = millis();
    int sx[20];
    int sy[20];
    int n = 0;
    while (millis() - t0 < 300 && n < 20) {
        sx[n] = analogRead(JOY_PIN_VRX);
        sy[n] = analogRead(JOY_PIN_VRY);
        n++;
        delay(10);
    }
    if (n > 0) {
        for (int i = 1; i < n; i++) {          /* 插入排序：n<=20，够用且无额外内存 */
            int v = sx[i];
            int j = i - 1;
            while (j >= 0 && sx[j] > v) { sx[j + 1] = sx[j]; j--; }
            sx[j + 1] = v;
            v = sy[i];
            j = i - 1;
            while (j >= 0 && sy[j] > v) { sy[j + 1] = sy[j]; j--; }
            sy[j + 1] = v;
        }
        s_center_x = sx[n / 2];
        s_center_y = sy[n / 2];
        s_calibrated = true;
    } else {
        s_center_x = JOY_ADC_CENTER;
        s_center_y = JOY_ADC_CENTER;
        s_calibrated = false;
    }

    const int spread_x = (n > 0) ? (sx[n - 1] - sx[0]) : 0;
    const int spread_y = (n > 0) ? (sy[n - 1] - sy[0]) : 0;
    Serial.printf("[%s] center=(%d,%d) samples=%d spread=(%d,%d)%s\n", TAG,
                  s_center_x, s_center_y, n, spread_x, spread_y,
                  (spread_x > 300 || spread_y > 300) ? "  <- 校准期间摇杆未静止" : "");

    /* 诊断重挂（2026-12-14）：实测 VRx 引脚电压 1.61V 正常、与 GPIO2 导通，
     * 但 ADC 读出来只有 581 且乱跳 —— 说明信号到了但 ADC 没采到这脚。
     * 这里重新把两脚设为 INPUT、重挂 ADC 再采一轮：
     *   重挂后读数正常   → 引脚复用状态被别处改过（软件）；
     *   仍然漂/仍然低   → 引脚或 ADC 通道被损坏（硬件）。 */
    if (spread_x > 300 || spread_y > 300) {
        pinMode((uint8_t)JOY_PIN_VRX, INPUT);
        pinMode((uint8_t)JOY_PIN_VRY, INPUT);
        analogSetPinAttenuation(JOY_PIN_VRX, ADC_11db);
        analogSetPinAttenuation(JOY_PIN_VRY, ADC_11db);
        (void)analogRead(JOY_PIN_VRX);
        (void)analogRead(JOY_PIN_VRY);
        int lo = 4095, hi = 0, lo2 = 4095, hi2 = 0;
        int m = 0;
        const uint32_t t1 = millis();
        while (millis() - t1 < 200 && m < 8) {
            int a = analogRead(JOY_PIN_VRX);
            int b = analogRead(JOY_PIN_VRY);
            if (a < lo) lo = a;
            if (a > hi) hi = a;
            if (b < lo2) lo2 = b;
            if (b > hi2) hi2 = b;
            m++;
            delay(10);
        }
        Serial.printf("[%s] 重挂 ADC 后: x=%d..%d y=%d..%d (n=%d)\n",
                      TAG, lo, hi, lo2, hi2, m);
        /* 如果重挂后读数明显正常（离散 <300 且中点在合理区间），就用它当新中点，
         * 免得这次启动带着坏校准值继续跑（dx 会一直超阈值 → 方向乱跳）。 */
        if (m >= 4 && (hi - lo) < 300 && (lo + hi) / 2 > 500 && (lo + hi) / 2 < 3600) {
            s_center_x = (lo + hi) / 2;
            Serial.printf("[%s] 重挂后校准已修正: center_x=%d\n", TAG, s_center_x);
        }
    }

    s_dir = DIR_NONE;
    s_sw_pressed = false;
    s_sw_long_fired = false;
    return HAL_OK;
}

/* 依据当前偏移判定方向；滞回：已进入某方向时用 EXIT 阈值才允许退出 */
static int joy_pick_dir(int dx, int dy)
{
    const int enter = JOY_DEADBAND_ENTER;
    const int exit_ = JOY_DEADBAND_EXIT;

    if (s_dir != DIR_NONE) {
        int keep = exit_;
        switch (s_dir) {
        case DIR_UP:
            if (dy > keep) return DIR_UP;
            break;
        case DIR_DOWN:
            if (-dy > keep) return DIR_DOWN;
            break;
        case DIR_LEFT:
            if (-dx > keep) return DIR_LEFT;
            break;
        case DIR_RIGHT:
            if (dx > keep) return DIR_RIGHT;
            break;
        default:
            break;
        }
    }

    /* 无当前方向：按偏移绝对值大的轴优先判定 */
    int adx = dx < 0 ? -dx : dx;
    int ady = dy < 0 ? -dy : dy;
    if (ady >= adx) {
        if (ady > enter) {
            return (dy > 0) ? DIR_UP : DIR_DOWN;
        }
    } else {
        if (adx > enter) {
            return (dx > 0) ? DIR_RIGHT : DIR_LEFT;
        }
    }
    return DIR_NONE;
}

hal_status_t hal_joystick_poll(void)
{
    const uint32_t now = millis();

    /* ---------- 方向轴 ---------- */
    int dx = analogRead(JOY_PIN_VRX) - s_center_x;
    int dy = s_center_y - analogRead(JOY_PIN_VRY); /* 上推为正 */
    /* 轴映射：本机装配是"排针朝上"，摇杆模块的 X/Y 相对外壳转了 90°，
     * 真机实测（2026-12-14）：按下 上→判成右、右→判成上、下→判成左、左→判成下。
     * 四组现象正好等价于把两轴对调：dx=dy, dy=dx。
     * 换装配方向时把 JOY_AXIS_SWAP 置 0 即可回到按引脚直读。 */
#if JOY_AXIS_SWAP
    {
        const int t = dx;
        dx = dy;
        dy = t;
    }
#endif
#if JOY_INVERT_Y
    /* 真机第二轮：左右已正确，上下相反 —— 只翻垂直轴。 */
    dy = -dy;
#endif
    const int dir = joy_pick_dir(dx, dy);

    if (dir != s_dir) {
        if (dir == DIR_NONE) {
            s_dir = DIR_NONE;
        } else {
            s_dir = dir;
            s_dir_first_ms = now;
            s_next_repeat_ms = now + JOY_REPEAT_DELAY_MS;
            const int32_t delta = (dir == DIR_UP || dir == DIR_DOWN) ? (int32_t)dy : (int32_t)dx;
            joy_post((dir == DIR_UP)     ? JOY_EVENT_UP
                     : (dir == DIR_DOWN) ? JOY_EVENT_DOWN
                     : (dir == DIR_LEFT) ? JOY_EVENT_LEFT
                                         : JOY_EVENT_RIGHT,
                     0, delta);
        }
    } else if (s_dir != DIR_NONE && now >= s_next_repeat_ms) {
        s_next_repeat_ms = now + JOY_REPEAT_PERIOD_MS;
        const int32_t delta = (s_dir == DIR_UP || s_dir == DIR_DOWN) ? (int32_t)dy : (int32_t)dx;
        joy_post(JOY_EVENT_REPEAT, 0, delta);
    }

    /* ---------- SW 中心键 ---------- */
    const bool down = (digitalRead(JOY_PIN_SW) == LOW);
    const bool blind = (now - s_boot_ms) < JOY_BOOT_BLIND_MS;

    if (down && !s_sw_pressed) {
        s_sw_pressed = true;
        s_sw_down_ms = now;
        s_sw_long_fired = false;
    } else if (down && s_sw_pressed && !s_sw_long_fired) {
        if (now - s_sw_down_ms >= LONG_PRESS_MS) {
            s_sw_long_fired = true;
            if (!blind) {
                joy_post(JOY_EVENT_LONG_PRESS_START, now - s_sw_down_ms, 0);
            }
        }
    } else if (!down && s_sw_pressed) {
        s_sw_pressed = false;
        if (s_sw_ignore_release) {
            /* 唤醒时按的那一下只负责叫醒设备，不该当成点击 */
            s_sw_ignore_release = false;
            s_sw_long_fired = false;
            return HAL_OK;
        }
        const uint32_t held = now - s_sw_down_ms;
        if (!blind && held >= JOY_DEBOUNCE_MS) {
            if (s_sw_long_fired) {
                joy_post(JOY_EVENT_LONG_PRESS_END, held, 0);
            } else {
                /* 30ms ~ 600ms(不含) —— 短按确定，于释放瞬间判定 */
                joy_post(JOY_EVENT_CLICK, held, 0);
            }
        }
        s_sw_long_fired = false;
    }

    return HAL_OK;
}

/* 休眠唤醒后调用：清空事件队列，并丢弃“唤醒用的那一下按压”。
 * GPIO0 既是摇杆按键也是唤醒源 —— 不处理的话，每次唤醒都会被当成一次点击，
 * 落到首页第 0 格（拍题导学）直接跳进拍照页。 */
void hal_joystick_flush_after_wake(void)
{
    QueueHandle_t q = hal_joystick_queue();
    if (q != NULL) {
        joystick_event_t ev;
        while (xQueueReceive(q, &ev, 0) == pdTRUE) {
        }
    }
    s_dir = DIR_NONE;
    if (digitalRead(JOY_PIN_SW) == LOW) {
        s_sw_pressed = true;
        s_sw_down_ms = millis();
        s_sw_long_fired = true;      /* 不触发长按 */
        s_sw_ignore_release = true;  /* 松手也不触发点击 */
    } else {
        s_sw_pressed = false;
        s_sw_long_fired = false;
        s_sw_ignore_release = false;
    }
    Serial.println("[hal_joy] flush after wake");
}
