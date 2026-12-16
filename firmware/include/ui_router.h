/*
 * ui_router.h —— LVGL 页面路由 + 浮层优先级 + 手势仲裁
 *
 * 契约来源:
 *   - abbot/doc/03 §二  三区固定屏幕骨架
 *   - abbot/doc/03 §三  三层全局浮层抢占优先级
 *   - abbot/doc/03 §四  页面级摇杆手势仲裁表
 *   - abbot/doc/07      电子书模块子页面与语音屏蔽规则
 *
 * 铁律:
 *   1. 长按 600ms 的判定**只由 HAL 裁定**（board_config.h 的 LONG_PRESS_MS），
 *      UI 层严禁自己计时、严禁另设阈值 —— 这里只消费 HAL 给出的结论。
 *   2. 短按 = 确定；长按 = 退出。按住 >=600ms 后**松开**才生效。
 *   3. 录音浮层里短按 = 结束并提交，上推 = 取消，长按 = 取消。
 *   4. 阅读模块（PAGE_BOOKSHELF / PAGE_READER / PAGE_BOOK_MENU / PAGE_BOOK_TOC /
 *      PAGE_BOOK_JUMP / PAGE_BOOK_LOCKED）内**全局屏蔽录音浮层**，摇杆只做翻页/亮度/跳章/返回。
 *   5. UI 层严禁执行任何阻塞式网络或 TF 卡 IO —— 网络归 task_net_worker，存储归 task_storage。
 */
#ifndef ABBOT_UI_ROUTER_H
#define ABBOT_UI_ROUTER_H

#include <stdint.h>

#include <stdbool.h>
#include <stdint.h>

#include "cards.h"
#include "hal_shared.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ===================== 页面 ID ===================== */

/* doc/03 的 13 个核心页面（PAGE_MANUAL_CLOCK 已随 F9-1 移除） */
typedef enum {
    PAGE_HOME = 0,          /* 首页仪表盘 */
    PAGE_OOBE,              /* 首次开机引导 */
    PAGE_WIFI_SCAN,         /* WiFi 扫描与选择 */
    PAGE_SETTINGS,          /* 设置 */
    PAGE_SUBJECT_LIST,      /* 学科包列表 */
    PAGE_CARD_STUDY,        /* 学科包卡片 */
    PAGE_CAMERA,            /* 取景器 */
    PAGE_SOLVE_RESULT,      /* 解析结果 */
    PAGE_KEYBOARD,          /* 文本输入（答案录入等） */
    PAGE_OTA,               /* 固件升级 */
    PAGE_POMODORO,          /* 番茄钟 */
    PAGE_CITY,              /* 选择城市（设置页入口，doc/05 §5.2） */
    /* 语音问答页（2026-12-09）：首页「语音提问」先进这一页，再在页里说话 ——
       语音提问要**有上下文**（在某个功能里），不能一按就凭空录一段。 */
    PAGE_VOICE,             /* 语音问答 */
    /* 音量 / 屏幕亮度调节页（2026-12-11）：设置页的「音量」「屏幕亮度」进入这一页，
       页面里用仿真图形展示当前档位，上下键调节 —— 不在设置页原地调。 */
    PAGE_LEVELS,            /* 音量 / 亮度调节（二级页） */
    /* 存储卡管理（2026-12-11）：设置页「存储卡」进入这一页，
       网格化选择「清空内容 / 格式化 / 恢复出厂」，长按确认。 */
    PAGE_STORAGE,           /* 存储卡管理（二级页，网格选择） */
    PAGE_COUNT
} ui_page_t;

/* doc/07 电子书模块子页面（不进 14 页计数） */
typedef enum {
    PAGE_BOOKSHELF = 100,   /* 书架 */
    PAGE_READER,            /* 阅读正文 */
    PAGE_BOOK_MENU,         /* 阅读菜单 */
    PAGE_BOOK_TOC,          /* 目录 */
    PAGE_BOOK_JUMP,         /* 跳转 */
    PAGE_BOOK_LOCKED,       /* 宵禁锁屏 */
    PAGE_EPUB_READER,       /* 漫画 EPUB 图片阅读 */
    PAGE_BOOK_COUNT
} ui_book_page_t;

/* ===================== 浮层 ===================== */

/* 抢占优先级高 -> 低。同一时刻只有最高优先级浮层可见。 */
typedef enum {
    OVERLAY_NONE = 0,
    OVERLAY_CONFIRM,        /* 最高：确认框（危险操作二次确认，确认/取消用短按选） */
    OVERLAY_REMINDER,       /* 高：错误/状态提示卡片（承载 ui_error 的卡片级错误） */
    OVERLAY_RECORDING,      /* 中：语音录音浮层 */
    OVERLAY_TOAST,          /* 低：底部 2 秒提示条，严禁覆盖上面两层 */
    OVERLAY_COUNT
} ui_overlay_t;

