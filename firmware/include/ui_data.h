/**
 * ui_data.h —— UI 层本地数据读取（TF 卡）
 *
 * 契约: abbot/doc/02 §4.2（TF 卡由存储任务独占串行化）、doc/04 §二/§三（目录树与 Schema）、
 *       doc/07 §3（流式分页与 UTF-8 边界）。
 *
 * 铁律:
 *   1. UI 任务**不得**直接调 `hal_storage_*` —— TF 卡只由 `task_storage` 单线程访问，
 *      本模块所有读卡动作都经 `hal_storage_req_queue()` 的请求/应答完成（含超时与失败返回）。
 *   2. 本模块**不碰 SPI、不碰网络、不碰加密**，只取文本与字节区间。
 *   3. 只回错误码，**不拼用户文案**；文案一律由 UI 层按 doc/03 §四 出。
 *
 * 本头是**纯 C**：实现文件不依赖 Arduino.h，主机侧可单测。
 */
#ifndef ABBOT_UI_DATA_H
#define ABBOT_UI_DATA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ===================== 返回码（与 hal_status_t 语义一致） ===================== */
#define UI_DATA_OK              0
#define UI_DATA_ERR_INVALID     (-1)
#define UI_DATA_ERR_TIMEOUT     (-2)
#define UI_DATA_ERR_IO          (-3)
#define UI_DATA_ERR_NOT_FOUND   (-4)
#define UI_DATA_ERR_NO_SPACE    (-5)
#define UI_DATA_ERR_UNSUPPORTED (-6)

/* ===================== 路径与容量 ===================== */
#define UI_DATA_MAX_PATH       72
#define UI_DATA_MAX_NAME       64
#define UI_DATA_MAX_FILES      24
#define UI_DATA_MAX_LESSONS    10
#define UI_DATA_MAX_SUBJECT    24
#define UI_DATA_MAX_TIME       6
#define UI_DATA_MAX_SUBJECT_LEN 24
/* 城市名上限（字节；上报给服务端的英文地名） */
#define UI_DATA_CITY_MAX       32

/* doc/04 §2.1 目录树 */
#define UI_DATA_PATH_SETTINGS  "/config/settings.json"
#define UI_DATA_PATH_SCHEDULE  "/config/schedule.json"
#define UI_DATA_PATH_PROFILE   "/config/profile.json"
#define UI_DATA_PATH_BOOKMARKS "/records/bookmarks.json"
/* 原子写留下的备份（主文件坏了就回退到它，doc/07 §2.3） */
#define UI_DATA_PATH_BOOKMARKS_BAK "/records/bookmarks.json.bak"
/* 本地气象快照（离线兜底；doc/04 §2.1 已列此路径，hal_storage 开机播种） */
#define UI_DATA_PATH_WEATHER   "/cache/weather.json"
/* 卡片掌握度（F8-2）：本地记录，原子写 + .bak */
#define UI_DATA_PATH_PROGRESS "/records/progress.json"
/* 每个学科包看到第几张卡（记住位置，下次进页面接着看） */
#define UI_DATA_PATH_CARD_POS "/records/card_pos.json"
#define UI_DATA_DIR_BOOKS      "/books"
#define UI_DATA_DIR_SUBJECTS   "/subjects"   /* 学科包目录（每个子目录是一个包） */

/* "YYYY-MM-DD" + '\0' */
#define UI_DATA_MAX_DATE_STR   12

/* doc/07 §3 单页读取与排版上限
 *
 * 这三个数是**照着屏幕可用区算的**（320×480，状态栏 24 + 提示条 32，
 * 内容区内边距 8 → 可用 304×408；阅读字库 12px、行高 14px）：
 *   - 行宽 46 单位 = 23 个全角字 = 276px（段落首行再加 24px 缩进 = 300px，
 *     正好塞进 304px 的标签宽 —— 差一点点就会被 LVGL 二次折行）。
 *   - 行数 27 行 × 14px = 378px（从 y=32 到 y=410，底部进度条在 y≈426）。
 * 之前是 38 单位（19 字）+ 14 行 —— **屏幕纵向只用掉 55%、横向 75%**，
 * 下面一大片空白，一页只装 266 字。
 */
