#!/usr/bin/env bash
# fetch_lvgl.sh —— 为 abbot 固件提供**版本锁死**的 LVGL 源码
#
# 唯一真相源：commit fbb73d4b3ffe086a7218bd1a8e51f9e7a260c4b9
#   —— 与 .github/workflows/build.yml 里 CI 钉的 commit **完全一致**。
#
# 为什么必须是这个 commit，而不是 v8.3.11 tag：
#   v8.3.11 tag 与该 commit 相差 28 个提交、src/ 下 157 个文件不同，
#   其中 lv_draw_sw_blend.c / lv_draw_sw_letter.c / lv_refr.c / lv_theme_default.c
#   直接决定像素。拿 tag 编出来的画面 != CI 编出来的画面。
#   （现在**固件也钉这个 commit**：platformio.ini 的 lib_deps 改成
#     https://github.com/lvgl/lvgl.git#fbb73d4b... —— 三端同一份源码，
#     「面板 = 固件」才成立。tag 与 commit 混用会让两张画面必然不同。）
#
# 为什么不用 git clone：
#   这台机到 github.com 的 git smart-HTTP 会卡死，codeload tarball 反而稳。
#   tarball + sha256 校验 -> 拿到的源码是确定的，不取决于网络与 git 状态。
#
# 用法：
#   bash fetch_lvgl.sh            # 确保就位（缺失则下载并校验）
#   bash fetch_lvgl.sh --check    # 只校验，不下载
#
# 环境变量：
#   LVGL_ROOT    解包根目录（默认 /mnt/openclaw/deps/lvgl）
#   LVGL_CACHE   tarball 缓存目录（默认 /mnt/openclaw/deps）
set -euo pipefail

LVGL_COMMIT="fbb73d4b3ffe086a7218bd1a8e51f9e7a260c4b9"
LVGL_SHA256="96f881e5c542ac299c725745cf7d894b311a7b355b6a03745ac07be14d3ab03b"
LVGL_ROOT="${LVGL_ROOT:-/mnt/openclaw/deps/lvgl}"
LVGL_CACHE="${LVGL_CACHE:-/mnt/openclaw/deps}"

TARBALL="$LVGL_CACHE/lvgl-$LVGL_COMMIT.tar.gz"
URL="https://codeload.github.com/lvgl/lvgl/tar.gz/$LVGL_COMMIT"
DEST="$LVGL_ROOT/lvgl-$LVGL_COMMIT"

mkdir -p "$LVGL_ROOT" "$LVGL_CACHE"

verify() {
  [ -f "$TARBALL" ] || return 1
  echo "$LVGL_SHA256  $TARBALL" | sha256sum -c - >/dev/null 2>&1
}

if [ ! -f "$DEST/lvgl.h" ]; then
  if ! verify; then
    if [ "${1:-}" = "--check" ]; then
      echo "LVGL $LVGL_COMMIT 未就位（缺 $DEST）" >&2; exit 1
    fi
    echo "下载 LVGL $LVGL_COMMIT ..."
    curl -sL --max-time 600 -o "$TARBALL.part" "$URL"
    echo "$LVGL_SHA256  $TARBALL.part" | sha256sum -c - >/dev/null
    mv "$TARBALL.part" "$TARBALL"
    echo "解包 ..."
    rm -rf "$DEST.tmp"
    tar xzf "$TARBALL" -C "$LVGL_ROOT"
    mv "$LVGL_ROOT/lvgl-$LVGL_COMMIT" "$DEST.tmp"
    mv "$DEST.tmp" "$DEST"
  fi
fi

echo "LVGL $LVGL_COMMIT 就位：$DEST"
