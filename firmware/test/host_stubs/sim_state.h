/**
 * sim_state.h —— **模拟设备的自身状态**（host / WASM 侧）
 *
 * 真机上「模拟屏顶栏的 WiFi 格」来自设备自己的无线电：
 *   ESP32 驱动 → `net_api.cpp` 的 `g_wifi_state` → `net_poll_device_status()`
 *   → 状态快照 → `wifi_model_format_chip()` → 顶栏文案。
 *
 * host / WASM 没有那台无线电，`net_api.cpp` 整个被桩替代
 * （WASM 构建只编 `src/net/net_req.c` + `src/net/wifi_model.c`），
 * 所以「设备自身状态」这件事由本文件承担：
 *
 *   - `sim_state_set_wifi()`  —— 宿主（浏览器）写入：模拟屏到服务端这段链路通不通、SSID 叫什么
 *   - `sim_state_get_wifi()`  —— 桩的 `net_get_device_status()` 读它，填出与真机同形状的快照
 *
 * ⚠️ 这里**只描述设备自身的状态**，不描述网络应答：
 *    网络应答（天气等）走浏览器 → `abbotsim_inject_reply()` → 固件 `ui_router_handle_net_reply()`，
 *    与本文件无关，两者不要混。
 *
 * 固件侧 `src/` 一行不用改：文案仍由 `wifi_model_format_chip()` 生成。
 */
#ifndef ABBOT_STUB_SIM_STATE_H
#define ABBOT_STUB_SIM_STATE_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 设置模拟设备的 WiFi 状态。
 *
 * @param connected  非 0 = 已连接（顶栏显示「WiFi <SSID>」），0 = 未连接（「WiFi 未连接」）
 * @param ssid       已连接时的 SSID；空串则显示「WiFi 已连接」（固件自带这条分支）
 */
void sim_state_set_wifi(int connected, const char *ssid);

/** 取当前模拟 WiFi 状态。connected 非 0 时 ssid 返回内部缓冲（不要改它）。 */
int sim_state_get_wifi(char *out_ssid, int out_cap);

/** 模拟设备的电量百分比（-1 = 读不到）。默认 80，与 `hal_power_read_battery()` 桩一致。 */
int sim_state_battery_soc(void);

#ifdef __cplusplus
}
#endif

#endif /* ABBOT_STUB_SIM_STATE_H */