#define UI_DATA_PAGE_BYTES     2048  /* 单次读卡字节数（27 行 × 23 字 × 3 字节 ≈ 1.9KB） */
#define UI_DATA_PAGE_LINES     20    /* 一屏最多行数（16px 行高 20，内容区 424px） */
#define UI_DATA_LINE_UNITS     46    /* 一行宽度（半角单位；全角汉字算 2） */
#define UI_DATA_BACK_WINDOW    2048  /* 向前翻页的回溯窗口 */

/* 番茄钟时长可调范围（分钟） */
#define UI_DATA_FOCUS_MIN      5
#define UI_DATA_FOCUS_MAX      60
#define UI_DATA_FOCUS_DEFAULT  25
#define UI_DATA_FOCUS_STEP     5

/* ===================== 数据结构 ===================== */
typedef struct {
    char name[UI_DATA_MAX_NAME];
    uint32_t size;
} ui_data_file_t;

typedef struct {
    uint8_t period;                 /* 节次（1~8） */
    char subject[UI_DATA_MAX_SUBJECT_LEN];
    char start[UI_DATA_MAX_TIME];   /* "08:00" */
    char end[UI_DATA_MAX_TIME];     /* "08:45" */
} ui_data_lesson_t;

/** 今天的日期（公历）。星期由本模块按 ISO 规则（周一=1 … 周日=7）自算。 */
typedef struct {
    int year;
    int month;
    int day;
} ui_data_date_t;

/* ===================== 基础读卡原语 ===================== */
/** TF 卡是否已挂载。 */
int ui_data_is_mounted(void);
/** 文件是否存在：存在返回 UI_DATA_OK，不存在返回 UI_DATA_ERR_NOT_FOUND。 */
int ui_data_file_exists(const char *path);
/** 取文件字节数。 */
int ui_data_file_size(const char *path, uint32_t *out_size);
/** 读整份文本（buf 末尾补 '\0'）。返回读到的字节数，<0 为错误码。 */
int ui_data_read_text(const char *path, char *buf, uint32_t cap, uint32_t *out_len);
/**
 * 读指定字节区间（分页用）。
 * 返回读到的字节数；读到文件末尾返回 0（不是错误）；<0 为错误码。
 */
int ui_data_read_range(const char *path, uint32_t offset, uint8_t *buf, uint32_t cap,
                       uint32_t *out_read);
/** 列目录下的文件（不含子目录）。 */
int ui_data_list_files(const char *dir, ui_data_file_t *out, uint32_t max_count,
                        uint32_t *out_count);
/** 删除 TF 卡上的一个文件（服务端把书删了，设备端要跟着删）。
 *  返回 UI_DATA_OK 表示删掉了。 */
int ui_data_delete_file(const char *path);
/** 递归删除 TF 卡上的一个**目录**（连里面所有文件）—— 删学科包用。 */
int ui_data_delete_dir(const char *path);

/* 段落首行缩进串最长（若干个半角空格） */
#define UI_DATA_INDENT_MAX 16
/**
 * 设置正文**段落首行缩进**（中文排版：首行缩进两字）。
 *
 * 判据是**上一行是空行** —— 清洗后的正文里空行正好落在段落之间，
 * 于是「空行之后的第一个非空行」就是段落首行（章节标题也算，
 * 它同样是独立成段的一行）。
 *
 * 缩进串由 UI 层按**字体宽度**算好再传进来（阅读字库里没有全角空格
 * U+3000，只能用半角空格凑：9 个 ≈ 24px = 2 个全角字）。
 * 传 NULL 或空串 = 不缩进。
 */
void ui_data_set_para_indent(const char *indent);
/**
 * 设置「**不缩进**」的源行起点（绝对字节偏移）—— 章节标题等标题行。
 *
 * 标题行在正文里也是「空行之后的第一行」，按段落规则会被缩进，
 * 但中文排版里标题是**顶格**的（不缩进）。
 * 偏移来自 .toc 的章节条目（它指向标题文字的起始字节），由阅读页喂进来。
 */
void ui_data_set_no_indent_offsets(const uint32_t *offsets, int count);
/**
 * 文件偏移 `offset` 处（必须是行首）是不是段落首行。
 * 回查前面最多两个字节：上一行是空行 → 是。
 */
int ui_data_is_para_start(const char *path, uint32_t offset);
/** 目录占用字节数。 */
int ui_data_dir_usage(const char *dir, uint64_t *out_bytes);
/** 原子写文本（.tmp → flush → 校验长度 → .bak → 重命名，doc/04 §2.3）。 */
int ui_data_write_text(const char *path, const char *text, uint32_t len);

