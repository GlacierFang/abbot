# host 渲染器 —— 实施记录

> 2026-11-30 实施。目标（PLAN-sim-echo-architecture.md Step 2）：
> 把**固件 UI 本体**在 host 上编译并渲染出帧 —— 证明「同一份代码 ⇒ 同一像素」，
> 并为模拟屏从手写 JS 界面切换到「固件回显」提供迁移期载体。

## 现在它在干什么

管理台「真机画面」面板显示的每一个像素，都由这个可执行文件渲染出来：

```
浏览器 ──GET /admin/api/device-sim/frame──▶ 服务端 ──帧通道(ABBOT_FRAME_FD)──▶ host_render --serve
   ▲                                                                    │
   └──────────── POST /admin/api/device-sim/gesture ◀── 固件 ui_router_handle_gesture()
```

浏览器只做两件事：把帧解码贴到 canvas、把摇杆/键盘手势回传。
**没有任何界面绘制代码在浏览器里**（手写 JS 版界面已于 2026-11-30 退役）。

## 架构要点

- 固件 UI 源码（`src/ui/*.cpp`）**一行不改**，直接编进 host 可执行文件。
- 接缝 = `src/ui/ui_display_port.cpp` 的 `ui_flush_cb` → `hal_display_blit_rgb565()`。
  UI 层本就不碰 SPI，host 侧实现该函数写进内存帧缓冲即可。
- LVGL 8.3.11 用**固件自己的 `include/lv_conf.h`**（`LV_CONF_INCLUDE_SIMPLE`），
  与 PlatformIO 构建同一份配置 ⇒ 颜色深度/字号/布局完全一致。
- 协议解析层 `src/net/net_req.c`（纯 C，无 Arduino 依赖）**真实实现直接编入**，
  不打桩 —— 打桩等于伪造协议，渲染结果会与真机不符。

## 文件

| 文件 | 作用 |
|---|---|
| `test/host_render/build.sh` | 构建 + 渲染 + 转 PNG；LVGL 目标缓存到 `/tmp/abbot_lvgl_cache` |
| `test/host_render/host_render.cpp` | 渲染主流程（建屏口 → 建页面 → 跑帧 → 导帧缓冲）+ `--serve` 模式 |
| `test/host_render/host_stubs.cpp` | 硬件侧桩（HAL / FreeRTOS / net / voice / OTA） |
| `test/host_render/smoke_serve.sh` | 六种手势逐个跑一遍，验证每种都真的改变了固件画面 |
| `test/host_render/lvconf/lv_conf.h` | host 侧 LVGL 配置包装层（包含固件 `include/lv_conf.h`，只额外开日志/断言） |

## 构建

```bash
bash test/host_render/build.sh
```

产物：

| 路径 | 用途 |
|---|---|
| `test/host_render/build/host_render` | host 渲染器可执行文件 —— **服务端要跑的就是它** |
| `/tmp/abbot_host_home.rgb565` | 原始 RGB565 帧 |
| `/tmp/abbot_host_home.png` | 转换后的 PNG（人眼审阅用） |

依赖：

- **LVGL 8.3.11 源码**放在 `/tmp/lvgl83`（可用 `LVGL_DIR=` 覆盖）：
  ```bash
  git clone --depth 1 --branch release/v8.3 git@github.com:lvgl/lvgl.git /tmp/lvgl83
  ```
  CI 里钉死 commit `fbb73d4b3ffe086a7218bd1a8e51f9e7a260c4b9`（不跟分支走）。
- gcc / g++ / python3。
- **不需要任何系统包**（不需要 `libmbedtls-dev`）—— 见下面「事实 8」。

## serve 模式（服务端对接协议）

`host_render --serve` 从 stdin 读命令，每条命令回一整帧。

| 命令 | 作用 |
|---|---|
| `gesture CLICK` | 送进固件 `ui_router_handle_gesture(GESTURE_CLICK)` |
| `gesture UP/DOWN/LEFT/RIGHT` | 四向导航 |
| `gesture LONG` | 长按（退出/返回） |
| `tick` | 只走固件定时器，回当前画面（取帧用） |
| `quit` | 退出 |

**帧一律走 `ABBOT_FRAME_FD` 指定的独立 fd**，不走 stdout —— 固件里的 `Serial.printf`
也写 stdout，混进二进制帧会花屏。stderr 落 `/tmp/abbot_host_render.log` 供诊断。

每帧固定 `320 × 480 × 2 = 307200` 字节，读多少都不会错位。
字节序 = **LVGL `LV_COLOR_16_SWAP 1` 的上屏线序**：
`byte0 = RRRRR GGG(高3位)`、`byte1 = GGG(低3位) BBBBB`。

## 实施中踩到的事实

