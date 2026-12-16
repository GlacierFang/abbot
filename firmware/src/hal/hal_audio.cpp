/**
 * hal_audio.cpp —— ICS43434 硅麦 + MAX98357 功放 半双工 I2S
 *
 * 契约: abbot/doc/02 §3.3
 * - 引脚：BCLK/SCK=41，LRCLK/WS=42，DIN(功放)=14，SD(硅麦)=1，统一挂 I2S_NUM_0
 * - 严格半双工状态机，杜绝总线冲突与回声：
 *   IDLE     —— 卸载 I2S DMA，功放静音，降低功耗
 *   RECORDING—— I2S_MODE_MASTER|I2S_MODE_RX，16000Hz，
 *               I2S_COMM_FORMAT_STAND_I2S（标准 Philips），
 *               通道槽宽 32-bit（右移 16 位取高 16-bit 有效 PCM），单声道
 *   PLAYING  —— **必须先 i2s_driver_uninstall(I2S_NUM_0) 释放 RX**，
 *               再以 I2S_MODE_MASTER|I2S_MODE_TX 重装（16000Hz/16-bit/Mono）
 * - ICS43434 专属时序：每次切入 RECORDING 启动 DMA 后，
 *   **强制丢弃前 30ms（480 个采样点）的唤醒瞬态**，
 *   消除上电"噗"声爆音与直流偏置漂移
 * - 录音缓冲在 PSRAM 预分配 320KB（硬上限 10 秒，主录音模块走 960KB 缓冲）
 * - 硅麦声道用宏 MIC_I2S_CHANNEL 适配，默认左声道
 *
 * 音量：MAX98357 是 D 类功放，**没有 I2C 音量寄存器**，
 * 板级引脚矩阵里也没有增益/静音脚，因此 1~5 档以软件增益实现
 * （对送入功放的 PCM 做定点缩放），不引入额外硬件依赖。
 */
#include <Arduino.h>
#include <driver/i2s.h>
#include <esp_heap_caps.h>
#include <SD_MMC.h>

#include "board_config.h"
#include "hal_interfaces.h"
#include "hal_shared.h"

static const char *TAG = "hal_audio";

/* 硅麦声道：默认左声道，一键可切右声道 */
#ifndef MIC_I2S_CHANNEL
#define MIC_I2S_CHANNEL I2S_CHANNEL_FMT_ONLY_LEFT
#endif

/* 录音（RX）槽格式：ICS43434 的 L/R 脚决定数据落在哪个槽，
 * 二合一模块一般把 L/R 接 GND，所以默认只取左槽。 */
#ifndef AUDIO_RX_CHANNEL
#define AUDIO_RX_CHANNEL MIC_I2S_CHANNEL
#endif

/* 播放（TX）槽格式：**两个槽都送同一份数据**。
 *
 * 为什么不用 ONLY_LEFT：MAX98357 的 SD_MODE 脚决定它播左还是播右，
 * 二合一模块上这个脚被板厂拉死，我们控制不了。若它被拉成"右声道"，
 * 而只往左槽送数据，右槽全 0 → **功放完全不出声，而且日志一切正常**。
 * 两个槽都送，选左选右都能出声，与模块接线无关。 */
#ifndef AUDIO_TX_CHANNEL
#define AUDIO_TX_CHANNEL I2S_CHANNEL_FMT_RIGHT_LEFT
#endif

/* 录音缓冲：10 秒 @16kHz/16bit 单声道 = 320000 字节 */
#define AUDIO_REC_BUF_BYTES (AUDIO_SAMPLE_RATE * AUDIO_BITS / 8 * 10)

/* 软件音量档位 1~5 → 增益 20% ~ 100% */
/* 上限收到 4/5：喇叭瞬间电流拉太猛会把供电顶下去（播报/响铃时屏幕闪）。 */
/* 2026-12-16：最高档从 4/5 封到 3/5。
 * 依据 1.0.26 真机日志：TTS 播到约 9.8s（997902 字节 wav）时 reset reason=9 (BROWNOUT)。
 * 小 wav（98826 字节）能播完 —— 说明是持续大音量时喇叭/功放的瞬时电流把电池电压顶穿，
 * 不是内存/看门狗。这里把峰值电流压下来（配合下面 audio_limit 的硬限幅）。 */
