# WASM 目标 —— 浏览器内直接跑固件 UI 本体（Step 3 终态）

## 它是什么

把**同一份**固件 UI 编成 WASM，浏览器里直接渲染。
与 `test/host_render/` 的 host 渲染器相比：

| | host 渲染器（Step 2） | WASM（Step 3，终态） |
|---|---|---|
| 编译目标 | native（gcc/g++） | wasm32（emcc） |
| 帧怎么到浏览器 | 浏览器 → 服务端 → host 进程 → pipe → 浏览器 | 浏览器直接读 WASM 堆里的帧缓冲 |
| 手势怎么进固件 | 浏览器 → 服务端 → host 进程 → `ui_router_handle_gesture()` | 浏览器 → WASM → `ui_router_handle_gesture()` |
| 服务端是否参与 | 参与（中转帧） | **不参与** |
| 固件 UI 源码 | 同一份 `src/ui/*.cpp` | 同一份 `src/ui/*.cpp` |
| LVGL | 8.3.11（`release/v8.3`） | 8.3.11（同一份源码） |
| `include/lv_conf.h` | 同一份 | 同一份 |

**固件 UI 的绘制逻辑一行都没改。** 换的只是「帧怎么搬」和「用什么编」。

## 接缝在哪

和 host 侧**完全同一个接缝**：

```
src/ui/ui_display_port.cpp
   ui_flush_cb → hal_display_blit_rgb565(x, y, w, h, rgb565)
                     ↓
   test/wasm_render/wasm_main.cpp → 内存帧缓冲 s_fb（RGB565 小端）
                     ↓
   JS: Module.HEAPU8.subarray(ptr, ptr+len) → 解码 → canvas.putImageData
```

字节序与 host 渲染器逐字节相同（`LV_COLOR_16_SWAP 1`）：
`byte0 = RRRRR GGG(高3位)`、`byte1 = GGG(低3位) BBBBB`。
浏览器侧解码函数与 `server/web/index.html` 的 `toImageData()` 逐字同口径。

## 工具链

```bash
# emscripten（本机装法：apt 有 3.1.69 包，nodejs 依赖冲突时用 dpkg -x 解到独立前缀）
export EM_CONFIG=/opt/emsdk/usr/share/emscripten/.emscripten
export PATH=/opt/emsdk/usr/bin:$PATH

# 编译（LVGL 源码目录沿用 host 侧的 LVGL_DIR）
bash firmware/test/wasm_render/build.sh
```

产物：`firmware/test/wasm_render/dist/abbotsim.{js,wasm}`。

## 验收

```bash
# 起个静态服务
cd firmware/test/wasm_render/dist && python3 -m http.server 8899 --bind 127.0.0.1

# 浏览器里跑（真实 Chromium + CDP）
env -u NODE_USE_ENV_PROXY -u http_proxy -u https_proxy -u HTTP_PROXY -u HTTPS_PROXY \
  WASM_BASE=http://127.0.0.1:8899/index.html node abbot/tools/verify_wasm_browser.js
```

判据：WASM runtime 就绪 / 画面有真实像素 / 画布 320×480（1× 不缩放） /
**方向键改变画面**（证明手势进了固件 `ui_router_handle_gesture()`）。
截图落在 `/tmp/wasm-browser-shots/`，供人眼审阅。

## 注意

- **手势之后必须重绘**：`abbotsim_gesture()` 里除了调 `ui_router_handle_gesture()`，
  还要 `ui_router_tick()` + `lv_timer_handler()` ×6 + `lv_refr_now(NULL)`，
  与 host serve 循环同一处理。少了这段，手势改了固件内部状态但帧缓冲还是旧的 → 画面看起来没动。
- LVGL 的 `delay()` 在 WASM 里是空实现（真阻塞会拖死浏览器事件循环）。
- 数据（天气/网络/WiFi）仍是 mock —— 见 `PLAN-sim-echo-architecture.md` 的 Step 1 收敛清单。
