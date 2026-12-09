/*
 * wifi_sim.h —— host 侧 **Wi-Fi 配网仿真**（F3-3 走查用）
 *
 * 为什么需要它：
 *   真机上「扫描 → 选网 → 输密码 → 连接 → 成功/失败」由 ESP32 驱动 + 网络任务完成，
 *   host 上没有那台无线电。而 host_stubs.cpp 里的 net_wifi_* 桩原本是**空实现**
 *   （扫描恒 0 个热点、连接结果序号恒为 0）—— 于是配网流程在 host 上**根本走不动**：
 *   列表永远是空的、连接永远不出结果，「全流程走通」无从验证。
 *
 * 这里补上**可注入**的仿真：宿主灌入热点列表、设定连接成功/失败，
 * 固件的 UI 代码（ui_pages / ui_router）**一行不改**地跑完整条链路。
 *
 * 与 sim_state.h 的分工：
 *   - sim_state.h  = 「设备自身状态」（顶栏那格 Wi-Fi 指示）
 *   - wifi_sim.h   = 「配网过程」（扫描结果 / 连接结果）
 * 两者都只存在于 host / WASM 侧，真机上对应的是 ESP32 驱动 + net_api.cpp。
 */
#ifndef ABBOT_HOST_WIFI_SIM_H
#define ABBOT_HOST_WIFI_SIM_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 注入一批扫描到的热点。
 *
 * @param csv  形如 "Home_WiFi:-45:1;Guest:-72:0"
 *             每项 = SSID : RSSI(dBm，负数) : 是否加密(1/0)，分号分隔。
 *             传 NULL 或空串 = 清空热点（回到「一个都没扫到」）。
 *
 * 注入后**立刻**算作扫描已完成：缓存就绪 + 序号递增，
 * 于是 UI 的下一次心跳就能把列表取出来（与真机「扫完了推过来」同形）。
 */
void wifi_sim_set_aps(const char *csv);

/**
 * 设定**下一次**连接的结果。
 *
 * @param ok  1 = 连上（成功），0 = 没连上（失败：密码错 / 超时）。
 *
 * 连接请求提交后，结果**延后几个 tick** 才出（模拟真机的网络往返），
 * 中间那几帧 UI 显示「正在连接，请稍候…」—— 这段时序正是走查要看的。
 */
void wifi_sim_set_connect_result(int ok);

/**
 * 推进一格仿真时间（host 每条命令后调一次）。
 *
 * 作用：把「已提交但还没出结果」的连接往前推一格。
 * 结果出来时：连接结果序号 +1，并把成功连上的 SSID 记成「已保存」
 * （与真机「连上才写 NVS」同形，列表里会标「已存」）。
 */
void wifi_sim_tick(void);

/** 复位全部仿真状态（重新开始一次配网）。 */
void wifi_sim_reset(void);

/**
 * 预设「已经配好网」的状态（模拟一台已经用过的设备）。
 *
 * 为什么要它：固件的**开机首屏**由 ui_router_init() 决定 ——
 * NVS 里有已保存的 Wi-Fi（或已登记）→ 直接进首页；
 * 都没有 → 进首次引导页（配网流程）。
 * host 侧不设置这个状态时，模拟设备永远是「裸机」，
 * 面板就只能停在首次引导页，功能一个都点不到。
 *
 * @param ssid  传空串 / NULL = 回到「裸机」（未配网、未连接）。
 */
void wifi_sim_set_saved_ssid(const char *ssid);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_HOST_WIFI_SIM_H */
