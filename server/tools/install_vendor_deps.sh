#!/usr/bin/env bash
#
# install_vendor_deps.sh —— 把「电子书清洗」需要的解析库装进 vendor/。
#
# 为什么需要它：
#   服务端跑在 vendor/ 目录（PYTHONPATH 指向它），而 vendor/ **不在仓库里**。
#   换机器 / 重建容器后，PDF 与 DOCX 清洗会直接报「缺少 pypdf 依赖」。
#   pypi 在本机不通，所以走 Debian 官方包：apt-get download（不需要 root）
#   + dpkg-deb -x 解到 vendor/。
#
# 用法：
#   bash server/tools/install_vendor_deps.sh
#
# 装了什么：
#   pypdf  —— PDF 文字层提取（.pdf）
#   DOCX 不用装任何东西 —— 2026-12-10 起走**纯标准库**
#           （zipfile + xml.etree，见 book_cleaner._clean_docx）。
#           之前想用 python-docx，它依赖 lxml（C 扩展）+ 系统 libxslt，
#           而 pypi 在本机时通时断、wheel 下载会被中途截断 —— 不赌这条路了。

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
VENDOR="${ABBOT_VENDOR_DIR:-/mnt/openclaw/.openclaw/workspace/vendor}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

echo "vendor 目录：$VENDOR"
mkdir -p "$VENDOR"

install_deb() {
  local pkg="$1" mod="$2"
  echo "—— 安装 $pkg（模块 $mod）"
  ( cd "$WORK" && apt-get download "$pkg" ) >/dev/null
  local deb
  deb="$(ls -1 "$WORK"/${pkg}_*.deb 2>/dev/null | head -1)"
  if [ -z "$deb" ]; then
    echo "   跳过：没拿到 $pkg 的 .deb"
    return 1
  fi
  rm -rf "$WORK/x" && mkdir -p "$WORK/x"
  dpkg-deb -x "$deb" "$WORK/x"
  local site
  site="$(find "$WORK/x" -type d -name dist-packages | head -1)"
  [ -z "$site" ] && site="$(find "$WORK/x" -type d -name site-packages | head -1)"
  if [ -z "$site" ]; then
    echo "   跳过：$pkg 里没找到 python 包目录"
    return 1
  fi
  cp -r "$site/$mod" "$VENDOR/"
  # dist-info 也带上（版本信息）
  for d in "$site"/${mod}-*.dist-info; do
    [ -e "$d" ] && cp -r "$d" "$VENDOR/"
  done
  echo "   已装：$VENDOR/$mod"
}

# PDF 提取：**pdfminer.six 优先**（它保留 PDF 里表示句界的空格，
# pypdf 会把那些空格变成换行 -> 排版碎成渣），pypdf 作为回退。
install_deb python3-pdfminer pdfminer || echo "!! pdfminer.six 没装上 —— PDF 会退回 pypdf（排版较差但能读）"
install_deb python3-pypdf pypdf || echo "!! pypdf 没装上 —— PDF 清洗会报「缺少 pypdf 依赖」"

# DOCX 不需要外部依赖（纯标准库实现），这里什么都不用装。

# 扫描版/图片版 PDF 渲染 —— 老师发的 PDF 常常没有文字层，只能把每页渲染成图
# 再交给视觉模型识别。Debian 没有稳定的 pypdfium2 包，走 pypi 的
# manylinux aarch64 wheel（py3-none，跨版本通用）。
if PYTHONPATH="$VENDOR" python3 -c 'import pypdfium2' 2>/dev/null; then
  echo "—— pypdfium2 已存在，跳过"
else
  python3 -m pip install --no-deps --target "$VENDOR" \
    --index-url https://pypi.org/simple pypdfium2 \
    || echo "!! pypdfium2 没装上 —— 扫描版 PDF 会报「缺少 PDF 渲染依赖」"
fi

echo
echo "验证："
PYTHONPATH="$VENDOR" python3 -c 'import pdfminer; print("  pdfminer", pdfminer.__version__)' 2>/dev/null || true
PYTHONPATH="$VENDOR" python3 -c 'import pypdf; print("  pypdf", pypdf.__version__)'
PYTHONPATH="$VENDOR" python3 -c 'import pypdfium2; print("  pypdfium2 ok")' 2>/dev/null || true
