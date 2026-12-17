/*
 * ui_pages.h —— 页面与浮层的构建/显隐接口
 *
 * 契约来源: abbot/doc/03 §二 三区骨架 / §三 浮层优先级 / §五 14 页线框,
 *           abbot/doc/07 电子书子页面。
 *
 * 本头只暴露"建页面"与"显隐", 不暴露路由决策 —— 路由在 ui_router.h。
 */
#ifndef ABBOT_UI_PAGES_H
#define ABBOT_UI_PAGES_H

#include <stdbool.h>

#include "cards.h"
#include "lvgl.h"
#include "ui_router.h"
#include "ui_weather.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 一次性构建全部页面与浮层。parent 一般是 LVGL 根屏幕或一个全屏容器。 */
void ui_pages_init(lv_obj_t *parent);

lv_obj_t *ui_page_root(ui_page_t page);
lv_obj_t *ui_page_content(ui_page_t page);
/**
 * 建一个正文 / 标题标签（样式与页面内一致）。
 * 给需要自己持有并刷新文字的 UI 模块用（如固件升级页）。
 */
lv_obj_t *ui_pages_make_label(lv_obj_t *parent, const char *text, bool title);
/**
 * 阅读字库（GB2312 全集）—— 渲染**模型生成的文本**用（回答里有 ① ² √ ∠）。
 * 界面字库里没有这些字，用界面字库会显示成方块。
 */
const lv_font_t *ui_pages_read_font(void);
lv_obj_t *ui_page_root_book(ui_book_page_t page);
lv_obj_t *ui_page_content_book(ui_book_page_t page);

/* ---------- 列表光标（doc/03 §三 页面级仲裁表） ---------- */
/**
 * 移动页面内的列表光标。返回移动后的光标索引；页面无可选行时返回 -1。
 * 光标渲染成行首标记（`> ` 选中 / `  ` 未选），与 doc/03 线框一致。
 */
int ui_pages_cursor_move(ui_page_t page, int delta);
/** 当前光标索引（无可选行时 -1）。 */
int ui_pages_cursor_index(ui_page_t page);
/** 光标复位到首行（进入页面时调用）。 */
void ui_pages_cursor_reset(ui_page_t page);

/* ---------- 格子选择器（3 列网格，用于「选项型」页面） ---------- */
/*
 * 开始建一个格子页。
 *
 * 为什么有它：320×480 竖屏一列列表只露 6~8 行，34 个省要翻十几屏。
 * 格子页一屏 15~24 个候选，且与首页六宫格、虚拟键盘同一套操作：
 *   上下 = 换行，左右 = 行内移动，边界不循环，短按选中，长按逐级返回。
 *
 * 与列表页**共用光标与项序** —— 页面动作（短按进哪一页）不用改，
 * 只有排版与导航变了。
 */
void ui_pages_grid_begin(ui_page_t page, lv_obj_t *parent, int cols, int rows_visible);
/* 加一格。out_value 可传一个副标签指针（显示当前值）。返回项序号。 */
int ui_pages_grid_add(ui_page_t page, const char *text, lv_obj_t **out_value);
/* 改某格标题（动态列表用）。 */
void ui_pages_grid_set_text(ui_page_t page, int index, const char *text);
void ui_pages_grid_set_value(ui_page_t page, int index, const char *text);
/* 重画（文字 + 当前格高亮 + 滚动）。 */
void ui_pages_grid_render(ui_page_t page);
/* 2-D 移动光标：dcol=±1 行内、drow=±1 换行。返回移动后的项序号。 */
int ui_pages_grid_move(ui_page_t page, int dcol, int drow);
/* 该页格子数。 */
int ui_pages_grid_count(ui_page_t page);
/* 该页是不是格子页（0 = 不是）。 */
int ui_pages_grid_cols(ui_page_t page);
/* 设置格子项数（动态列表用）。 */
void ui_pages_grid_set_count(ui_page_t page, int count);
/* 取格子容器对象。 */
lv_obj_t *ui_pages_grid_cell(ui_page_t page, int index);
/* 格子区原点（默认 0,0）。 */
void ui_pages_grid_set_origin(ui_page_t page, int x, int y);
/* ---------- 存储卡管理页（PAGE_STORAGE）：设置页「存储卡」二级页 ---------- */
/*
 * 网格化选择（2 列 × 2 行），不是文字列表：
 *   格0 存储状态（信息格，不可选）   格1 清空内容（保留设置）
 *   格2 格式化 TF 卡（危险）         格3 恢复出厂（危险）
 * 危险项必须**长按**才执行，短按只是选中。
 */