static const int kVolumeGain[6] = {0, 1, 2, 3, 3, 3};

/* 峰值限幅：超过约 60% 满幅的信号直接削顶，保住平均听感的同时压掉电流尖峰 */
#define AUDIO_PEAK_LIMIT 19000
static inline int16_t audio_limit(int32_t v)
{
    if (v > AUDIO_PEAK_LIMIT) {
        return (int16_t)AUDIO_PEAK_LIMIT;
    }
    if (v < -AUDIO_PEAK_LIMIT) {
        return (int16_t)(-AUDIO_PEAK_LIMIT);
    }
    return (int16_t)v;
}
/* 淡入淡出采样点数（16ms @16kHz）：削掉开头结尾的冲击声，也减小电流突变。 */
#define AUDIO_FADE_SAMPLES 480u

typedef enum {
    AUDIO_IDLE = 0,
    AUDIO_RECORDING,
    AUDIO_PLAYING
} audio_state_t;

static audio_state_t s_state = AUDIO_IDLE;

bool hal_audio_is_busy(void)
{
    /* 跨核读：s_state 是普通变量，Core 1 读 Core 0 写的值 ——
     * 单字节读写在 ESP32 上是原子的，够用（只用来判断「要不要等它做完」）。 */
    return s_state != AUDIO_IDLE;
}
static uint8_t s_volume = 3;
static bool s_muted = false;
/* 关机流程要求立刻闭嘴：Core 1 置位，Core 0 的播放循环下一轮就退出。
 * 只置标志，不在 Core 1 碰 I2S 驱动（会和 Core 0 抢 I2S_NUM_0）。 */
static volatile bool s_stop_playback = false;

/* ---------- 播放让位守卫（F4-5：半双工，录音优先） ---------- */
static volatile uint32_t s_play_gen = 0;
static volatile bool s_play_aborted = false;

void hal_audio_set_voice_gen_guard(uint32_t voice_gen)
{
    s_play_gen = voice_gen;
    s_play_aborted = false;
}

bool hal_audio_play_aborted(void)
{
    return s_play_aborted;
}

/* 录音环形缓冲（PSRAM） */
static int16_t *s_rec_buf = NULL;
static size_t s_rec_cap = 0;   /* 容量（采样点） */
static size_t s_rec_head = 0;  /* 下一个写入位置 */
static size_t s_rec_count = 0; /* 有效采样点数 */

/* 一次 DMA 读的最大采样点 */
#define AUDIO_CHUNK_MAX 320

static void audio_fill_config(i2s_config_t *cfg, i2s_mode_t mode, i2s_bits_per_sample_t bits,
                               i2s_channel_fmt_t chan)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode = mode;
    cfg->sample_rate = AUDIO_SAMPLE_RATE;
    cfg->bits_per_sample = bits;
    cfg->channel_format = chan;
    cfg->communication_format = I2S_COMM_FORMAT_STAND_I2S;
    cfg->intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
    cfg->dma_buf_count = 6;
    cfg->dma_buf_len = AUDIO_CHUNK_MAX;
    cfg->use_apll = false;
    cfg->tx_desc_auto_clear = true;
}

static void audio_fill_pins(i2s_pin_config_t *pins, bool tx)
{
    memset(pins, 0, sizeof(*pins));
    pins->mck_io_num = -1; /* 不输出 MCLK */
    pins->bck_io_num = AUDIO_PIN_BCLK;
    pins->ws_io_num = AUDIO_PIN_LRCLK;
    if (tx) {
        pins->data_out_num = AUDIO_PIN_AMP_DIN;
        pins->data_in_num = -1;
    } else {
        pins->data_out_num = -1;
        pins->data_in_num = AUDIO_PIN_MIC_SD;
    }
}

/* 32-bit 槽宽 → 16-bit PCM：右移 16 位取高 16 位（doc/02 §3.3） */
static inline int16_t audio_to_pcm16(int32_t raw)
{
    return (int16_t)(raw >> 16);
}

/* TX 走 16-bit 立体声帧：每个单声道采样复制到左、右两个槽。
 * 之前直接按单声道送进 ALL_LEFT，实测播放速度是 2 倍（每个帧吃掉两个采样）。 */
