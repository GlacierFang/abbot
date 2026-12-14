/*
 * ui_voice_chat.h —— 语音问答页的**对话式**界面（2026-12-10）
 *
 * 为什么单独一个模块：语音问答页要显示**一问一答的多轮对话**，
 * 而不是「按一下 → 跳到解题步骤页看一次答案」。
 * 这套逻辑（攒对话、渲染、滚动、给下一轮带上下文）自成一体，
 * 塞进 ui_pages.cpp 会把那个文件撑得没法看。
 *
 * 页面结构（320×480，内容区 304 宽）：
 *   ┌──────────────────────────────┐
 *   │ 语音问答                       │  标题
 *   │ 你：鸡兔同笼怎么算？             │  ← 学生问（accent 色）
 *   │ 小虾：设鸡有x只、兔有y只…        │  ← 助手答（正文色）
 *   │ 你：那第二步呢？                 │
 *   │ 小虾：第二步是列方程…             │
 *   │                              │
 *   │ [ 短按说话 ]                  │  输入提示（不可点，见下）
 *   └──────────────────────────────┘
 *
 * 「开始说话」那块**不是可点的按钮** —— 这台设备没有触摸输入
 * （无 lv_indev 指针输入），屏幕上的东西按不动。它只是视觉锚点，
 * 真正的入口是**摇杆中心键短按**。
 */
#ifndef UI_VOICE_CHAT_H
#define UI_VOICE_CHAT_H

#include <stdbool.h>
#include <stddef.h>

#include "lvgl.h"
#include "ui_router.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- 对话记录（最多几轮） ---------- */
/** 一轮对话最多保留几轮 —— 超出的旧轮次丢弃（屏幕只放得下几轮）。 */
#define UI_VOICE_CHAT_MAX_TURNS 6
/** 单条消息的字节上限（UTF-8）。 */
#define UI_VOICE_CHAT_MSG_MAX 2048
/** 发给云端的历史上限（多轮上下文用）。 */
#define UI_VOICE_CHAT_HIST_MAX 1200

/**
 * 往对话里加一条**学生问**（ASR 转写原文）。
 * 空串直接忽略 —— 没听清就不显示，免得屏幕上出现一个空的「你：」。
 */
void ui_voice_chat_add_question(const char *text);

/**
 * 往对话里加一条**助手答**。
 * text 可以是 Markdown（解题步骤页那套渲染规则）。
 */
void ui_voice_chat_add_answer(const char *text);

/**
 * 取**要发给云端的历史**（多轮上下文）。
 * 格式：「学生：…\n小虾：…\n」，最多 UI_VOICE_CHAT_HIST_MAX 字节。
 * 返回的指针指向内部缓冲，下次调用会被覆盖 —— 用完立刻用。
 */
const char *ui_voice_chat_history(void);

/** 清空对话（重新开一轮会话时用）。 */
void ui_voice_chat_clear(void);

/** 当前对话有几轮（UI 层自检用）。 */
int ui_voice_chat_turns(void);

/* ---------- 页面构建与滚动 ---------- */
/** 建语音问答页的内容（由 ui_pages.cpp 的建页流程调用）。 */
void ui_voice_chat_build(lv_obj_t *content);

/** 页面进/出时刷新（进页要重画，出去要复位滚动位置）。 */
void ui_voice_chat_enter(void);

/**
 * 上下滚动对话记录。delta = -1 上滚，+1 下滚。
 * 返回 true = 确实滚动了。
 */
bool ui_voice_chat_scroll(int delta);

/**
 * 语音状态行（正在思考 / 正在播报…）。
 * 状态是**这一页自己的**（不是解题步骤页那个）。
 */
void ui_voice_chat_set_status(const char *text);

#ifdef __cplusplus
}
#endif

#endif /* UI_VOICE_CHAT_H */