/**
 * 取走**最近一次**写盘失败的错误码（并清零）。
 *
 * 用途：写盘失败（尤其卡空间不足）以前没人看返回值 → 学习进度 / 书签 /
 * 设置写不进去时用户毫无感知。UI 层轮询这个函数就能弹提示。
 * @return 0 = 没有待报的写盘错误；负值 = 错误码（见 UI_DATA_ERR_*）
 */
int ui_data_take_write_error(void);

/* ===================== 百分比定位与目录解析（doc/07 §3.4 / §2.2） ===================== */
/**
 * 百分比 → 字节偏移（doc/07 §3.4 跳转算法，纯函数）：
 *   - `total_bytes == 0`  → 0；
 *   - `target_pct >= 100` → `(total_bytes > 256) ? total_bytes - 256 : 0`
 *     （直接落到 EOF 会白屏，退 256 字节再对齐）；
 *   - 否则 → `total_bytes * target_pct / 100`。
 * 结果还需经 UTF-8 首字节对齐（`ui_data_utf8_align_forward`）才是合法落点。
 */
uint32_t ui_data_percent_to_offset(uint32_t total_bytes, uint32_t target_pct);

/** 目录条目（doc/07 §2.2 的「章节标题|起始字节偏移量」）。 */
typedef struct {
    char     title[32];
    uint32_t offset;
} ui_data_toc_item_t;

/**
 * 解析 `.toc` 的**一行**（doc/07 §2.2 / §6 第 3 条），对异常行免疫：
 *   - 分隔符取行内**最后一个** `|` —— 章节标题本身允许含 `|`；
 *   - 无 `|` / 标题为空 / 偏移量非十进制整数 / `offset >= file_size` → **整行丢弃**；
 *   - 行尾的 `\r`（CRLF 文件）先剥掉再判数字；
 *   - `file_size == 0` 表示正文大小未知，不做上界检查。
 *
 * 成功返回 1 并写入 `out`（标题超长时截断），失败返回 0。
 * 固件侧流式扫描 `.toc` 时逐行调用它，主机侧测试也直接测它 —— 同一份代码。
 */
int ui_data_parse_toc(const char *line, uint32_t len, uint32_t file_size,
                      ui_data_toc_item_t *out);

/* ===================== UTF-8 边界（doc/07 §3.2） ===================== */
/**
 * 向后对齐到 UTF-8 字符首字节：偏移处字节满足 `(byte & 0xC0) == 0x80`
 * （延续字节）时，向后步进直到字符首字节。
 */
uint32_t ui_data_utf8_align_forward(const uint8_t *buf, uint32_t len, uint32_t offset);
/**
 * 向前对齐到 UTF-8 字符首字节：把落在字符中间的偏移拉回该字符的首字节。
 */
uint32_t ui_data_utf8_align_backward(const uint8_t *buf, uint32_t len, uint32_t offset);

/* ===================== 正文排版与分页（doc/07 §3） ===================== */
/**
 * 把一段字节排版成一屏正文（纯函数，主机侧可测）。
 *
 * 规则（doc/07 §3.3）：逐行折行，每行最多 UI_DATA_LINE_UNITS 个半角单位
 * （全角汉字算 2 个单位），一屏最多 UI_DATA_PAGE_LINES 行；遇 '\n' 强制换行。
 * 多字节字符**绝不切坏**：折行只在字符边界上发生。
 * `out_consumed` 回填本页实际消耗的字节数，`out_lines` 回填渲染行数，
 * `out_text` 写入排好版的正文（行间以 '\n' 分隔）。
 */
int ui_data_layout_page(const uint8_t *buf, uint32_t len, uint32_t *out_consumed,
                         int *out_lines, char *out_text, uint32_t out_cap);

/**
 * 在一段字节里反推「紧邻 current 之前那一页的起始偏移」（纯函数）。
 * 传入的是从 `max(0, current - UI_DATA_BACK_WINDOW)` 起预读的窗口，
 * `current` 是**窗口内**的相对偏移。
 */
int ui_data_layout_prev_start(const uint8_t *buf, uint32_t len, uint32_t current,
                               uint32_t *out_start);

/** 读一页正文（含读卡）：路径 + 起始偏移 → 排好版的正文与消耗字节数。 */
int ui_data_load_page(const char *path, uint32_t offset, uint32_t *out_consumed,
                       int *out_lines, char *out_text, uint32_t out_cap);