static void audio_tx_write_mono(const int16_t *mono, size_t n)
{
    int16_t st[AUDIO_CHUNK_MAX * 2];
    if (n > AUDIO_CHUNK_MAX) {
        n = AUDIO_CHUNK_MAX;
    }
    for (size_t i = 0; i < n; i++) {
        st[i * 2] = mono[i];
        st[i * 2 + 1] = mono[i];
    }
    size_t written = 0;
    i2s_write(I2S_NUM_0, st, n * 2 * sizeof(int16_t), &written, pdMS_TO_TICKS(200));
}

hal_status_t hal_audio_init(void)
{
    s_state = AUDIO_IDLE;
    s_volume = 3;
    s_muted = false;
    s_stop_playback = false;
    s_play_aborted = false;
    Serial.printf("[%s] init ok (%dHz/%dbit/mono)\n", TAG, AUDIO_SAMPLE_RATE, AUDIO_BITS);
    return HAL_OK;
}

hal_status_t hal_audio_start_record(void)
{
    if (s_state != AUDIO_IDLE) {
        return HAL_ERR_INVALID;
    }

    if (s_rec_buf == NULL) {
        s_rec_buf = (int16_t *)heap_caps_malloc(AUDIO_REC_BUF_BYTES, MALLOC_CAP_SPIRAM);
        if (s_rec_buf == NULL) {
            Serial.printf("[%s] no PSRAM for rec buffer\n", TAG);
            return HAL_ERR_NO_SPACE;
        }
        s_rec_cap = AUDIO_REC_BUF_BYTES / sizeof(int16_t);
    }
    s_rec_head = 0;
    s_rec_count = 0;
    /* 录音时把功放数据脚按住低电平：RX 期间 I2S 的 BCLK/WS 还在跑，
     * DIN 悬空会被功放当噪声放大 → 喇叭一直“噼里啪啦”（用户实测）。
     * 拉低 = 送静音；TX 开始时 i2s_set_pin 会重新接管这个脚。 */
    pinMode(AUDIO_PIN_AMP_DIN, OUTPUT);
    digitalWrite(AUDIO_PIN_AMP_DIN, LOW);

    i2s_config_t cfg;
    audio_fill_config(&cfg, (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
                       I2S_BITS_PER_SAMPLE_32BIT, AUDIO_RX_CHANNEL);
    i2s_pin_config_t pins;
    audio_fill_pins(&pins, false);

    esp_err_t err = i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL);
    if (err != ESP_OK) {
        Serial.printf("[%s] i2s install failed: %s\n", TAG, esp_err_to_name(err));
        return HAL_ERR_IO;
    }
    err = i2s_set_pin(I2S_NUM_0, &pins);
    if (err != ESP_OK) {
        i2s_driver_uninstall(I2S_NUM_0);
        return HAL_ERR_IO;
    }

    /* 丢弃唤醒瞬态：前 30ms（480 采样点）。
     * 缓冲不放在栈上 —— 任务栈只有 4KB，1920 字节会挤爆栈。 */
    static int32_t warmup[128];
    size_t want = AUDIO_WARMUP_DISCARD_SAMPLES;
    size_t got = 0;
    while (got < want) {
        size_t chunk = want - got;
        if (chunk > sizeof(warmup) / sizeof(warmup[0])) {
            chunk = sizeof(warmup) / sizeof(warmup[0]);
        }
        size_t r = 0;
        if (i2s_read(I2S_NUM_0, warmup, chunk * sizeof(int32_t), &r, pdMS_TO_TICKS(50)) != ESP_OK ||
            r == 0) {
            break;
        }
        got += r / sizeof(int32_t);
    }
    Serial.printf("[%s] record started, warmup dropped %u samples\n", TAG, (unsigned)got);

    s_state = AUDIO_RECORDING;
    return HAL_OK;
}

/**
 * 从驱动取一段 PCM。
 * 同时写入 PSRAM 环形缓冲（保留最近 10 秒），并拷贝给调用方。
 * 返回实际取到的采样点数；负值为错误码。
 */