#define UI_STORAGE_ITEM_STATUS 0  /* 状态格（不可执行） */
#define UI_STORAGE_ITEM_CLEAR  1  /* 清空内容（保留 /config） */
#define UI_STORAGE_ITEM_FORMAT 2  /* 整卡格式化（重写文件系统） */
#define UI_STORAGE_ITEM_FACTORY 3 /* 恢复出厂（清内容 + 重置档案） */
#define UI_STORAGE_ITEM_COUNT  4

/* 进入存储卡页：建网格、读卡状态刷新。 */
void ui_pages_storage_enter(void);
/* 当前光标所在的操作项（UI_STORAGE_ITEM_*）。 */
int ui_pages_storage_item(void);
/* 刷新状态格（容量/已用/是否挂载）。 */
void ui_pages_storage_refresh(void);
/* 执行当前项。危险项需先长按确认（router 负责调用时机）。 */
int ui_pages_storage_execute(int item);
/*
 * 短按某个操作项：
 *   温和项（清空内容）直接执行；
 *   危险项（格式化 / 恢复出厂）**弹确认框**，等用户在框里选「确定/取消」。
 * 返回 0 = 已受理，负值 = 出错。
 */
int ui_pages_storage_activate(int item);
/** 确认框点了「确定」后执行待办操作（router 调用）。 */
void ui_pages_storage_commit(int pending_action);

/* 定期刷新状态格（容量会随下载/删除变化），只在存储卡页上跑。 */
void ui_pages_storage_tick(uint32_t now_ms);

/* 音量 / 屏幕亮度调节页（PAGE_LEVELS）：二级页，页里有仿真图形。 */
void ui_pages_levels_enter(int mode);   /* mode: 0=音量 1=屏幕亮度 */
int ui_pages_levels_active(void);
void ui_pages_levels_adjust(int delta);
void ui_levels_render(void);

/* ---------- 首页宫格光标（3 列 × 2 行） ---------- */
/**
 * 移动首页宫格光标。dx=±1 换列、dy=±1 换行（摇杆五向）。
 * 返回移动后的格子索引（0..5，row-major）。
 */
int ui_pages_home_move(int dx, int dy);
/** 首页当前选中的格子索引（0..5）。 */
int ui_pages_home_index(void);
/** 首页光标复位到第一个格子（进入页面时调用）。 */
void ui_pages_home_reset(void);

/* ---------- 解析结果页（接云端真实内容） ---------- */
/**
 * 写入解析结果页：解题步骤正文 + 费曼反问。
 * 正文按行分屏显示，滚动由 `ui_pages_solve_scroll` 控制。
 */
void ui_pages_set_solve_result(const char *markdown, const char *question);
/* 结果页模式：true = 拍照识物（标题改「识别结果」，隐藏追问 UI）；false = 拍题导学 */
void ui_pages_set_result_identify(bool on);
bool ui_pages_result_is_identify(void);

/**
 * 语音播报状态行（解析结果页**底部菜单上方**，F4-4）。
 *
 * `state` 取 `UI_VOICE_STATE_*`（ui_router.h）：
 *   NONE 不显示 / FETCHING 正在获取语音 / PLAYING 正在播报 / FAILED 提示稍后重试。
 * 播完由 UI 核置回 NONE，状态行随之清掉。
 */
void ui_pages_set_voice_status(int state);
/** 替换某页的底部提示文案（与状态提示共用同一条）。 */
void ui_pages_set_page_hint(ui_page_t page, const char *text);
/** 正文滚动（delta=+1 下一屏，-1 上一屏）。返回是否真的滚动了。 */
bool ui_pages_solve_scroll(int delta);

/* ---------- 番茄钟（真计时器，doc/03 §五 第 8 页） ---------- */
/**
 * 番茄钟页的**初始化**：时长重置为默认 25 分钟，状态 = 「选一个时长」。
 *
 * 时长**不落盘**（产品定 2026-12-08）：选一次就本次生效，下次进来还是 25。
 * 短按 = 开始 / 暂停 / 继续，长按 = 结束并退出（doc/03 §3.2）。
 *
 * ⚠️ 只有**真正进入**番茄钟时才调用；从数字键盘输完时长回来时**不能**调
 * —— 那会把刚设好的分钟数重置回 25。
 */
