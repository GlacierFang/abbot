#!/usr/bin/env bash
# 本地跑「网络层纯 C 单测」，与 CI 的对应步骤对齐。
#
# 为什么要有这个脚本：CI 会编译 test_net_dispatch.c（里面 net_* 桩实现的签名
# 必须与 include/net_api.h 一致）。本地六道门禁不编这个文件，于是签名漂移只能
# 在 CI 上暴露（2026-12-16：net_study_solve 桩还带着已退役的 pcm 参数 → CI 红）。
# 改任何 net_* 公共签名后，先跑这个再推。
set -euo pipefail
cd "$(dirname "$0")/.."

FLAGS="-Wall -Wextra -Werror -I include -I src"
LIBS="-lmbedtls -lmbedcrypto"

run() { echo "--- $1 ---"; shift; "$@" | tail -1; }

gcc $FLAGS test/test_net_client.c src/net/net_client.c -o /tmp/test_net_client $LIBS
run test_net_client /tmp/test_net_client

gcc $FLAGS test/test_net_req.c src/net/net_req.c src/net/net_client.c -o /tmp/test_net_req $LIBS
run test_net_req /tmp/test_net_req

gcc $FLAGS test/test_net_dispatch.c src/net/net_dispatch.c -o /tmp/test_net_dispatch
run test_net_dispatch /tmp/test_net_dispatch