int hal_audio_read_chunk(int16_t *dst, size_t samples)
{
    if (s_state != AUDIO_RECORDING || dst == NULL || samples == 0) {
        return (int)HAL_ERR_INVALID;
    }
    if (samples > AUDIO_CHUNK_MAX) {
        samples = AUDIO_CHUNK_MAX;
    }

    int32_t raw[AUDIO_CHUNK_MAX];
    size_t bytes = samples * sizeof(int32_t);
    size_t got = 0;
    esp_err_t err = i2s_read(I2S_NUM_0, raw, bytes, &got, pdMS_TO_TICKS(200));
    if (err != ESP_OK || got == 0) {
        return (int)HAL_ERR_TIMEOUT;
    }
    size_t n = got / sizeof(int32_t);

    for (size_t i = 0; i < n; i++) {
        int16_t pcm = audio_to_pcm16(raw[i]);
        if (s_rec_buf != NULL) {
            s_rec_buf[s_rec_head] = pcm;
            s_rec_head = (s_rec_head + 1) % s_rec_cap;
            if (s_rec_count < s_rec_cap) {
                s_rec_count++;
            }
        }
        dst[i] = pcm;
    }
    return (int)n;
}

hal_status_t hal_audio_stop_record(void)
{
    if (s_state != AUDIO_RECORDING) {
        return HAL_ERR_INVALID;
    }
    /* 半双工纪律：释放 RX 通道后才能切 PLAYING */
    i2s_driver_uninstall(I2S_NUM_0);
    s_state = AUDIO_IDLE;
    /* 麦克风诊断：录完统计峰值。
     *   peak = 0 / 个位数  → 麦克风根本没进来（线序错 / 声道选错 / 供电没给）；
     *   peak 上千            → 有声音（具体灵敏度看现场）。
     * 旧版只有「多少次采样」这一句，分不清「录到了」还是「录到一片静音」。 */
    int32_t peak = 0;
    if (s_rec_buf != NULL) {
        for (size_t i = 0; i < s_rec_count; i++) {
            int32_t v = (int32_t)s_rec_buf[i];
            int32_t a = (v < 0) ? -v : v;
            if (a > peak) {
                peak = a;
            }
        }
    }
    Serial.printf("[%s] record stopped, %u samples buffered, mic peak=%d\n", TAG,
                  (unsigned)s_rec_count, (int)peak);
    return HAL_OK;
}

/**
 * 播放一个 WAV 文件（16kHz/16bit/Mono）。
 * 校验 RIFF 头并跳过 44 字节头，只把 PCM 负载送进功放。
 */
/**
 * 找到 WAV 的 data 块起点与长度。
 *
 * 不能假设"PCM 从第 44 字节开始"：44 字节只是**最简** WAV 头。
 * TTS 服务商回来的 WAV 常带 LIST/INFO 等块，头可能 60~200 字节；
 * 直接 seek(44) 会从元数据中间开始播 —— 听着是"咔"一声，然后要么没声、
 * 要么一串噪声。服务端 pcm_to_wav() 对已是 WAV 的响应是**原样透传**的，
 * 所以这种头一定会遇到。
 *
 * 这里按 RIFF 规范逐块跳过，直到 data（块长度按 2 字节对齐）。
 */
static bool wav_find_data(File &f, uint32_t *offset, uint32_t *length)
{
    if (!f.seek(0)) {
        return false;
    }
    uint8_t hdr[12];
    if (f.read(hdr, sizeof(hdr)) != (int)sizeof(hdr)) {
        return false;
    }
    if (hdr[0] != 'R' || hdr[1] != 'I' || hdr[2] != 'F' || hdr[3] != 'F' ||
        hdr[8] != 'W' || hdr[9] != 'A' || hdr[10] != 'V' || hdr[11] != 'E') {
        return false;
    }
    for (int guard = 0; guard < 32; guard++) {
        uint8_t ch[8];
        if (f.read(ch, sizeof(ch)) != (int)sizeof(ch)) {
            return false;
        }
        uint32_t size = (uint32_t)ch[4] | ((uint32_t)ch[5] << 8) |
                        ((uint32_t)ch[6] << 16) | ((uint32_t)ch[7] << 24);
        if (ch[0] == 'd' && ch[1] == 'a' && ch[2] == 't' && ch[3] == 'a') {
            *offset = (uint32_t)f.position();
            *length = size;
            return true;
        }
        uint32_t skip = size + (size & 1u); /* 块按 2 字节对齐 */
        if (!f.seek(f.position() + skip)) {
            return false;
        }
    }
    return false;
}