/** 求上一页的起始偏移（用回溯窗口反推，doc/07 §3.3）。 */
int ui_data_prev_page_offset(const char *path, uint32_t offset, uint32_t *out_start);

/* ===================== 课表（doc/04 §3.2） ===================== */
/**
 * 解析课表 JSON，按给定日期算出当天课程（纯函数，主机侧可测）。
 *
 * 规则（doc/04 §3.2）：
 *   1. 日期优先级：`override_days` > `holidays` / `weekend`（休息日）；
 *   2. `week_type` ∈ ALL/ODD/EVEN，按 `semester_start_date` 算教学周奇偶；
 *   3. 节次起止时间从 `period_times` 取。
 * 没有课程时 `*out_count = 0`（由 UI 层出空态文案）。
 */
int ui_data_parse_schedule(const char *json, size_t len, const ui_data_date_t *date,
                            ui_data_lesson_t *out, uint32_t max_count, uint32_t *out_count);

/** 读 `/config/schedule.json` 并算出当天课程。 */
int ui_data_read_schedule(const ui_data_date_t *date, ui_data_lesson_t *out,
                           uint32_t max_count, uint32_t *out_count);

/**
 * 取设备当前日期（UTC+8 本地时间，NTP 校时后有效）。
 * 未校时返回 UI_DATA_ERR_NOT_FOUND —— 上层据此不编课程。
 */
int ui_data_today(ui_data_date_t *out);

/**
 * 取当前本地时刻（当天第几分钟，0..1439）。NTP 校时后有效。
 * 未校时返回 UI_DATA_ERR_NOT_FOUND —— 上层据此不判宵禁（宁可不锁也不误锁）。
 */
int ui_data_local_minutes(int *out_min);

/**
 * 取今天的日期串 "YYYY-MM-DD"（doc/07 §2.4 的 daily_date）。
 * 未校时返回 UI_DATA_ERR_NOT_FOUND。
 */
int ui_data_today_str(char *out, size_t cap);

/* ===================== 本地设置（番茄钟时长等） ===================== */
/** 解析设置 JSON 里的专注时长（纯函数）。缺字段时用 fallback。 */
int ui_data_parse_focus_minutes(const char *json, size_t len, int fallback);
/** 读 `/config/settings.json` 里的专注时长（分钟）。读不到时回填默认值。 */
int ui_data_focus_minutes_get(int *out_minutes);
/** 把专注时长写回 `/config/settings.json`（原子写，doc/04 §2.3）。 */
int ui_data_focus_minutes_set(int minutes);

/* 休眠时长：0 = 不休眠；默认 10 分钟 */
#define UI_DATA_SLEEP_MIN 0
#define UI_DATA_SLEEP_MAX 120
#define UI_DATA_SLEEP_DEFAULT 10
int ui_data_sleep_minutes_get(int *out_minutes);
int ui_data_sleep_minutes_set(int minutes);

/* ===================== 番茄钟时长预设（F8-1） ===================== */
/** 预设档位个数（15 / 25 / 45 分钟）。 */
#define UI_DATA_FOCUS_PRESET_COUNT 3
/** 预设档位表（分钟）。番茄钟页的上下键在这几档之间切换。 */
extern const int UI_DATA_FOCUS_PRESETS[UI_DATA_FOCUS_PRESET_COUNT];
/**
 * 取「下一个预设档位」。
 *
 * @param minutes 当前时长（分钟）
 * @param delta   +1 往大走 / -1 往小走
 * @return 目标档位；当前值不在预设里时，取该方向上最近的一档；
 *         该方向没有更远的档位时**绕回**另一端（15 → 45 → 15）。
 */
int ui_data_focus_next_preset(int minutes, int delta);

/* ===================== 城市（doc/05 §5.2） ===================== */
/**
 * 读 `/config/settings.json` 里的城市名（上报用地名）。
 *
 * 读不到 / 没设过时 `out[0] = '\0'`（**不是错误** —— 设备还没设置过城市）。
 */
int ui_data_city_get(char *out, size_t cap);
/**
 * 把城市名写进 `/config/settings.json`（原子写，doc/04 §2.3）。
 *
 * **读-改-写**：保留文件里已有的其它字段（专注时长等），不能整文件覆盖。
 */
