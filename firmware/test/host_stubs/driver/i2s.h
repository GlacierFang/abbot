/**
 * driver/i2s.h 主机侧 stub —— 只为让 host g++ 语法检查通过，签名对齐 ESP-IDF v4.4。
 * 真实实现由 ESP-IDF 提供；本 stub 只保证类型/常量/签名一致。
 */
#ifndef ABBOT_STUB_DRIVER_I2S_H
#define ABBOT_STUB_DRIVER_I2S_H

#include <cstddef>
#include <cstdint>

#include "esp_err.h"

typedef int i2s_port_t;
#define I2S_NUM_0 ((i2s_port_t)0)
#define I2S_NUM_1 ((i2s_port_t)1)

typedef enum {
    I2S_MODE_MASTER = 1,
    I2S_MODE_SLAVE = 2,
    I2S_MODE_TX = 4,
    I2S_MODE_RX = 8
} i2s_mode_t;

typedef enum {
    I2S_BITS_PER_SAMPLE_16BIT = 16,
    I2S_BITS_PER_SAMPLE_24BIT = 24,
    I2S_BITS_PER_SAMPLE_32BIT = 32
} i2s_bits_per_sample_t;

typedef enum {
    I2S_CHANNEL_FMT_RIGHT_LEFT = 0,
    I2S_CHANNEL_FMT_ALL_RIGHT,
    I2S_CHANNEL_FMT_ALL_LEFT,
    I2S_CHANNEL_FMT_ONLY_RIGHT,
    I2S_CHANNEL_FMT_ONLY_LEFT
} i2s_channel_fmt_t;

typedef enum {
    I2S_COMM_FORMAT_STAND_I2S = 0x01,
    I2S_COMM_FORMAT_STAND_MSB,
    I2S_COMM_FORMAT_STAND_PCM_SHORT,
    I2S_COMM_FORMAT_STAND_PCM_LONG,
    I2S_COMM_FORMAT_STAND_MAX
} i2s_comm_format_t;

#ifndef ESP_INTR_FLAG_LEVEL1
#define ESP_INTR_FLAG_LEVEL1 (1 << 1)
#endif

typedef struct {
    i2s_mode_t mode;
    uint32_t sample_rate;
    i2s_bits_per_sample_t bits_per_sample;
    i2s_channel_fmt_t channel_format;
    i2s_comm_format_t communication_format;
    int intr_alloc_flags;
    int dma_buf_count;
    int dma_buf_len;
    bool use_apll;
    bool tx_desc_auto_clear;
} i2s_config_t;

typedef struct {
    int mck_io_num;
    int bck_io_num;
    int ws_io_num;
    int data_out_num;
    int data_in_num;
} i2s_pin_config_t;

esp_err_t i2s_driver_install(i2s_port_t i2s_num, const i2s_config_t *i2s_config,
                             int queue_size, void *i2s_queue);
esp_err_t i2s_driver_uninstall(i2s_port_t i2s_num);
esp_err_t i2s_set_pin(i2s_port_t i2s_num, const i2s_pin_config_t *pin);
esp_err_t i2s_read(i2s_port_t i2s_num, void *dest, size_t size, size_t *bytes_read,
                   uint32_t timeout);
esp_err_t i2s_write(i2s_port_t i2s_num, const void *src, size_t size, size_t *bytes_written,
                    uint32_t timeout);

#endif /* ABBOT_STUB_DRIVER_I2S_H */