hal_status_t hal_audio_play_wav_file(const char *path)
{
    if (path == NULL || s_state != AUDIO_IDLE) {
        return HAL_ERR_INVALID;
    }
    /* 卡片正在被维护（格式化 / 清空）→ **不许开卡**：
     * 维护会把卡卸载重挂或删掉 /cache，本函数手里这把 File 句柄会当场失效，
     * 后续 f.read() 读的是失效对象 → 崩溃 / 播报乱码。 */
    if (hal_storage_card_maintenance()) {
        Serial.printf("[%s] 卡片维护中，跳过 wav 播放\n", TAG);
        return HAL_ERR_INVALID;
    }
    s_play_aborted = false;
    s_stop_playback = false;

    /* 诊断：播报前后的堆与任务栈水位 —— 真机在「快播完时重启」时，
     * 串口最后这几行能区分「内存耗尽」与「看门狗/其它异常」。 */
    Serial.printf("[%s] play start: int_free=%u int_largest=%u stack_left=%u\n", TAG,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                  (unsigned)uxTaskGetStackHighWaterMark(NULL));

    File f = SD_MMC.open(path);
    if (!f) {
        Serial.printf("[%s] open %s failed\n", TAG, path);
        return HAL_ERR_NOT_FOUND;
    }

    /* RIFF 头校验：'RIFF' .... 'WAVE' */
    uint8_t hdr[12];
    if (f.read(hdr, sizeof(hdr)) != (int)sizeof(hdr) || hdr[0] != 'R' || hdr[1] != 'I' ||
        hdr[8] != 'W' || hdr[9] != 'A') {
        f.close();
        Serial.printf("[%s] %s is not a RIFF/WAVE file\n", TAG, path);
        return HAL_ERR_INVALID;
    }
    /* 按 RIFF 块定位 PCM 起点 —— 头不一定是 44 字节（见 wav_find_data 注释） */
    uint32_t data_off = 0;
    uint32_t data_len = 0;
    if (!wav_find_data(f, &data_off, &data_len)) {
        f.close();
        Serial.printf("[%s] %s: 找不到 WAV data 块\n", TAG, path);
        return HAL_ERR_INVALID;
    }
    Serial.printf("[%s] wav data @%u, %u bytes\n", TAG, (unsigned)data_off, (unsigned)data_len);

    /* 半双工纪律：先彻底释放可能存在的 RX，再装 TX */
    i2s_driver_uninstall(I2S_NUM_0);
    i2s_config_t cfg;
    audio_fill_config(&cfg, (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
                       I2S_BITS_PER_SAMPLE_16BIT, AUDIO_TX_CHANNEL);
    i2s_pin_config_t pins;
    audio_fill_pins(&pins, true);
    esp_err_t err = i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL);
    if (err == ESP_OK) {
        err = i2s_set_pin(I2S_NUM_0, &pins);
    }
    if (err != ESP_OK) {
        f.close();
        Serial.printf("[%s] i2s tx setup failed: %s\n", TAG, esp_err_to_name(err));
        return HAL_ERR_IO;
    }
    s_state = AUDIO_PLAYING;

    const int gain = kVolumeGain[s_volume];
    const uint32_t total_samples = data_len / 2u;
    uint32_t sample_pos = 0;
    int16_t pcm[AUDIO_CHUNK_MAX];
    for (;;) {
        if (s_stop_playback) {
            s_stop_playback = false;
            break; /* 关机流程要求立刻停 */
        }
        /* F4-5：用户抢占了语音（长按录音 / 新提问）→ 这次播报让位。
         * 让位不是失败：上层据此只清状态行，不报错、不重试。 */
        if (s_play_gen != 0 && hal_voice_gen_get() != s_play_gen) {
            s_play_aborted = true;
            break;
        }
        size_t n = f.read((uint8_t *)pcm, sizeof(pcm));
        if (n == 0) {
            break;
        }
        size_t samples = n / sizeof(int16_t);
        if (s_muted) {
            memset(pcm, 0, n);
        } else {
            for (size_t i = 0; i < samples; i++) {
                int32_t v = ((int32_t)pcm[i] * gain) / 5;
                uint32_t idx = sample_pos + (uint32_t)i;
                uint32_t up = (idx < AUDIO_FADE_SAMPLES) ? idx : AUDIO_FADE_SAMPLES;
                uint32_t dn = (total_samples > idx) ? (total_samples - idx) : 0u;
                if (dn > AUDIO_FADE_SAMPLES) dn = AUDIO_FADE_SAMPLES;
                uint32_t f = (up < dn) ? up : dn;
                v = (v * (int32_t)f) / (int32_t)AUDIO_FADE_SAMPLES;
                pcm[i] = audio_limit(v);
            }
        }
        sample_pos += (uint32_t)samples;
        audio_tx_write_mono(pcm, samples);
    }
    f.close();

    /* 播完回到 IDLE：卸载 TX，功放静音 */
    i2s_driver_uninstall(I2S_NUM_0);
    s_state = AUDIO_IDLE;
    s_play_gen = 0;
    Serial.printf("[%s] play done: int_free=%u int_largest=%u stack_left=%u aborted=%d\n", TAG,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                  (unsigned)uxTaskGetStackHighWaterMark(NULL), (int)s_play_aborted);
    return HAL_OK;
}

