#!/usr/bin/env bash
# 主机侧 Arduino 层语法检查 —— 不装 PlatformIO、不做固件编译
#
# 为什么需要它：固件编译只发生在 GitHub Actions（硬线），而 Actions 一轮只暴露**一个**
# 编译错误，反复试错既慢又费额度。本机用 host gcc + stub 头把 Arduino 层（net_api.cpp）
# 的语法/类型/格式串问题一次抓出来 —— 签名字段抄自 arduino-esp32 2.0.17 真实头文件。
#
# 范围：只做 `-fsyntax-only` 的**语法与警告**检查，不链接、不产出固件。
# 真正的固件构建仍以 GitHub Actions 的 PlatformIO 为准。
#
# 用法：bash test/host_check_arduino.sh
set -euo pipefail

cd "$(dirname "$0")/.."

SRC="src/net/net_api.cpp"
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT

echo "=== Arduino 层主机侧语法检查（stub 头，非固件编译）==="
g++ -fsyntax-only \
    -Wall -Wextra -Werror \
    -Wformat=2 -Wformat-truncation=2 \
    -I test/host_stubs -I include -I src \
    "$SRC"

echo "OK: $SRC 通过主机侧语法检查"

# UI 数据层是纯 C（不依赖 Arduino.h），一并做主机侧语法检查。
echo "=== UI 数据层主机侧语法检查 ==="
gcc -fsyntax-only \
    -Wall -Wextra -Werror \
    -I test/host_stubs -I include -I src \
    src/ui/ui_data.c

echo "OK: src/ui/ui_data.c 通过主机侧语法检查"

# OTA 设备侧（ota_client_esp.cpp）—— 依赖 Arduino / WiFi / Preferences / ESP-IDF，
# 全部走 host_stubs。stub 头里的签名逐条抄自真实头文件，
# 所以这一步能在本机把「类型不匹配 / 格式串 / 签名写错」一次抓出来。
echo "=== OTA 设备侧主机侧语法检查（stub 头，非固件编译）==="
g++ -fsyntax-only \
    -Wall -Wextra -Werror \
    -Wformat=2 \
    -I test/host_stubs -I include -I src \
    src/net/ota_client_esp.cpp

echo "OK: src/net/ota_client_esp.cpp 通过主机侧语法检查"

# 语音录音生产者（voice_capture.cpp）—— 依赖 Arduino / FreeRTOS / esp_heap_caps，
# 全部走 host_stubs。录音的纯逻辑（字节数 / 时长下限 / 音量分档）另有单测。
echo "=== 语音录音模块主机侧语法检查（stub 头，非固件编译）==="
g++ -fsyntax-only \
    -Wall -Wextra -Werror \
    -Wformat=2 \
    -I test/host_stubs -I include -I src \
    src/voice_capture.cpp

echo "OK: src/voice_capture.cpp 通过主机侧语法检查"

# 电源管理（hal_power.cpp）—— 关机锁（s_shutdown_locked）是「确认关机后屏幕只许灭不许亮」
# 的硬约束，必须能在主机侧编译，不能只靠真机手点。
echo "=== 电源管理模块主机侧语法检查（stub 头，非固件编译）==="
g++ -fsyntax-only \
    -Wall -Wextra -Werror \
    -Wformat=2 \
    -I test/host_stubs -I include -I src \
    src/hal/hal_power.cpp

echo "OK: src/hal/hal_power.cpp 通过主机侧语法检查"

# 音频 HAL（hal_audio.cpp）—— I2S 半双工 + WAV 播报。
# 播报结束前后与断电/重启相关，必须能在主机侧编译。
echo "=== 音频模块主机侧语法检查（stub 头，非固件编译）==="
g++ -fsyntax-only \
    -Wall -Wextra -Werror \
    -Wformat=2 \
    -I test/host_stubs -I include -I src \
    src/hal/hal_audio.cpp

echo "OK: src/hal/hal_audio.cpp 通过主机侧语法检查"

# 语音录音纯逻辑单测（主机侧可跑）
echo "=== 语音录音纯逻辑单测 ==="
gcc -Wall -Wextra -Werror -I include -I src \
    test/test_voice_capture.c \
    -o /tmp/test_voice_capture
/tmp/test_voice_capture
