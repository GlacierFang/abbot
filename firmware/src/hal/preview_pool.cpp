/**
 * preview_pool.cpp —— 取景预览帧池（双缓冲 + 两条下标队列，F4-1）
 *
 * 契约: include/preview_pool.h。
 *
 * 核心规矩：**相机只往 UI 已经归还的缓冲里写**
 *   - free 队列里才有下标 → 那一帧没人看 → 可以随便填；
 *   - 填好塞进 ready 队列 → UI 取走显示；
 *   - UI 看完了塞回 free 队列 → 相机可以覆盖它。
 *
 * 两条队列只传**下标**（1 字节），不传指针 —— 指针都在本文件里，谁都改不了。
 */
#include "preview_pool.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <string.h>

static const char *TAG = "preview";

/* 两个缓冲：各 138KB，放 PSRAM。 */
#define PREVIEW_BUF_COUNT 2

static uint8_t *s_buf[PREVIEW_BUF_COUNT] = {NULL, NULL};
static QueueHandle_t s_q_ready = NULL;  /* 相机 → UI：这一帧可以看了 */
static QueueHandle_t s_q_free = NULL;   /* UI → 相机：这一帧可以覆盖了 */
static volatile bool s_active = false;  /* 预览开关 */

void preview_pool_init(void)
{
    if (s_q_ready != NULL) {
        return;
    }
    s_q_ready = xQueueCreate(PREVIEW_BUF_COUNT, sizeof(uint8_t));
    s_q_free = xQueueCreate(PREVIEW_BUF_COUNT, sizeof(uint8_t));
    if (s_q_ready == NULL || s_q_free == NULL) {
        Serial.printf("[%s] queue create failed\n", TAG);
        return;
    }
    int i;
    for (i = 0; i < PREVIEW_BUF_COUNT; i++) {
        s_buf[i] = (uint8_t *)heap_caps_malloc(PREVIEW_BYTES, MALLOC_CAP_SPIRAM);
        if (s_buf[i] == NULL) {
            Serial.printf("[%s] buffer %d alloc failed\n", TAG, i);
            continue;
        }
        memset(s_buf[i], 0, PREVIEW_BYTES);
        uint8_t idx = (uint8_t)i;
        xQueueSend(s_q_free, &idx, 0);
    }
    Serial.printf("[%s] init: %d buffers, %dx%d RGB565\n", TAG, PREVIEW_BUF_COUNT,
                  PREVIEW_W, PREVIEW_H);
}

void preview_pool_set_active(bool active)
{
    s_active = active;
}

bool preview_pool_is_active(void)
{
    return s_active;
}

bool preview_pool_acquire(uint8_t *out_index)
{
    if (s_q_free == NULL || out_index == NULL) {
        return false;
    }
    uint8_t idx = 0;
    /* 非阻塞：没有空缓冲就丢这一帧（取景宁可丢帧也别堆积延迟） */
    if (xQueueReceive(s_q_free, &idx, 0) != pdTRUE) {
        return false;
    }
    if (s_buf[idx] == NULL) {
        return false;
    }
    *out_index = idx;
    return true;
}

bool preview_pool_commit(uint8_t index)
{
    if (s_q_ready == NULL || index >= PREVIEW_BUF_COUNT || s_buf[index] == NULL) {
        return false;
    }
    if (xQueueSend(s_q_ready, &index, 0) != pdTRUE) {
        return false;
    }
    return true;
}

void preview_pool_give_back(uint8_t index)
{
    preview_pool_release(index);
}

bool preview_pool_take(uint8_t *out_index)
{
    if (s_q_ready == NULL || out_index == NULL) {
        return false;
    }
    uint8_t idx = 0;
    if (xQueueReceive(s_q_ready, &idx, 0) != pdTRUE) {
        return false;
    }
    *out_index = idx;
    return true;
}

uint8_t *preview_pool_pixels(uint8_t index)
{
    if (index >= PREVIEW_BUF_COUNT) {
        return NULL;
    }
    return s_buf[index];
}

void preview_pool_release(uint8_t index)
{
    if (s_q_free == NULL || index >= PREVIEW_BUF_COUNT || s_buf[index] == NULL) {
        return;
    }
    xQueueSend(s_q_free, &index, 0);
}
