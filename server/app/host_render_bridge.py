"""
host 渲染器桥 —— 把**固件 UI 自己渲染出来的帧**送给浏览器，并把浏览器输入回灌给固件。

为什么不是让浏览器再画一遍：
    固件 UI 是唯一实现、唯一真相源。浏览器只做两件事：
      1. 显示 host 编译出的固件帧（一张 320×480 的 RGB565 图）；
      2. 把摇杆/键盘手势回传。
    手势进入的是**固件源码里的真入口** `ui_router_handle_gesture()`，
    不是另写一套导航逻辑 —— 所以「固件改一处，模拟屏自动跟着变」成立。

进程与协议：
    子进程 = `host_render --serve`（firmware/test/host_render/）
      · 帧走独立 fd（环境变量 `ABBOT_FRAME_FD` 指定的 pipe 写端）
        —— 不能走 stdout：固件里的 Serial.printf 也写 stdout，混进二进制帧会花屏。
      · 命令走 stdin，每行一条：`gesture CLICK|UP|DOWN|LEFT|RIGHT|LONG` / `tick` / `quit`
      · **每条命令对应一帧**，固定 320×480×2 字节 → 读多少都不会错位。

依赖：只用标准库（服务器环境不保证有 Pillow）。
    浏览器侧负责 RGB565 → RGB888 解码，服务端只传原始字节。
"""

from __future__ import annotations

import os
import select
import subprocess
import threading
import time
from pathlib import Path
from typing import Optional

FRAME_W = 320
FRAME_H = 480
FRAME_BYTES = FRAME_W * FRAME_H * 2

# 命令 → 固件手势枚举的合法值（与 ui_router.h 的 ui_gesture_t 对应）
VALID_GESTURES = ("CLICK", "UP", "DOWN", "LEFT", "RIGHT", "LONG")

# 摇杆事件类型（与 hal_shared.h 的 joystick_event_type_t 对应）
VALID_JOY_EVENTS = (
    "UP",
    "DOWN",
    "LEFT",
    "RIGHT",
    "REPEAT",
    "CLICK",
    "LONG_PRESS_START",
    "LONG_PRESS_END",
)

# 帧的字节序说明（响应头用）：LVGL 8 的 LV_COLOR_16_SWAP 1
# → 内存里存的就是上屏线序：byte0 = RRRRR GGG(高3位)，byte1 = GGG(低3位) BBBBB
FRAME_BYTE_ORDER = "lvgl-rgb565-swap"


class HostRenderError(RuntimeError):
    """host 渲染器不可用或失联。"""


LOG_MAX_BYTES = 4 * 1024 * 1024   # 诊断日志上限（4MB），超过就清空