void ui_pages_pomodoro_reset(void);
/** 计时推进（由 UI 任务每轮调用，now_ms 为毫秒计数）。到点时出声并进入「已完成」态。 */
void ui_pages_pomodoro_tick(uint32_t now_ms);
/** 短按：开始（准备开始态）/ 暂停 / 继续（已完成后再按一次则重新开始）。 */
void ui_pages_pomodoro_toggle(void);
/** 长按：结束并退出（停止计时，不弹提示）。 */
void ui_pages_pomodoro_stop(void);
/**
 * 选一个预设时长（分钟）。
 *
 * **正在跑 / 已暂停时返回 false** —— 时长被锁定（产品定 2026-12-08：
 * 「正在跑的时候不要修改时间」）。
 */
bool ui_pages_pomodoro_set_preset(int minutes);
/** 当前时长（分钟）—— 自定义完从键盘回来时用它。 */
int ui_pages_pomodoro_minutes(void);

/** 番茄钟时长范围（分钟）—— 5~60（pomo_state.h）。UI 要拿它提示用户。 */
int ui_pages_pomodoro_min_range(void);
int ui_pages_pomodoro_max_range(void);
/** 时长是否被锁定（跑着 / 暂停中）—— 路由层用它决定要不要给提示。 */
bool ui_pages_pomodoro_duration_locked(void);
/**
 * 短按：选中光标所在的列表项。
 *
 * 返回 0 = 已就地处理；返回 1 = 需要进数字键盘（路由层去切页面）。
 */
int ui_pages_pomodoro_select_item(int idx);
/** 自定义时长输完（数字键盘确定）—— 落到番茄钟页。minutes <= 0 表示非法，不改。 */
bool ui_pages_pomodoro_set_custom(int minutes);

/* ---------- 本地内容（读 TF 卡，doc/04 §二） ---------- */
/** 刷新首页「今日课程」（读 `/config/schedule.json`）。读不到时出温和空态。 */
void ui_pages_refresh_home(void);
/**
 * 刷新设置页「所在城市」右侧的值（给用户看的中文名）。
 * 没设置过时传 NULL → 显示「未设置」。
 */
void ui_pages_set_city_label(const char *zh);

/* ---------- 选择城市页（F9-3：省市两级联动） ---------- */
/** 进入城市页：回到「省列表」层级，光标复位并重画。 */
void ui_pages_city_enter(void);
/** 上下移动光标（-1 上一项 / +1 下一项）。返回移动后的下标。 */
int ui_pages_city_move(int delta);
/* 城市页：左右 = 行内移动（格子）。 */
int ui_pages_city_move_col(int delta);
/**
 * 短按：
 *   - 省层级 → 进入该省的市列表，返回 0（还没选完）；
 *   - 市层级 → 城市已选定，返回 1（落盘/上报由 ui_router 执行）。
 */
int ui_pages_city_select(void);
/**
 * 长按：
 *   - 市层级 → 退回省列表，返回 0；
 *   - 省层级 → 已经到顶，返回 1（调用方回设置页）。
 */
int ui_pages_city_back(void);
/** 当前选中的城市中文名（NULL = 还没选到城市；省层级时为 NULL）。 */
const char *ui_pages_city_selected_name(void);
/**
 * 当前选中的城市行政区划码（NULL = 没有）。
 * 台湾 22 条是 GeoNames 第三方 id（形如 tw1665194）—— **不是行政区划码**，
 * 但照原样存，不替产品做取舍。
 */
const char *ui_pages_city_selected_code(void);
/** 刷新书架列表（读 `/books/` 下的真实书籍）。 */
void ui_pages_refresh_bookshelf(void);
/** 书架光标移动（-1 上一项 / +1 下一项）。返回移动后的索引。 */
int ui_pages_bookshelf_move(int delta);
/** 打开光标所在的那本书并渲染第一页。成功返回 0。 */
int ui_pages_bookshelf_open_selected(void);
/** 阅读页翻页：下一页 / 上一页（UTF-8 边界安全）。 */
void ui_pages_reader_next_page(void);
void ui_pages_reader_prev_page(void);

/* ---------- 阅读护栏（doc/07 §2.3 / §2.4） ---------- */
/**
 * 打开书籍前的护栏检查：宵禁时段、或今日课外阅读时长已达上限 → 返回 false，
 * **不进入阅读**。被锁时把温和的中文提示写进宵禁提示页（由路由切过去）。
 */