1. **LVGL 8.3.11 源码获取**：`git clone --depth 1 --branch release/v8.3 git@github.com:lvgl/lvgl.git`（SSH 可达，commit `fbb73d4b`）。
2. **`psramFound()` 缺失** —— 真实 arduino-esp32 里它来自 `cores/esp32/Arduino.h` 间接引入的 `esp32-hal-psram.h`，`test/host_stubs/Arduino.h` 漏了。已补（含 `esp_get_free_heap_size` / `esp_get_minimum_free_heap_size`）。
3. **`.c` 必须用 gcc 编** —— 用 g++ 编会 name mangling，与 `extern "C"` 头对不上，链接报 undefined。
4. **`heap_caps_*` 桩不能放 `extern "C"`** —— `test/host_stubs/esp_heap_caps.h` 没声明 C 链接，放进去会 conflicting declaration。
5. **签名必须逐条对齐固件头文件** —— 已踩到并修正：
   - `net_wifi_request_shutdown` 是 `void` 不是 `bool`
   - `hal_photo_request_submit` 第 4/5 参数是 `(const char *pack_id, const char *card_id)` 不是 `question`
   - `net_wifi_get_cached_scan` 签名 `(struct WifiApInfo *out, int max_count)`
6. **LVGL 8 的断言处理器默认 `while(1);`** —— 任何 malloc 失败都直接死转而不是返回 NULL。
   host 侧通过 `lvconf/lv_host_assert.h` 让断言可诊断地退出，日志打开才能看到真正原因。
7. **`Serial.printf` 污染 stdout** —— serve 模式把 stdout 重定向到 stderr，帧走专用 fd。
8. **`include/ota_client.h` 会拉进 `<mbedtls/sha256.h>`** —— 只为拿摘要上下文的**类型**。
   真实 mbedtls 是系统包，开发机碰巧装了 `libmbedtls-dev` 才能编过；CI runner 没装，
   host 门禁曾报 `fatal error: mbedtls/sha256.h: No such file or directory`。
   这类「本机偶然通过」的依赖，会把门禁的成败变成机器状态的函数 —— 不可接受。
   改法不是补装包，而是**摘掉依赖**：`test/host_render/stubs/mbedtls/sha256.h` 提供**只含类型**的桩
   （host 侧不调用任何 mbedtls 函数，`src/net/ota_client.c` 根本不编入 host）；
   `build.sh` 断言该头解析到**仓内桩**，命中系统包即中止，防止依赖悄悄回流。
   桩放 `test/host_render/stubs/` 而不是 `test/host_stubs/` —— 后者被 `host_check_arduino.sh`
   与真实 mbedtls 单测共用，那些**必须**用真 mbedtls。
   等价性已验证：三个受影响的 TU（`ui_ota_page.cpp` / `host_stubs.cpp` / `host_render.cpp`）
   用桩与用真头的 `.text`、`.rodata` 段**逐字节相同** —— 桩不改变任何行为或像素。
9. **host 渲染器会暴露真实固件行为问题**（手写模拟屏有自己的状态机，永远暴露不出来）。
   发现即记录，改不改由人决定 —— 见工作区仓 `abbot/NOTES-echo-toast-deadlock-2026-11-30.md`。

## 当前状态

- ✅ LVGL 8.3.11 host 编译通过（192 个源文件，带缓存）
- ✅ 固件 UI 21 个源文件 host 编译通过（这本身就是门禁要证明的事）
- ✅ serve 模式六种手势逐个验证：每一种都真的改变了固件画面
- ✅ host 构建**自足**：不依赖任何系统包（含 mbedtls），CI 无需 `apt-get install`
- ✅ 服务端 `HostRenderBridge`（`server/app/host_render_bridge.py`）已接上：
  `GET /admin/api/device-sim/frame` 取帧，`POST /admin/api/device-sim/gesture` 送手势并回新帧
- ⏳ 真实固件 CI 里整份 `lv_conf.h`（`LV_MEM_CUSTOM 1` + PSRAM 路径）的编译与行为仍待验证
- ⚠️ 固件若卡死不响应手势，只能重启 abbot 服务恢复回显

## 门禁价值（已兑现）

`build.sh` 的第 2 步会编译 `src/ui/*.cpp`。只要有人往 UI 里塞只能跑在 ESP32 上的代码
（直接调 Arduino / esp_heap_caps / 直接读 PSRAM），这一步立刻红。
这就是「回显永远可构建」这条架构不变式的守门人。

已接入 `GlacierFang/abbot` 的 CI（job `host-ui-compile`，workflow 在仓库根的 `.github/workflows/firmware-build.yml`）：
编译通过 = 门禁过；截图作为 artifact 给人眼看，**不做像素 diff 门禁**
（基线 PNG 会变成第四个真相源，且加页面就天天红）。