int ui_data_city_set(const char *city);
/**
 * 把城市**中文名 + 行政区划码**一起写进 `/config/settings.json`（原子写）。
 *
 * - `city`  = 中文名（人可读，设置页右侧直接回显这个）；
 * - `code`  = 行政区划码（如「1301」；台湾 22 条是 GeoNames 第三方 id，形如
 *   「tw1665194」，**不是行政区划码**，但照原样存，不做取舍）。
 *
 * **读-改-写**：保留文件里已有的其它字段（专注时长等），不新造存储格式。
 * `code` 传 NULL / 空串 → 保留文件里已有的 city_code 不动。
 */
int ui_data_city_set_ex(const char *city, const char *code);
/**
 * 读 `/config/settings.json` 里的城市行政区划码（没有就返回空串，不是错误）。
 */
int ui_data_city_code_get(char *out, size_t cap);

/* ===================== 天气快照（离线兜底） ===================== */
/**
 * 读 `/cache/weather.json` 的原始文本（离线兜底用）。
 *
 * 存的是**服务端应答里的天气片段**（`{"weather":{"temp":4,"text":"晴"}}`），
 * 读出来直接交给协议层解析。读不到时返回错误码，`out[0] = '\0'`。
 */
int ui_data_weather_cache_get(char *out, size_t cap, uint32_t *out_len);
/** 把天气片段写进 `/cache/weather.json`（原子写，doc/04 §2.3）。 */
int ui_data_weather_cache_set(const char *text, uint32_t len);

/* ===================== 设备档位：音量 / 屏幕亮度（F9-2） ===================== */
/** 音量档位范围（对应 hal_audio_set_volume 的 1~5 档；1 档 = 20% 增益，不是静音）。 */
#define UI_DATA_VOLUME_MIN      1
#define UI_DATA_VOLUME_MAX      5
#define UI_DATA_VOLUME_DEFAULT  3
/**
 * 屏幕亮度档位范围（对应 hal_display_set_backlight 的 0~5 档）。
 *
 * ⚠️ 这里只暴露 **1~5**：0 档 = PWM 占空比 0 = 屏幕全黑，设置页里把自己
 * 调黑就看不见光标了。HAL 本身仍然是 0~5，不动。
 */
#define UI_DATA_BRIGHTNESS_MIN      1
#define UI_DATA_BRIGHTNESS_MAX      5
#define UI_DATA_BRIGHTNESS_DEFAULT  3
/**
 * 读 `/config/profile.json` 里的音量 / 屏幕亮度档位。
 *
 * 读不到（没卡 / 没档案）时回填默认值 —— 那不是错误。
 */
int ui_data_device_levels_get(int *out_volume, int *out_brightness);
/**
 * 把音量 / 屏幕亮度档位写回 `/config/profile.json`（原子写，doc/04 §2.3）。
 *
 * **读-改-写**：只改 `volume_level` / `brightness_level` 这两个数字，
 * 文件里的其它字段（`paired` / 宵禁 / 护栏 / 配额等）原样保留。
 * 读不到原文件时**不写**（宁可这次不落盘，也不拿一份残缺文件盖掉原档案）。
 */
int ui_data_device_levels_set(int volume, int brightness);

/* ===================== 档案（离线降级用） ===================== */
/** 读 `/config/profile.json` 里的登记标志。读不到时按未登记处理。 */
int ui_data_read_paired(int *out_paired);

/* ===================== 存储卡管理（设置页「存储卡」二级页） ===================== */
/*
 * 整卡格式化：卸载后以 format_if_mount_failed=true 重挂，
 * 挂不上时 IDF 层会写分区表 + f_mkfs 重建 FAT 文件系统。
 * 会清空整张卡（/config、/records、/books、/subjects 全没）；
 * Wi-Fi 配置在 NVS（flash）里，不受影响，不用重新配网。
 */
int ui_data_storage_format_card(void);
/* 清空卡上的内容（书籍/学科包/记录/缓存），保留 /config 配网档案。 */
int ui_data_storage_clear_content(void);
/* 读卡的总量与已用量。卡未挂载时返回负的错误码。 */
/*
 * **异步**读卡空间：投递不等待，结果发布到跨核模块（UI 轮询取）。
 *
 * 为什么要有异步版：存储卡页每 2 秒刷一次容量。同步读会把 **UI 线程**卡住
 * 最多 1.5 秒 —— 卡一忙界面就周期性僵住（按什么都没反应）。
 * 配合 include/ui_storage_space.h 的发布/读取接口使用。
 */
int ui_data_storage_space_async(void);

int ui_data_storage_space(uint64_t *out_total, uint64_t *out_used);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_UI_DATA_H */