bool ui_pages_reader_guard_check(void);
/**
 * 阅读计时推进（doc/07 §2.4）：只有阅读页在前台、无浮层遮挡、屏幕点亮时
 * 才累计当日阅读秒数；其余情况一律暂停。
 */
void ui_pages_reader_tick(uint32_t now_ms, bool active);
/** 离开阅读页：保存阅读进度与当日阅读时长（doc/07 §2.3 / §2.4）。 */
void ui_pages_reader_leave(void);
/** 设置宵禁/上限提示页的文案（温和中文，不出现技术术语）。 */
void ui_pages_set_book_locked_text(const char *title, const char *body);

/* ---------- 专注时长（番茄钟页内，纯内存不落盘） ---------- */
/** 当前专注时长（分钟）。不落盘 —— 退出页面即失效。 */
int ui_pages_focus_minutes(void);

/* ---------- 音量 / 屏幕亮度设置（PAGE_SETTINGS，F9-2） ---------- */
/** 调整音量档位（delta = -1 减一档 / +1 加一档；1~5 档），立即生效并落盘。 */
void ui_pages_volume_adjust(int delta);
/** 调整屏幕亮度档位（delta = -1 减一档 / +1 加一档；1~5 档），立即生效并落盘。 */
void ui_pages_brightness_adjust(int delta);
/** 开机回读：把保存的音量 / 亮度档位应用到硬件（重启后仍在）。 */
void ui_pages_apply_saved_levels(void);

/* ---------- 取景预览（PAGE_CAMERA，F4-1） ---------- */
/** 进拍题页：打开取景预览。 */
void ui_pages_camera_enter(void);
/* 拍照后的状态：busy=1 显示「正在识别题目…」并禁止重复拍照。 */
void ui_pages_camera_set_busy(int busy);
void ui_pages_camera_set_identify(bool on);
int ui_pages_camera_is_busy(void);
/** 出拍题页：关掉预览（不再取帧，不耗电）。 */
void ui_pages_camera_leave(void);
/** 每帧轮询：换上新到的预览帧。 */
void ui_pages_camera_tick(void);
/** AF 状态轮询（F4-2）：内部按 ~100ms 节流，只在拍题页调用。 */
void ui_pages_camera_af_tick(void);

/* ---------- 卡片掌握度（F8-2） ---------- */
/** 把一张卡标记成已学（答对才算）；读-改-写本地 progress.json。 */
void ui_pages_mark_card_learned(const char *card_id);

/* ---------- Wi-Fi 扫描页（真实扫描结果） ---------- */
/**
 * 进入 Wi-Fi 扫描页：清空旧列表并**请求扫描**。
 * 真正的扫描在网络任务（Core 0）里做，UI 只提交请求（doc/02 §4.1）。
 */
void ui_pages_wifi_scan_enter(uint32_t now_ms);
/** 每轮 UI 心跳：轮询扫描结果与连接状态，刷新页面。 */
void ui_pages_wifi_scan_tick(uint32_t now_ms);
/** 上下移动光标（-1 上 / +1 下）。返回移动后的光标索引。 */
int ui_pages_wifi_scan_move(int delta);
int ui_pages_wifi_scan_move_col(int delta);
/** 短按：选中热点 →（加密的）进键盘输密码；（开放的）直接连接；「重新扫描」→ 重扫。 */
void ui_pages_wifi_scan_action(uint32_t now_ms);
/** 从键盘页确认后回来：用键盘里输的密码去连这个网络。 */
void ui_pages_wifi_scan_connect(const char *ssid, const char *password, uint32_t now_ms);

/**
 * 标记「下一步是回到 Wi-Fi 列表页」——
 *   键盘页长按退出 / 60 秒无操作退出时调用。
 *
 * 为什么需要它（F3-3 配网全流程走查发现）：
 *   这两条退出路走的是 ui_router_go(PAGE_WIFI_SCAN)，
 *   而进页动作会把**已扫到的热点列表清空、光标归零、并重新扫一次**。
 *   于是「密码输到一半，想退出换一个网络」的用户会发现：
 *   刚扫到的列表没了、光标回到第一条、还得等一次扫描 ——
 *   输了一半的密码全白费。
 *
 * 标记后，下一次进列表页会**保留原列表与光标位置**，不重新扫描。
 */
void ui_pages_wifi_scan_keep_list_on_return(void);