/** 从内存里的 WAV（RIFF）找 data 块起点与长度；小端解析。 */
static bool wav_mem_find_data(const uint8_t *wav, size_t len, size_t *out_off, size_t *out_len)
{
    if (wav == NULL || len < 12 || memcmp(wav, "RIFF", 4) != 0 || memcmp(wav + 8, "WAVE", 4) != 0) {
        return false;
    }
    size_t pos = 12;
    while (pos + 8 <= len) {
        uint32_t sz = (uint32_t)wav[pos + 4] | ((uint32_t)wav[pos + 5] << 8) |
                      ((uint32_t)wav[pos + 6] << 16) | ((uint32_t)wav[pos + 7] << 24);
        if (memcmp(wav + pos, "data", 4) == 0) {
            if (pos + 8 + sz > len) sz = (uint32_t)(len - pos - 8);
            *out_off = pos + 8;
            *out_len = sz;
            return true;
        }
        pos += 8 + (size_t)sz + (sz & 1u);
    }
    return false;
}

/** 播放内存里的 WAV（16k/16bit/单声道）—— 固件内嵌提示音用，不依赖 TF 卡/网络。 */
hal_status_t hal_audio_play_wav_mem(const uint8_t *wav, size_t len)
{
    size_t data_off = 0, data_len = 0;
    if (!wav_mem_find_data(wav, len, &data_off, &data_len) || data_len < 2) {
        return HAL_ERR_INVALID;
    }
    i2s_driver_uninstall(I2S_NUM_0);
    i2s_config_t cfg;
    audio_fill_config(&cfg, (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
                      I2S_BITS_PER_SAMPLE_16BIT, AUDIO_TX_CHANNEL);
    i2s_pin_config_t pins;
    audio_fill_pins(&pins, true);
    esp_err_t err = i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL);
    if (err == ESP_OK) {
        err = i2s_set_pin(I2S_NUM_0, &pins);
    }
    if (err != ESP_OK) {
        return HAL_ERR_IO;
    }
    s_state = AUDIO_PLAYING;
    s_play_gen = 0;

    const int gain = kVolumeGain[s_volume];
    const uint32_t total_samples = (uint32_t)(data_len / 2);
    const uint8_t *pcm8 = wav + data_off;
    uint32_t pos = 0;
    int16_t buf[AUDIO_CHUNK_MAX];
    while (pos < total_samples) {
        if (s_stop_playback) {
            s_stop_playback = false;
            break;
        }
        uint32_t n = total_samples - pos;
        if (n > AUDIO_CHUNK_MAX) n = AUDIO_CHUNK_MAX;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t idx = pos + i;
            int16_t s = (int16_t)((uint16_t)pcm8[idx * 2] | ((uint16_t)pcm8[idx * 2 + 1] << 8));
            int32_t v = audio_limit(((int32_t)s * gain) / 5);
            uint32_t up = (idx < AUDIO_FADE_SAMPLES) ? idx : AUDIO_FADE_SAMPLES;
            uint32_t dn = (total_samples > idx) ? (total_samples - idx) : 0u;
            if (dn > AUDIO_FADE_SAMPLES) dn = AUDIO_FADE_SAMPLES;
            uint32_t f = (up < dn) ? up : dn;
            v = (v * (int32_t)f) / (int32_t)AUDIO_FADE_SAMPLES;
            buf[i] = (int16_t)v;
        }
        audio_tx_write_mono(buf, n);
        pos += n;
    }
    i2s_driver_uninstall(I2S_NUM_0);
    s_state = AUDIO_IDLE;
    return HAL_OK;
}

