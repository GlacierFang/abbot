/**
 * host_clock.h —— 模拟屏的**可控时钟**
 *
 * 为什么需要：
 *   固件 UI 里的日期、课表、宵禁、番茄钟都走 time(NULL) + localtime_r。
 *   真机上这个时间来自 NTP 校时（UTC+8）。host 上默认吃系统时钟，
 *   于是同一份固件在真机和 host 上会画出**不同的像素**（差一天、差一分钟）。
 *   "像素级一致"就无从谈起。
 *
 * 做法：
 *   host_stubs.cpp 覆盖 libc 的 time()，读这里的固定时刻；
 *   未设定时**照常走系统时间**（行为与改动前完全一致）。
 *
 * 时区：host 进程用系统 TZ（Asia/Shanghai = UTC+8），
 *   与真机 configTime(8*3600) 的语义一致 —— 都是 UTC epoch + 本地 UTC+8 显示。
 */
#ifndef ABBOT_HOST_CLOCK_H
#define ABBOT_HOST_CLOCK_H

#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 钉死时刻。epoch <= 0 表示"回到系统实时钟"。 */
void host_clock_set_fixed(int64_t epoch);

/** 当前模拟时刻（epoch 秒）。未钉死时返回系统时间。 */
int64_t host_clock_now(void);

/** 是否处于钉死状态。 */
int host_clock_is_fixed(void);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_HOST_CLOCK_H */
