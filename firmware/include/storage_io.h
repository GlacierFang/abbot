/**
 * storage_io.h —— 存储任务请求/应答契约（TF 卡独占访问的唯一投递口）
 *
 * 契约出处: abbot/doc/02 §4.2（跨核队列规范 —— TF 卡独占访问由 task_storage 单线程串行化）
 *
 * 为什么要单独一个头：
 *   UI 侧读卡层 `src/ui/ui_data.c` 必须是**纯 C**（主机侧可单测），不能包含 Arduino.h；
 *   但它要往存储队列投递请求、等应答，就得看到 `storage_req_t` 与队列句柄。
 *   因此把「存储契约」从 hal_shared.h 里单独拆出来，本头**只依赖 FreeRTOS 与标准 C**。
 *
 * 铁律:
 *   1. 任何模块都**不得**在 UI 任务里直接调 hal_storage_* —— 那会与 task_storage 抢 TF 卡总线。
 *   2. 需要读卡的模块走本契约：投递请求 → 等信号量 → 读应答块 → 释放信号量。
 *   3. 应答数据放在**调用方持有的缓冲**里（storage_io_t 由调用方分配），
 *      队列只复制请求本身，存储任务把结果写进调用方的缓冲。
 */
#ifndef ABBOT_STORAGE_IO_H
#define ABBOT_STORAGE_IO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>