hal_status_t hal_audio_set_volume(uint8_t level)
{
    if (level < 1 || level > 5) {
        return HAL_ERR_INVALID;
    }
    s_volume = level;
    return HAL_OK;
}

/* 流式播报的淡入状态：第一段有淡入，末段在 end 里补淡出（防冲击声）。 */
static bool s_stream_started = false;
static uint32_t s_stream_samples = 0;

/**
 * 送一段 PCM 进功放（流式播放用）。
 * 自动完成半双工切换：首次调用时释放可能存在的 RX 并装上 TX。
 */
hal_status_t hal_audio_write_pcm(const int16_t *pcm, size_t samples)
{
    if (pcm == NULL || samples == 0) {
        return HAL_ERR_INVALID;
    }
    if (s_stop_playback) {
        return HAL_OK; /* 关机中：不往功放送任何 PCM */
    }
    if (s_state != AUDIO_PLAYING) {
        /* 半双工纪律：释放可能存在的 RX，再装 TX */
        i2s_driver_uninstall(I2S_NUM_0);
        i2s_config_t cfg;
        audio_fill_config(&cfg, (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
                          I2S_BITS_PER_SAMPLE_16BIT, AUDIO_TX_CHANNEL);
        i2s_pin_config_t pins;
        audio_fill_pins(&pins, true);
        esp_err_t err = i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL);
        if (err == ESP_OK) {
            err = i2s_set_pin(I2S_NUM_0, &pins);
        }
        if (err != ESP_OK) {
            Serial.printf("[%s] i2s tx setup failed: %s\n", TAG, esp_err_to_name(err));
            return HAL_ERR_IO;
        }
        s_state = AUDIO_PLAYING;
    }

    /* 流式让位守卫：用户抢占（新提问/开始录音）后，后续分片不再出声。 */
    if (s_play_gen != 0 && hal_voice_gen_get() != s_play_gen) {
        s_play_aborted = true;
        return HAL_OK;
    }

    const int gain = kVolumeGain[s_volume];
    int16_t scaled[AUDIO_CHUNK_MAX];
    if (samples > AUDIO_CHUNK_MAX) {
        samples = AUDIO_CHUNK_MAX;
    }
    for (size_t i = 0; i < samples; i++) {
        int32_t v = s_muted ? 0 : (int32_t)pcm[i];
        v = (v * gain) / 5;
        /* 流式首段的淡入：第一段前 480 个采样点（16ms）从 0 渐变到满幅，
         * 削掉开头的「噗」声。之后的段不做（分段之间不能有跳变）。 */
        if (!s_stream_started) {
            uint32_t idx = s_stream_samples + (uint32_t)i;
            uint32_t up = (idx < AUDIO_FADE_SAMPLES) ? idx : AUDIO_FADE_SAMPLES;
            v = (v * (int32_t)up) / (int32_t)AUDIO_FADE_SAMPLES;
        }
        scaled[i] = audio_limit(v);
    }
    s_stream_samples += (uint32_t)samples;
    s_stream_started = true;
    audio_tx_write_mono(scaled, samples);
    return HAL_OK;
}

/**
 * 结束流式播报：卸掉 TX，功放静音。
 *
 * 为什么需要：流式路径没有「整句总长」，播完后必须有人收口
 * （hal_audio_write_pcm 不会自己卸 TX —— 留着一个空载的 TX 驱动
 * 会占着 I2S_NUM_0，下一次录音要 uninstall 才拿得回来）。
 */
void hal_audio_end_pcm_stream(uint32_t voice_gen)
{
    (void)voice_gen;
    if (s_state == AUDIO_PLAYING) {
        i2s_driver_uninstall(I2S_NUM_0);
        s_state = AUDIO_IDLE;
    }
    s_stream_started = false;
    s_stream_samples = 0;
    s_play_gen = 0;
    Serial.printf("[%s] stream done\n", TAG);
}

void hal_audio_set_muted(bool muted)
{
    s_muted = muted;
}

/**
 * 停止当前播放（TTS 流式 / WAV 文件）并让功放闭嘴。
 *
 * 跨核安全：本函数只在调用方所在核**置标志**，真正的中断由 Core 0 的音频
 * 任务在下一轮播放循环观察到 —— 调用方严禁因此直接 uninstall I2S 驱动
 * （会和 Core 0 抢 I2S_NUM_0）。关机流程用它保证「正在关机…」这段不出声。
 */