class HostRenderBridge:
    """管理 `host_render --serve` 子进程，串行化「发命令 → 收帧」。"""

    def __init__(self, binary: Path, log_path: Optional[Path] = None) -> None:
        self._binary = Path(binary)
        self._log_path = Path(log_path) if log_path else Path("/tmp/abbot_host_render.log")
        self._proc: Optional[subprocess.Popen] = None
        self._frame_fd = -1
        # 子进程的 stderr 落在这个句柄里。
        # **必须自己关**：以前每次 _spawn() 都 open 一个却从不 close（成功分支没关，
        # _kill() 也不管）→ 渲染器每重启一次泄漏一个 fd；几十次之后
        # open() 抛 Too many open files，管理台的固件回显接口全挂。
        self._log_fh = None
        self._lock = threading.Lock()
        # 进程起来时先出的那一帧（真机 = **开机画面**）。
        # 它不是废帧，是设备通电后用户看到的第一屏 —— 所以留着，
        # 第一次取帧时原样交给浏览器，而不是丢掉。
        self._pending_frame: Optional[bytes] = None

    # ---------------------------------------------------------------- 可用性

    @property
    def binary(self) -> Path:
        return self._binary

    def available(self) -> bool:
        return self._binary.is_file() and os.access(self._binary, os.X_OK)

    def status(self) -> dict:
        return {
            "binary": str(self._binary),
            "available": self.available(),
            "running": self._proc is not None and self._proc.poll() is None,
        }

    # ---------------------------------------------------------------- 子进程

    def _rotate_log(self) -> None:
        """诊断日志超过上限就清空（只保留一份，不留历史）。

        为什么要管：日志是**只追加**的 —— 固件每重启一次就往里追加一批
        [stage] 日志，长期跑下去会涨到几百 MB。
        """
        try:
            if self._log_path.exists() and self._log_path.stat().st_size > LOG_MAX_BYTES:
                self._log_path.write_bytes(b"")
        except OSError:
            pass

    def _spawn(self) -> None:
        if not self.available():
            raise HostRenderError(
                f"host 渲染器未构建：{self._binary}（先跑 firmware/test/host_render/build.sh）"
            )
        read_fd, write_fd = os.pipe()
        env = dict(os.environ, ABBOT_FRAME_FD=str(write_fd))
        self._rotate_log()
        log = open(self._log_path, "ab")
        self._log_fh = log
        try:
            self._proc = subprocess.Popen(
                [str(self._binary), "--serve"],
                stdin=subprocess.PIPE,
                stdout=subprocess.DEVNULL,       # stdout 只可能被固件日志占用
                stderr=log,                       # 诊断信息落日志文件，不进帧流
                pass_fds=(write_fd,),
                env=env,
            )
        except OSError as exc:
            os.close(read_fd)
            os.close(write_fd)
            log.close()
            self._log_fh = None
            raise HostRenderError(f"无法启动 host 渲染器：{exc}") from exc
        os.close(write_fd)
        self._frame_fd = read_fd
        # 启动帧：serve 模式起来就先出一帧（开机画面）—— 留着，第一次取帧时给出去
        self._pending_frame = self._read_exact(FRAME_BYTES)

    def _kill(self) -> None:
        # 先关日志句柄（子进程已经被 kill，它不再需要这个 fd）——
        # 不关的话每次重启都漏一个。
        if self._log_fh is not None:
            try:
                self._log_fh.close()
            except OSError:
                pass
            self._log_fh = None
        if self._proc is not None:
            try:
                self._proc.kill()
                self._proc.wait(timeout=5)
            except Exception:
                pass
            self._proc = None
            self._pending_frame = None
        if self._frame_fd >= 0:
            try:
                os.close(self._frame_fd)
            except OSError:
                pass
            self._frame_fd = -1

    def shutdown(self) -> None:
        with self._lock:
            self._kill()

    # ---------------------------------------------------------------- 帧读写

    def _read_exact(self, n: int, timeout: float = 10.0) -> bytes:
        if self._frame_fd < 0:
            raise HostRenderError("帧通道未打开")
        buf = bytearray()
        deadline = time.monotonic() + timeout
        while len(buf) < n:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise HostRenderError("读取帧超时")
            ready, _, _ = select.select([self._frame_fd], [], [], min(remaining, 1.0))
            if not ready:
                if self._proc is not None and self._proc.poll() is not None:
                    raise HostRenderError("host 渲染器已退出")
                continue
            chunk = os.read(self._frame_fd, n - len(buf))
            if not chunk:
                raise HostRenderError("帧通道已关闭")
            buf += chunk
        return bytes(buf)

    def _command(self, line: str) -> bytes:
        """发一条命令并收下对应的那一帧。"""
        if self._proc is None or self._proc.poll() is not None:
            self._kill()
            self._spawn()
        assert self._proc is not None and self._proc.stdin is not None
        try:
            self._proc.stdin.write((line + "\n").encode("utf-8"))
            self._proc.stdin.flush()
        except (BrokenPipeError, OSError) as exc:
            self._kill()
            raise HostRenderError(f"host 渲染器失联：{exc}") from exc
        return self._read_exact(FRAME_BYTES)

    # ---------------------------------------------------------------- 对外接口

    def frame(self) -> bytes:
        """取当前画面。内部发一条 `tick` 让固件自己的定时器走起来。

        第一次取帧给的是**开机画面**（进程启动那一帧）——
        真机通电先显示开机图，再进 UI 首屏，顺序不能反。
        """
        with self._lock:
            # 先确保进程在跑（第一次取帧会把进程拉起来，启动帧 = 开机画面）
            if self._proc is None or self._proc.poll() is not None:
                self._kill()
                self._spawn()
            pending = self._pending_frame
            if pending is not None:
                self._pending_frame = None
                return pending
            try:
                return self._command("tick")
            except HostRenderError:
                # 进程刚死 → 重启一次再来
                self._kill()
                self._spawn()
                return self._command("tick")

    def gesture(self, gesture: str) -> bytes:
        """把一个手势送进固件的手势入口，返回手势处理后的新画面。"""
        g = (gesture or "").strip().upper()
        if g not in VALID_GESTURES:
            raise HostRenderError(f"未知手势：{gesture}")
        with self._lock:
            try:
                return self._command(f"gesture {g}")
            except HostRenderError:
                self._kill()
                self._spawn()
                return self._command(f"gesture {g}")

    # ---------------------------------------------------------------- 摇杆事件层

    def joystick(self, event: str, hold_ms: int = 0) -> bytes:
        """把一个**摇杆事件**送进固件的真入口 `ui_router_handle_joystick()`。

        为什么不是直接发 gesture：
            真机链路是 HAL(hal_joystick.cpp) → joystick_event_t →
            ui_router_handle_joystick() → ui_router_handle_gesture()。
            HAL 那一层负责按压归类（30ms 消抖 / 400ms 进连发 / 150ms 连发周期 /
            600ms 长按），UI 层严禁自行计时。浏览器若直接发 gesture，
            就把 HAL 的职责搬到了浏览器，迟早与真机分家。
            所以这里发的是**事件**，由 host 侧按同一套规则归类。
        """
        e = (event or "").strip().upper()
        if e not in VALID_JOY_EVENTS:
            raise HostRenderError(f"未知摇杆事件：{event}")
        with self._lock:
            line = f"joy {e} {int(hold_ms)}"
            try:
                return self._command(line)
            except HostRenderError:
                self._kill()
                self._spawn()
                return self._command(line)

    # ---------------------------------------------------------------- 调试注入

    def go_page(self, page_id: int) -> bytes:
        """直达任意页面（调试用）。

        走固件自己的 `ui_router_go()` / `ui_router_go_book()`，
        不绕过页面构建 —— 光标复位、数据刷新都在固件函数里。
        id < 100 = 14 个主页面；>= 100 = 书籍子页面（PAGE_BOOKSHELF 起）。
        """
        pid = int(page_id)
        with self._lock:
            line = f"page {pid}"
            try:
                return self._command(line)
            except HostRenderError:
                self._kill()
                self._spawn()
                return self._command(line)

    def net_reply(self, biz_code: int, payload: str) -> bytes:
        """灌一条云端应答（调试固件内容用）。

        走固件自己的 `ui_router_handle_net_reply()` —— 与真机收到网关应答时
        的入口是同一个，解析、状态机、显示策略一行不改。
        """
        body = payload or ""
        if "\n" in body or "\r" in body:
            raise HostRenderError("应答内容不能含换行（协议按行传输）")
        with self._lock:
            line = f"reply {int(biz_code)} {body}"
            try:
                return self._command(line)
            except HostRenderError:
                self._kill()
                self._spawn()
                return self._command(line)

    def set_clock(self, epoch: int) -> bytes:
        """钉死模拟屏时钟（像素级比对的前提）。

        epoch <= 0 → 回到系统实时钟。固件里的日期/课表/宵禁走 time(NULL)，
        时钟不钉死就没法跟真机逐像素对齐。
        """
        with self._lock:
            line = f"clock {int(epoch)}"
            try:
                return self._command(line)
            except HostRenderError:
                self._kill()
                self._spawn()
                return self._command(line)

    def reset(self) -> bytes:
        """复位 = 模拟设备重启：重走固件自己的开机判定 + 给一帧开机画面。"""
        with self._lock:
            try:
                return self._command("reset")
            except HostRenderError:
                self._kill()
                self._spawn()
                return self._command("reset")

    # ---------------------------------------------------------------- 模拟设备环境

    def device_state(self, state: str) -> bytes:
        """换一台「设备」：bare = 出厂裸机（首次开机流程），online = 已配网已联网。

        改的是**设备的初始状态**，不是界面 —— 界面与流程仍由固件自己的代码跑。
        """
        s = (state or "").strip().lower()
        if s not in ("bare", "online"):
            raise HostRenderError("未知设备状态：" + (state or ""))
        with self._lock:
            line = f"device {s}"
            try:
                return self._command(line)
            except HostRenderError:
                self._kill()
                self._spawn()
                return self._command(line)

    def wifi_aps(self, csv: str) -> bytes:
        """注入「扫描到的热点」—— 模拟无线电环境，不是伪造界面。

        格式：``SSID:信号dBm:是否加密;SSID2:-60:1``（真机扫到什么就是什么）。
        """
        body = (csv or "").strip()
        if "\n" in body or "\r" in body:
            raise HostRenderError("热点列表不能含换行")
        with self._lock:
            line = f"wifi aps {body}".rstrip()
            try:
                return self._command(line)
            except HostRenderError:
                self._kill()
                self._spawn()
                return self._command(line)

    def wifi_result(self, ok: bool) -> bytes:
        """设定下一次连接的结果（成功 / 失败）。"""
        with self._lock:
            line = "wifi connect ok" if ok else "wifi connect fail"
            try:
                return self._command(line)
            except HostRenderError:
                self._kill()
                self._spawn()
                return self._command(line)