/* ---------- 虚拟键盘（真键盘，doc/03 §五 第 12 页） ---------- */
/** 进入键盘页：设定输入对象（标题里的 SSID）与是否掩码显示。 */
void ui_pages_keyboard_enter(const char *title, bool masked, uint32_t now_ms);
/**
 * 进「数字模式」：自定义番茄时长用（产品定 2026-12-08）。
 *
 * 与密码键盘的差别：只有 0-9 + 退格/清除/确定；不掩码；最多 2 位；标题不写「输入密码」。
 */
void ui_pages_keyboard_enter_digits(const char *title, uint32_t now_ms);
/** 四向移动光标（dx / dy 取 -1 / 0 / 1）。 */
void ui_pages_keyboard_move(int dx, int dy, uint32_t now_ms);
/** 短按：输入字符 / 触发功能键。 */
void ui_pages_keyboard_action(uint32_t now_ms);
/** 短按了「确认」返回 true（此时用 ui_pages_keyboard_text 取内容）。 */
bool ui_pages_keyboard_confirmed(void);
/** 取当前输入内容（明文；调用方**不得**打印它）。 */
const char *ui_pages_keyboard_text(void);
/** 键盘的输入对象（SSID）；没有就是空串。 */
const char *ui_pages_keyboard_target(void);
/** 键盘页心跳：60 秒无操作返回 true（调用方据此退出）。 */
bool ui_pages_keyboard_tick(uint32_t now_ms);
/** 退出键盘页：清掉内存里的输入内容。 */
void ui_pages_keyboard_leave(void);

/* ---------- 顶栏三格（doc/03 §二 三区骨架） ---------- */
/**
 * 写顶部状态栏三格：左 = 天气，中 = Wi-Fi，右 = 电量百分比。
 *
 * 三格**对所有页面是同一份内容** —— 天气来自服务端心跳，Wi-Fi 与电量来自设备自身，
 * 都不是页面级信息，所以一次写全部页面，切页时不用补写。
 * 天气传 NULL = 留空；电量传负数 = 还没读到，留空。
 * 三格都没变则不重排文字（LVGL 每次 set_text 都会重排）。
 */
void ui_pages_set_status(const char *weather, const char *wifi, int battery_pct);

/* 顶栏时钟（24 小时制）：UI 任务每轮调一次，内部只在分钟变化时重绘。 */
void ui_pages_clock_refresh(void);

/* ---------- 学科卡片（doc/04 §四） ---------- */
/** 刷新学科包列表（读卡上 /subjects 下的真实学科包）。 */
void ui_pages_refresh_subject_list(void);
/* 学科包在列表上显示的名称（读 meta.json 的 name；读不到回退目录名）。 */
const char *ui_subject_pack_display_name(const char *pack_id);
/** 当前选中的学科包 id（没有则空串）。 */
const char *ui_pages_selected_pack_id(void);
/** 载入卡片集（UI 持有指针，不拷贝 —— 上层持有所有权）。 */
void ui_pages_set_cards(const card_pack_t *pack);
/** 已载入的卡片张数（0 = 没有）。 */
int ui_pages_card_count(void);
/** 当前这张卡的序号（0 起）。 */
int ui_pages_card_index(void);
/** 当前是不是显示背面（答案）。 */
bool ui_pages_card_answer_shown(void);
/** 当前学科包 id（卡片页用；没有卡片集则空串）。 */
const char *ui_pages_current_pack_id(void);
/** 当前卡片的 id（卡片页用；没有卡片集则空串）。 */
const char *ui_pages_current_card_id(void);
/** 显示第 index 张卡（show_answer = true 显示背面）。 */
void ui_pages_show_card(int index, bool show_answer);

/* ---------- 阅读子页：菜单 / 章节目录 / 百分比定位（doc/07 §4.2 ③④⑤） ---------- */
/** 菜单项动作码（ui_router 依此跳转）。 */
#define UI_BOOK_ACT_TOC      0   /* 章节目录跳转 */
#define UI_BOOK_ACT_JUMP     1   /* 百分比进度定位 */
#define UI_BOOK_ACT_BRIGHT   2   /* 屏幕亮度 */
#define UI_BOOK_ACT_BACK     3   /* 返回书架 */

/** 进入阅读菜单页：重建条目，光标复位。 */
void ui_pages_book_menu_enter(void);
/** 菜单光标上下移动（-1 上 / +1 下），返回移动后的光标位置。 */
int  ui_pages_book_menu_move(int delta);
/** 当前光标指向的菜单动作码（UI_BOOK_ACT_*）。 */
int  ui_pages_book_menu_select(void);
/** 菜单内容重画（亮度变了之后刷新显示）。 */
void ui_pages_book_menu_refresh(void);

