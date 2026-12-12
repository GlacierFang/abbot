#!/usr/bin/env python3
"""
test_bridge_fd.py —— host 渲染器桥接的**文件描述符泄漏**回归测试（2026-12-12 自查 M13）

问题：HostRenderBridge._spawn() 每次都 open() 一个日志句柄给子进程当 stderr，
却**从不关闭**（成功分支没关，_kill() 也不管）→ 渲染器每重启一次泄漏一个 fd。
几十次之后 open() 抛 Too many open files，管理台的固件回显接口全部 500。

本测试：连续 spawn/kill 若干轮，断言**打开的 fd 数不增长**。

跑法：python3 tests/test_bridge_fd.py
"""

import os
import sys
from pathlib import Path

SERVER_DIR = Path(__file__).resolve().parents[1]   # server/
REPO = Path(__file__).resolve().parents[2]          # 仓库根
sys.path.insert(0, str(SERVER_DIR))

from app.host_render_bridge import HostRenderBridge  # noqa: E402

BIN = REPO / "firmware" / "test" / "host_render" / "build" / "host_render"
ROUNDS = 6

g_checks = 0
g_fail = 0


def check(cond, msg):
    global g_checks, g_fail
    g_checks += 1
    if not cond:
        g_fail += 1
        print("FAIL %s" % msg)


def fd_count():
    return len(os.listdir("/proc/self/fd"))


def main():
    if not BIN.is_file():
        print("SKIP: host 渲染器未构建（%s）—— 先跑 firmware/test/host_render/build.sh" % BIN)
        return 0

    log = Path("/tmp/abbot_host_render_fdtest.log")
    bridge = HostRenderBridge(BIN, log_path=log)

    # 先来一轮「热身」（第一次 spawn 会创建若干 fd，比如管道）
    bridge._spawn()
    bridge._kill()
    base = fd_count()

    for _ in range(ROUNDS):
        bridge._spawn()
        bridge._kill()

    after = fd_count()
    check(
        after <= base + 1,
        "fd 泄漏：%d 轮 spawn/kill 后打开的 fd 从 %d 涨到 %d" % (ROUNDS, base, after),
    )
    check(bridge._log_fh is None, "_kill() 之后日志句柄应被关掉（现在是 %r）" % (bridge._log_fh,))

    # 日志轮转：超过上限就清空
    log.write_bytes(b"x" * (5 * 1024 * 1024))
    bridge._rotate_log()
    check(log.stat().st_size == 0, "超过上限的日志应被清空（还剩 %d 字节）" % log.stat().st_size)

    print("bridge fd host tests: %d checks, %d failures" % (g_checks, g_fail))
    return 0 if g_fail == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
