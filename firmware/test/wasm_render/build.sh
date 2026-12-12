#!/usr/bin/env bash
#
# WASM 目标构建 —— 浏览器内直接跑固件 UI 本体（Step 3 终态）
#
# 产物：test/wasm_render/dist/abbotsim.{js,wasm}
#
# 关键性质：**编译的就是同一份固件 UI**
#   - LVGL 8.3.11（release/v8.3，与 host 目标同一份源码）
#   - firmware/src/ui/*.cpp 与 src/net/*.c（与 host 目标同一份源码）
#   - include/lv_conf.h（与 host 目标同一份配置，只由 lvconf/ 包装层改日志/断言）
#
# 与 test/host_render/build.sh 的差别只有三处:
#   1. 编译器 gcc/g++ → emcc（wasm32）
#   2. 输出 ELF 可执行文件 → .js + .wasm（浏览器可加载）
#   3. 帧出口 pipe → WASM 内存（JS 直接读，浏览器不再往返服务端）
#
# 依赖：emscripten（emcc）。LVGL 源码目录沿用 host 侧的 LVGL_DIR。
#
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

# 与 host 侧同一份 LVGL（CI 钉的 commit fbb73d4b…，路径 + 校验一致）。
# 两个目标必须用**同一份**源码，否则 host 与 wasm 的像素会分家。
# LVGL 源码目录解析 —— **按顺序找，找不到就报错**，不再写死单机绝对路径。
#   写死 /mnt/openclaw/... 时，CI runner 上根本没有这个目录 →
#   「固件 UI · host 目标编译门禁」在 runner 上直接红（本地却是绿的）。
#   门禁绑在「这台机器长什么样」上，就等于没有门禁。
LVGL_COMMIT=fbb73d4b3ffe086a7218bd1a8e51f9e7a260c4b9
if [ -z "${LVGL_DIR:-}" ]; then
    for cand in "/mnt/openclaw/deps/lvgl/lvgl-$LVGL_COMMIT" /tmp/lvgl83; do
        if [ -f "$cand/lvgl.h" ]; then LVGL_DIR="$cand"; break; fi
    done
    LVGL_DIR="${LVGL_DIR:-/mnt/openclaw/deps/lvgl/lvgl-$LVGL_COMMIT}"
fi
OUT="$ROOT/test/wasm_render/dist"
CACHE_DIR="${ABBOT_WASM_CACHE_DIR:-/tmp/abbot_wasm_cache}"

if [ ! -f "$LVGL_DIR/lvgl.h" ]; then
    echo "缺少 LVGL 源码: $LVGL_DIR" >&2
    echo "获取方式: bash test/host_render/fetch_lvgl.sh（版本锁死 + sha256 校验）" >&2
    exit 2
fi

if ! command -v emcc >/dev/null 2>&1; then
    echo "缺少 emcc（emscripten）。安装: apt-get install emscripten" >&2
    exit 2
fi

mkdir -p "$OUT" "$CACHE_DIR"

CFLAGS_COMMON="-O1 -g -w -DLV_CONF_INCLUDE_SIMPLE -DLV_LVGL_H_INCLUDE_SIMPLE"
# lvconf 目录放在最前 → LVGL 的 `#include "lv_conf.h"` 命中 host 包装层，
# 包装层再 include 固件的 include/lv_conf.h。
INCLUDES="-I$ROOT/test/host_render/lvconf -I$ROOT/include -I$ROOT/src -I$ROOT/test/host_stubs -I$ROOT/test/host_render/stubs -I$LVGL_DIR"

# emcc 链接参数：
#   --no-entry          没有 main()，全靠导出函数
#   -s EXPORTED_FUNCTIONS  导出给 JS 调用的函数
#   -s EXPORTED_RUNTIME_METHODS  让 JS 能读 WASM 堆（HEAPU8）
#   -s ALLOW_MEMORY_GROWTH  帧缓冲 300KB + LVGL 堆，允许增长
#   -s INITIAL_MEMORY    起步 32MB，避免每次刷新都 grow
EMCC_LINK=(
    --no-entry
    -s EXPORTED_FUNCTIONS=['_abbotsim_init','_abbotsim_tick','_abbotsim_gesture','_abbotsim_inject_reply','_abbotsim_set_wifi','_abbotsim_frame','_abbotsim_frame_len','_abbotsim_page','_abbotsim_pixels','_malloc','_free']
    -s EXPORTED_RUNTIME_METHODS=['HEAPU8','HEAPU16','HEAP32']
    -s ALLOW_MEMORY_GROWTH=1
    -s INITIAL_MEMORY=33554432
    -s ENVIRONMENT=web
    -s MODULARIZE=0
    -s EXPORT_NAME=Abbotsim
)