#ifdef __cplusplus
extern "C" {
#endif

/* TF 卡路径上限（含结尾 NUL） */
#define STORAGE_PATH_MAX 72

/* 存储操作码 */
typedef enum {
    STORAGE_OP_WRITE_TEXT = 1,  /* 原子写文本（旧路径，text+len，无应答） */
    STORAGE_OP_DELETE = 2,      /* 删除文件（旧路径，无应答） */
    STORAGE_OP_READ_TEXT = 3,   /* 读文本到 text（旧路径，无应答） */
    STORAGE_OP_WRITE_ASSET = 4, /* 写资产文件（net 任务用，走 asset 作业） */
    /* ---- 以下为 UI 数据读取层的带应答操作 ---- */
    STORAGE_OP_READ_TEXT_IO = 5,  /* 读文本到 io->buf（最多 buf_cap-1 字节，补 NUL） */
    STORAGE_OP_READ_RANGE = 6,    /* 读区间到 io->buf（offset/len） */
    STORAGE_OP_LIST_FILES = 7,    /* 列目录到 io->list_buf（每行一个名字，'\n' 分隔） */
    STORAGE_OP_GET_SIZE = 8,      /* 取文件大小 -> io->out_size */
    STORAGE_OP_WRITE_TEXT_IO = 9, /* 原子写文本（text+len）-> io->result */
    STORAGE_OP_DIR_USAGE = 10,    /* 目录占用 -> io->dir_bytes */
    STORAGE_OP_IS_MOUNTED = 11,  /* 是否挂载 -> io->mounted */
    STORAGE_OP_DELETE_DIR = 12,  /* 递归删目录 -> io->result（删学科包目录用） */
    /* ---- 存储卡管理（2026-12-11）：设置页「存储卡」二级页用 ---- */
    STORAGE_OP_FORMAT_CARD = 13, /* 整卡格式化 -> io->result（卸载+带 format 重挂） */
    STORAGE_OP_CLEAR_CONTENT = 14, /* 清空内容（保留 /config）-> io->result */
    STORAGE_OP_GET_SPACE = 15    /* 卡空间 -> io->total_bytes / io->used_bytes */
    , STORAGE_OP_FACTORY_RESET = 16 /* 恢复出厂（清内容 + 重置档案）-> io->result */
    , STORAGE_OP_APPEND_CHUNK = 17  /* 大文件流式落盘：offset=0 重建，否则追加；数据在 io->buf，长度 req.len */

} storage_op_t;

/**
 * 资产写入作业 —— net 任务把下载好的大文件交给存储任务落盘。
 *
 * 为什么绕这一圈：TF 卡由 `task_storage` 独占串行化访问（doc/02 §4.2），
 * net 任务直接写卡会与存储任务抢总线。
 */
typedef struct {
    uint8_t *data;         /* 数据缓冲（所有权随作业转移，写完由存储任务释放） */
    uint32_t len;
    int32_t result;        /* HAL_OK 或错误码 */
    SemaphoreHandle_t done; /* 存储任务写完后 give，net 任务 take */
    /* 调用方**放弃等待**后置位（超时路径）。存储任务处理到这条作业时若看到
     * abandoned=true，就**不要**再碰 data/result/done —— 调用方可能已经释放了
     * 它们（往已删除的信号量 give = FreeRTOS 断言）。 */
    volatile bool abandoned;
} storage_asset_job_t;

/**
 * 应答块 —— **由调用方分配**（栈上或静态），存储任务把结果写在这里。
 * 队列只复制请求本身，因此结果必须落在调用方的内存里。
 */
typedef struct {
    /* 读缓冲（调用方提供，容量 buf_cap） */
    uint8_t *buf;
    uint32_t buf_cap;
    uint32_t out_len;   /* 实际写入字节数 */
    /* 列目录结果（调用方提供，容量 list_cap；每行一个文件名，'\n' 分隔） */
    char *list_buf;
    uint32_t list_cap;
    uint32_t list_count;
    /* 其它标量结果 */
    uint32_t out_size;  /* 文件大小 */
    uint64_t dir_bytes; /* 目录占用 */
    uint64_t total_bytes; /* 卡总容量（STORAGE_OP_GET_SPACE） */
    uint64_t used_bytes;  /* 卡已用容量（STORAGE_OP_GET_SPACE） */
    int32_t result;     /* HAL_OK(0) 或错误码 */
    uint8_t mounted;    /* TF 卡是否挂载 */
} storage_io_t;

/** 存储请求 —— 投递给 `hal_storage_req_queue()`。 */
typedef struct {
    uint8_t op;               /* storage_op_t */
    char path[STORAGE_PATH_MAX];
    uint32_t offset;          /* 读区间起点 */
    uint32_t len;             /* 写文本长度 / 读区间长度 */
    char text[1024];          /* 写文本正文（op=1/9） */
    storage_asset_job_t *asset; /* op=4 的资产作业 */
    storage_io_t *io;         /* op>=5 的应答块（调用方持有） */
    SemaphoreHandle_t reply;  /* 应答信号量（op>=5 时非空） */
    /* ── 应答缓冲的生命周期护栏（2026-12-12 自查 H2）─────────────────
     *
     * 问题：调用方把**栈上**的 storage_io_t 放进队列；等不到回执就超时返回，
     *       栈帧没了，但**请求还在队列里** —— 存储任务稍后照样往 req.io 写，
     *       写进已失效的内存（UI 核栈被踩 → 随机崩溃）。
     *
     * 契约：
     *   - 调用方：发请求前把当前代号写进 req.gen，并给出 req.gen_ptr（指向它的
     *     代号变量）；超时放弃时把代号**递增**（作废这次请求）。
     *   - 存储任务：回写前比对 req.gen == *req.gen_ptr，不一致 → **不回写**；
     *     回写期间把 *req.writing 置 true，写完置 false（调用方超时后会等它
     *     变 false，确保「写」发生在它的栈帧还有效时）。
     */
    uint32_t gen;                /* 本次请求的代号 */
    volatile uint32_t *gen_ptr;  /* 调用方的当前代号（空 = 不做代号校验） */
    volatile bool *writing;       /* 调用方的「正在回写」标志（空） */
} storage_req_t;

/**
 * 存储请求队列（TF 卡访问的唯一投递口）。
 * 队列里只放 `storage_req_t`。
 */
QueueHandle_t hal_storage_req_queue(void);

/**
 * **投递一条不等待应答的存储请求**（长耗时操作用）。
 *
 * 格式化 / 清空整卡要卡住 TF 卡几十秒到几分钟，而 UI 数据层的请求超时
 * 只有 1500ms —— 同步等必然超时。所以这类操作用这个口投递：
 *   - 不建信号量、不等待（req.reply = NULL）
 *   - 存储任务执行完把结果写进 **ui_storage_state**（跨核 volatile 状态）
 *   - UI 轮询 ui_storage_state_get() 显示进度与结果
 *
 * 返回 true = 已投递；false = 队列满或参数非法。
 */
bool hal_storage_post_async(uint8_t op);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_STORAGE_IO_H */