hal_status_t hal_audio_stop_playback(void)
{
    s_stop_playback = true;
    s_muted = true;
    return HAL_OK;
}

/* ===================== 设备端合成提示音 ===================== */

/** 四分之一周期正弦表（64 段，幅度 0~32767），共 256 点一圈。 */
static const int16_t kToneQuarter[65] = {
    0,     804,   1608,  2410,  3212,  4011,  4808,  5602,  6393,  7179,  7962,  8739,  9512,  10278,
    11039, 11793, 12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530, 18204, 18868,
    19519, 20159, 20787, 21403, 22005, 22594, 23170, 23731, 24279, 24811, 25329, 25832,
    26319, 26790, 27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956, 30273, 30571,
    30852, 31113, 31356, 31580, 31785, 31971, 32137, 32285, 32412, 32521, 32609, 32678,
    32728, 32757, 32767,
};

/** 取一圈正弦的一个样点（phase 为 0~255 的整数相位）。 */
static inline int16_t tone_sine(uint16_t phase)
{
    uint8_t quad = (uint8_t)(phase >> 6); /* 0~3 */
    uint8_t idx = (uint8_t)(phase & 0x3F); /* 0~63 */
    switch (quad) {
    case 0:
        return kToneQuarter[idx];
    case 1:
        return kToneQuarter[64 - idx];
    case 2:
        return (int16_t)-kToneQuarter[idx];
    default:
        return (int16_t)-kToneQuarter[64 - idx];
    }
}

hal_status_t hal_audio_play_tone(uint16_t freq_hz, uint16_t duration_ms)
{
    if (freq_hz < 100 || freq_hz > 8000 || duration_ms == 0) {
        return HAL_ERR_INVALID;
    }
    /* 录音过程中不出声 —— 半双工纪律（doc/02 §3.3） */
    if (s_state != AUDIO_IDLE) {
        return HAL_ERR_INVALID;
    }

    /* 半双工纪律：先彻底释放可能存在的 RX，再装 TX */
    i2s_driver_uninstall(I2S_NUM_0);
    i2s_config_t cfg;
    audio_fill_config(&cfg, (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
                       I2S_BITS_PER_SAMPLE_16BIT, AUDIO_TX_CHANNEL);
    i2s_pin_config_t pins;
    audio_fill_pins(&pins, true);
    esp_err_t err = i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL);
    if (err == ESP_OK) {
        err = i2s_set_pin(I2S_NUM_0, &pins);
    }
    if (err != ESP_OK) {
        i2s_driver_uninstall(I2S_NUM_0);
        Serial.printf("[%s] tone i2s setup failed: %s\n", TAG, esp_err_to_name(err));
        return HAL_ERR_IO;
    }
    s_state = AUDIO_PLAYING;

    const int gain = kVolumeGain[s_volume];
    uint32_t phase_step = ((uint32_t)freq_hz * 256u) / AUDIO_SAMPLE_RATE;
    uint16_t phase = 0;
    uint32_t total = (uint32_t)AUDIO_SAMPLE_RATE * duration_ms / 1000u;
    uint32_t done = 0;

    int16_t pcm[AUDIO_CHUNK_MAX];
    while (done < total) {
        uint32_t n = total - done;
        if (n > AUDIO_CHUNK_MAX) {
            n = AUDIO_CHUNK_MAX;
        }
        for (uint32_t i = 0; i < n; i++) {
            int32_t v = tone_sine(phase);
            phase = (uint16_t)(phase + phase_step);
            /* 起始与末尾渐弱，避免「啪」声爆音 */
            if (done + i < 160) {
                v = v * (int32_t)(done + i) / 160;
            }
            if (s_muted) {
                v = 0;
            } else if (gain < 5) {
                v = v * gain / 5;
            }
            pcm[i] = (int16_t)v;
        }
        size_t written = 0;
        i2s_write(I2S_NUM_0, pcm, n * sizeof(int16_t), &written, pdMS_TO_TICKS(200));
        done += n;
    }

    /* 播完回到 IDLE：卸载 TX，功放静音 */
    i2s_driver_uninstall(I2S_NUM_0);
    s_state = AUDIO_IDLE;
    return HAL_OK;
}