/** 进入章节目录页：重建条目，光标复位。 */
void ui_pages_book_toc_enter(void);
/** 目录光标上下移动（-1 上 / +1 下），返回选中的章节序号。 */
int  ui_pages_book_toc_move(int delta);
/** 目录左右翻页（-1 上一页 / +1 下一页），返回页号。 */
int  ui_pages_book_toc_page(int delta);
/** 跳到当前选中的章节。返回新的正文偏移，失败返回 -1。 */
int  ui_pages_book_toc_select(void);

/** 进入百分比定位页：目标初值 = 当前阅读进度。 */
void ui_pages_book_jump_enter(void);
/** 目标百分比微调（delta = ±1 或 ±10）。 */
void ui_pages_book_jump_adjust(int delta);
/** 跳到目标百分比。返回新的正文偏移，失败返回 -1。 */
int  ui_pages_book_jump_select(void);

/* ---------- 设备接入状态（自动登记，doc/04 §1.2） ---------- */
/**
 * 刷新 OOBE 页的接入进度文案。
 * `state` 取 `UI_PAIR_STATE_*`（hal_shared.h）；UI 只渲染，不自己发网络请求、不自己计时。
 */
void ui_pages_set_pair_state(int state);

void ui_pages_settings_sleep_text(int minutes);
/** 进入休眠前把会话状态落盘（阅读进度 + 当日阅读时长，doc/07 §2.3 / §2.4）。 */
void ui_pages_save_session_state(void);

lv_obj_t *ui_overlay_root(ui_overlay_t overlay);
/** 设置固件升级页底部按钮文字（「开始升级」/「检查更新」）。 */
void ui_pages_ota_set_button_text(const char *text);
/* ---------- 漫画 EPUB 阅读（PAGE_EPUB_READER） ---------- */
bool ui_pages_bookshelf_selected_is_epub(void);
int ui_pages_epub_open_selected(void);
void ui_pages_epub_next(void);
void ui_pages_epub_prev(void);
bool ui_pages_epub_rtl(void);
void ui_pages_epub_refresh(void);
void ui_pages_epub_leave(void);

void ui_overlay_set_text(ui_overlay_t overlay, const char *text);
/** 录音电平条（0~5 档，录音浮层显示用）。 */
void ui_overlay_set_record_level(uint8_t level);
void ui_overlay_set_visible(ui_overlay_t overlay, bool visible);

/* ---------- 确认框（OVERLAY_CONFIRM） ----------
 *
 * 危险操作（格式化 TF 卡 / 恢复出厂）的**二次确认**。
 * 为什么用确认框而不是「长按确认」：
 *   长按在这台设备上已经被「逐级返回」占用了（各页面长按 = 退出）——
 *   同一个手势不能既当确认又当退出，二者互斥，用户根本不知道按了会怎样。
 *   确认框把两件事分开：**短按 = 选择（确定/取消）**，长按 = 退出当前页。
 *
 * 交互：
 *   上下 / 左右 = 在「确定」「取消」之间移动光标
 *   短按      = 选中当前项（确定则执行，取消则关闭）
 *   长按      = 关闭确认框（等同取消）
 */
#define UI_CONFIRM_CHOICE_CANCEL 0
#define UI_CONFIRM_CHOICE_OK     1

/**
 * 打开确认框。title 是标题，detail 是说明文字，ok_text/cancel_text 是两个按钮文案。
 *
 * pending_action：点「确定」后要执行的动作编号（由 ui_confirm_commit 的回调解释）。
 * 传 -1 表示没有待执行动作（纯提示框）。
 */
void ui_confirm_open(const char *title, const char *detail,
                     const char *ok_text, const char *cancel_text,
                     int pending_action);
/** 关闭确认框。 */
void ui_confirm_close(void);
/** 确认框是否开着。 */
bool ui_confirm_is_open(void);
/** 当前光标选的是哪一项（UI_CONFIRM_CHOICE_*）。 */
int ui_confirm_choice(void);
/** 移动光标（delta = ±1）。 */
void ui_confirm_move(int delta);
/** 短按选中：返回被选中的一项，并关闭确认框。 */
int ui_confirm_select(void);
/** 确认框点「确定」后要执行的动作编号（-1 = 无）。 */
int ui_confirm_pending_action(void);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_UI_PAGES_H */