/* ===================== 手势 ===================== */

typedef enum {
    GESTURE_NONE = 0,
    GESTURE_UP,
    GESTURE_DOWN,
    GESTURE_LEFT,
    GESTURE_RIGHT,
    GESTURE_CLICK,          /* 短按：确定 */
    GESTURE_LONG            /* 长按 >=600ms 后松开：退出 */
} ui_gesture_t;

/* ===================== 对外 API ===================== */

/* 建 LVGL 页面骨架：一次性创建所有页面与浮层，之后只做显隐切换。 */
void ui_router_init(void);
/** 重新走开机判定（已配网→首页，裸机→首次引导）；不重建页面。 */
void ui_router_boot_decide(void);

/* 切页。切页会自动关掉低优先级浮层（提醒弹窗除外，它只允许被自己替换）。 */
void ui_router_go(ui_page_t page);
void ui_router_go_book(ui_book_page_t page);
ui_page_t ui_router_current(void);
/** 当前所在的电子书子页面（不在模块内时返回 PAGE_BOOKSHELF）。 */
ui_book_page_t ui_router_current_book(void);
bool ui_router_in_book_module(void);

/* 浮层：push 后按优先级抢占，返回真正显示的那一层。 */
ui_overlay_t ui_overlay_push(ui_overlay_t overlay);
void ui_overlay_pop(ui_overlay_t overlay);
ui_overlay_t ui_overlay_top(void);

/* 手势入口。gesture 由 HAL 裁定短按/长按；本函数只做路由，不自己计时。 */
void ui_router_handle_gesture(ui_gesture_t gesture);

/* HAL 摇杆事件入口：把 HAL 归类好的事件翻译成 UI 手势。 */
void ui_router_handle_joystick(const joystick_event_t *ev);

/* 轻量提示条（最低优先级浮层，2 秒自动消失）。 */
void ui_toast(const char *text);

/* 渲染循环：由 task_ui_fsm 调用，内部用 lv_timer 驱动，不阻塞。 */
void ui_router_tick(void);

/**
 * 收到云端应答（Core 1 侧入口，由 task_ui_fsm 调用）。
 *
 * `payload` 是解密后的业务明文，**所有权转移给 UI 层**（本函数负责释放旧缓冲，
 * 新缓冲由本层持有并最终释放）。业务码语义：
 *   0    成功
 *   4004 学段未设置（doc/05 §5.1：显示「请先在设置里完成学段选择」）
 *   其他 网关业务码或 -1 网络/协议失败
 */
void ui_router_handle_net_reply(int32_t biz_code, char *payload, uint32_t len);

/** 取最近一次云端应答的业务明文（供页面渲染；无应答时返回 NULL）。 */
const char *ui_router_last_reply(uint32_t *out_len);

/**
 * 收到学科卡片包（网络任务解好的明文）。
 *
 * `pack` 是网络任务交过来的堆内存，**所有权转移给 UI 层**（本函数负责释放）。
 * `rc` 是 `CARDS_OK`（>=0，卡片张数）或负的错误码。
 *
 * 成功时自动跳到翻卡学习页；失败时给一句温和的中文提示
 * （不出现加密、密钥这类技术词）。
 */
void ui_router_handle_cards(card_pack_t *pack, int rc);

/**
 * 设备接入状态变化（自动登记，doc/04 §1.2）。
 *
 * 由 UI 任务在收到网络任务的 kind=5 消息时调用：
 *   - 刷新 OOBE 页的进度文案；
 *   - 接入成功（`UI_PAIR_STATE_READY`）时**自动跳首页** —— 设备侧零输入。
 *
 * `state` 取 `UI_PAIR_STATE_*`（hal_shared.h）。
 */
void ui_router_set_pair_state(int state);

/* ===================== 语音播报状态（F4-4） ===================== */
/**
 * 解析结果页**底部菜单上方**那一行语音状态（产品口径 1：AI 语音回答必须有）。
 *
 *   UI_VOICE_STATE_NONE     无状态 —— 不显示任何文案（默认）
 *   UI_VOICE_STATE_FETCHING 正在获取语音（已把下载请求投给网络任务）
 *   UI_VOICE_STATE_PLAYING  正在播报（已下载落盘并投给音频任务）
 *   UI_VOICE_STATE_FAILED   获取失败 —— 提示「请稍后重试」
 *
 * 播完（kind=7）回到 NONE：状态行清掉，不留在屏幕上。
 */
#define UI_VOICE_STATE_NONE     0
#define UI_VOICE_STATE_FETCHING 1
#define UI_VOICE_STATE_PLAYING  2
#define UI_VOICE_STATE_FAILED   3

/** 更新语音状态行（UI 核内部调用；跨核回报由 tasks.cpp 转发过来）。 */
void ui_router_set_voice_status(int state);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_UI_ROUTER_H */