echo "=== 1/4 编译 LVGL 8.3.11（wasm32 目标）==="
mapfile -t LVGL_SRC < <(find "$LVGL_DIR/src" -name '*.c' | sort)
echo "LVGL 源文件 ${#LVGL_SRC[@]} 个（缓存目录 $CACHE_DIR）"

# 编译参数变化 → 清空 LVGL 对象缓存（否则旧配置的 .o 会被误用）
STAMP="$CACHE_DIR/.flags"
CUR_FLAGS="$CFLAGS_COMMON|$INCLUDES"
if [ ! -f "$STAMP" ] || [ "$(cat "$STAMP")" != "$CUR_FLAGS" ]; then
    echo "编译参数变化 → 清空 LVGL 对象缓存"
    rm -f "$CACHE_DIR"/lvgl_*.o
    printf '%s' "$CUR_FLAGS" > "$STAMP"
fi

LVGL_OBJS=()
for f in "${LVGL_SRC[@]}"; do
    o="$CACHE_DIR/lvgl_$(basename "$f" .c).o"
    if [ ! -f "$o" ] || [ "$f" -nt "$o" ]; then
        emcc -c $CFLAGS_COMMON $INCLUDES "$f" -o "$o"
    fi
    LVGL_OBJS+=("$o")
done

echo "=== 2/4 编译固件 UI 源码（同一份 src/ui/*.cpp）==="
UI_SRCS=(
    src/ui/ui_pages.cpp
    src/ui/ui_router.cpp
    src/ui/ui_voice_chat.cpp
    src/ui/ui_display_port.cpp
    src/ui/ui_data.c
    src/ui/card_progress.c
    src/ui/pomo_state.c
    src/ui/keypad_editor.c
    src/ui/voice_buf.c
    src/ui/ui_storage_space.c
    src/ui/ui_book_guard.c
    src/ui/ui_markdown.c
    src/ui/ui_shutdown.cpp
    src/ui/ui_shutdown_state.c
    src/ui/ui_storage_state.c
    src/ui/ui_weather.c
    src/ui/ui_ota_page.cpp
    src/ui/ui_boot_screen.cpp
    src/ui/ui_error.cpp
    src/ui/unibg.c
    src/ui/home_icons.c
    src/ui/wifi_bg.c
    src/ui/boot_image.c
    src/ui/fonts/ui_font_cn_12.c
    src/ui/fonts/ui_font_cn_16.c
    src/ui/fonts/ui_font_cn_20.c
    # 阅读字库（F7-3）—— 与 host 目标同源，缺了就编不出书里的字
    src/ui/fonts/ui_font_read_12.c
    # 城市名补充字库（F9-3）
    src/ui/fonts/ui_font_city_12.c
    src/ui/fonts/ui_font_city_16.c
    src/net/net_req.c
    src/net/wifi_model.c
    # 固件内置城市库（F9-3）
    src/data/city_db.c
    src/data/city_db_data.c
)

OBJS=()
for f in "${UI_SRCS[@]}"; do
    o="$CACHE_DIR/ui_$(basename "$f" | tr '.' '_').o"
    if [ ! -f "$o" ] || [ "$f" -nt "$o" ]; then
        # .c 必须用 C 编译（当 C++ 编会 name mangling，与 extern "C" 头对不上）
        case "$f" in
            *.c)  emcc -c $CFLAGS_COMMON $INCLUDES "$f" -o "$o" ;;
            *.cpp) emcc -c -std=c++17 $CFLAGS_COMMON $INCLUDES "$f" -o "$o" ;;
        esac
    fi
    OBJS+=("$o")
done

echo "=== 3/4 编译 WASM 入口 + host 桩 ===="
emcc -c -std=c++17 $CFLAGS_COMMON $INCLUDES test/host_render/host_stubs.cpp -o "$CACHE_DIR/host_stubs.o"
emcc -c -std=c++17 $CFLAGS_COMMON $INCLUDES test/wasm_render/wasm_main.cpp -o "$CACHE_DIR/wasm_main.o"

echo "=== 4/4 链接 ==="
emcc "${LVGL_OBJS[@]}" "${OBJS[@]}" \
    "$CACHE_DIR/host_stubs.o" "$CACHE_DIR/wasm_main.o" \
    "${EMCC_LINK[@]}" \
    -o "$OUT/abbotsim.js"

ls -la "$OUT/"
echo "wasm 构建完成: $OUT/abbotsim.js"
