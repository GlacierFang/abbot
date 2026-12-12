#!/usr/bin/env python3
"""
regen.py —— 固件 UI 画面的**基准帧生成器**（golden frame）

为什么要有这个：
    管理台的「真机画面」是固件 UI 源码在 host 上渲染出来的画面。
    改了固件 UI 之后，怎么知道**画面到底变了没有、变了哪里**？
    光靠肉眼看截图，主观且容易漏。
    这里给每个关键页面存一张基准帧（PNG + 哈希），
    改动之后重跑，逐像素比对 → 精确知道「哪一页、哪个像素变了」。

用法：
    python3 regen.py --out <目录>        生成全部基准帧（PNG + hashes.json）
    python3 regen.py --compare <目录>    与已有基准逐像素比对，有差异则退出码 1

它怎么拿到画面：
    直接跑 host_render --serve（走服务端的同一套协议），
    用 page / clock / reply 命令把固件驱动到目标页面，每步取一帧。
    —— 走的是**固件自己的入口**，不是另画一套。
"""

import argparse
import hashlib
import json
import os
import select
import struct
import subprocess
import sys
import zlib
from pathlib import Path

W, H = 320, 480

# 基准帧必须**与日期无关**：
#   首页显示「今天 周五 / 第1节 数学」，课表是按**星期几**查的。
#   不钉时钟的话，每到周末重录基准就会多出几行课 —— 画面变了但代码没变。
#   钉在 2026-12-11 10:00（周五，周一至周五有课）。
FIXED_EPOCH = 1796954400
FRAME_BYTES = W * H * 2

ROOT = Path(__file__).resolve().parents[3]   # firmware/
DEFAULT_BIN = ROOT / "test" / "host_render" / "build" / "host_render"

# 基准页面清单：
#   (名称, 页面 id, 前置命令)
# 前置命令在取帧前发出（灌数据 / 钉时钟），保证画面可复现。
#
# 设备状态**必须逐场景钉死**：模拟设备的存档（是否配过网）会留在
# server/storage/sim 里，上一轮跑过面板再重录基准，oobe 页就从
# 「等待连接网络」变成「已联网」—— 画面变了但**代码没变**，
# 基准帧就白重录了。每一页都显式写清设备状态，基准才可复现。
#
#   device bare   = 裸机（未配网）
#   device online = 已配网已联网（SSID=abbot-sim）
SCENES = [
    ("home",         0,  ["device online"]),
    ("oobe",         1,  ["device bare"]),
    ("wifi_scan",    2,  ["device online"]),
    # F9-4（2026-12-11）：音量 / 屏幕亮度改**二级页**调节 —— 基准帧必须走**真实入口**：
    # 设置页 → 右移到「音量」→ 短按 → 进 PAGE_LEVELS。
    # 不能用 `page 14` 直接跳页 —— 那会绕过 ui_pages_levels_enter()，
    # 页面不知道自己当前调的是音量还是亮度（s_levels_mode 没初始化），画面是假的。
    #
    # 档位必须**归一**：页面上的「N 档」取自 /config/profile.json 的存档，
    # 模拟设备里改一次音量，基准帧就废了。所以进页后连按 4 次下（触底 = 1 档，
    # 亮度最低档锁在 1 不会变 0），再按 2 次上 → 必定落在 3 档，与存档无关。
    ("levels_volume",  3, ["device online"], [],
     ["device online",
      "page 3",
      "gesture RIGHT",       # 光标：无线网络 → 音量
      "gesture CLICK",       # 短按音量 → 进二级页
      "gesture DOWN", "gesture DOWN", "gesture DOWN", "gesture DOWN",   # 触底 → 1 档
      "gesture UP", "gesture UP",                                       # → 3 档
      "tick"]),
    # 亮度二级页：再右移一格到「屏幕亮度」，档位同样归一到 3 档。
    #
    # ⚠️ levels 这两张**必须排在 settings 前面**：设置页格子右侧显示当前档位数字，
    # 档位一变 settings 基准帧就废了。先跑 levels 把档位钉到 3/3，
    # 后面 settings 录到的才是稳定的「音量 3 / 亮度 3」。
    ("levels_brightness", 3, ["device online"], [],
     ["device online",
      "page 3",
      "gesture RIGHT",       # → 音量
      "gesture RIGHT",       # → 屏幕亮度
      "gesture CLICK",       # 进二级页
      "gesture DOWN", "gesture DOWN", "gesture DOWN", "gesture DOWN",   # 触底 → 1 档
      "gesture UP", "gesture UP",                                       # → 3 档
      "tick"]),
    ("settings",     3,  ["device online"]),
    # 存储卡管理页（2026-12-11）：设置页「存储卡」进入的二级页，2×2 网格。
    # 走**真实入口**：设置页 → 下一行 → 右移两格到「存储卡」→ 短按。
    # 设置页是 3 列网格：格0=无线网络 格1=音量 格2=屏幕亮度 / 格3=固件升级
    # 格4=所在城市 格5=存储卡 / 格6=关机。所以 DOWN 一次到第二行，右移两次到格5。
    ("storage", 3, ["device online"], [],
     ["device online",
      "page 3",
      "gesture DOWN",       # → 第二行（格3 固件升级）
      "gesture RIGHT",      # → 格4 所在城市
      "gesture RIGHT",      # → 格5 存储卡
      "gesture CLICK",      # 进存储卡页
      "tick"]),
    # 存储卡页的**确认框**（2026-12-12）：三个破坏性项一律先弹确认框。
    # 以前「清空内容」是直接执行 —— 一点就把数据擦掉，用户看不到任何提示。
    # 这张帧把确认框钉进基准：标题 + 说明 + 取消/确定，光标默认落在「取消」。
    ("storage_confirm", 3, ["device online"], [],
     ["device online",
      "page 3",
      "gesture DOWN",       # → 第二行
      "gesture RIGHT",      # → 格4 所在城市
      "gesture RIGHT",      # → 格5 存储卡
      "gesture CLICK",      # 进存储卡页
      "gesture RIGHT",      # 光标 → 格1 清空内容
      "gesture CLICK"]),   # 短按 → 弹确认框（模态浮层，底下还看得见格子）
    ("subject_list", 4,  ["device online"]),
    # 翻卡页：**空状态**（没有学科包时进来）—— 菜单项应隐藏。
    ("card_study",   5,  ["device online"]),
    # F6-1：翻卡页的**有卡片**状态 —— 先灌一个学科包再进页面，
    # 菜单项（「翻面」/「语音追问这题」）与卡片正文都应出现。
    ("card_study_cards", 5, ["device online", "cards 3"]),
    ("camera",       6,  ["device online"]),
    # F4-2：对焦框的**合焦**视觉 —— 进页面后多跑 21 个 tick，
    # 让 AF 状态从「对焦中」变成「已合焦」（框收紧变绿）。
    ("camera_af",    6,  ["device online"], ["tick"] * 21),
    ("solve_result", 7,  ["device online"]),
    # F4-4：解析结果页的**语音状态行**（底部菜单上方）。
    # 默认帧 solve_result 里服务端没给音频 -> 状态行为空；
    # 这一张把状态驱到「正在播报」，让状态行与反问文案的上移都进基准帧。
    ("solve_voice",   7,  ["device online"], ["voice playing"]),
    # F4-3：AI 回答**按 Markdown 渲染** —— 标题分级 / 列表缩进 / 加粗，
    # 屏上**不能出现** Markdown 标记（# / - / **）。
    ("solve_markdown", 7,  ["device online"], ["reply 0 " + json.dumps({
        "status": "SOLVED",
        "display_markdown": "### 解题步骤\n\n先看清楚题目给了什么。\n\n"
                           "- 圈出已知条件\n- 找出等量关系\n- **列式并求解**\n\n"
                           "1. 设未知数为 x\n2. 代入求解\n\n最后回头检查每一步。",
        "feynman_question": "为什么这样列式？",
    }, ensure_ascii=False)]),
    # F3-2 复核（2026-12-08）：键盘页**必须走真实入口**。
    #
    # 原来这张是 `page 8` 直接跳页 —— 而键位字符是 `ui_pages_keyboard_enter()`
    # 渲染的，直接跳页**绕过**了它 → 基准帧里键盘是「空框无字符」的假画面。
    # 走查已证实：真实入口（选加密热点 → 进键盘）字符完整。
    #
    # 这里用第 5 项（custom）自带取帧命令 —— 不能用 `page 8`：
    # 「直接跳页」会把键盘清空（实测与真实入口差 8956 字节）。
    # 顺带把「标题带 SSID / 密码行有光标」也锁进基准帧。
    ("keyboard",     8, ["device online"], [],
     ["wifi aps \"Home_WiFi:-45:1;Guest:-72:0\"",
      "page 2",
      "gesture CLICK",
      "tick"]),
    ("ota",          9,  ["device online"]),
    ("pomodoro",    10,  ["device online"]),
    ("city",        11,  ["device online"]),
    # F9-3：城市选择是**省市两级联动**。
    # 第二张基准帧 = 进了某个省的市列表（短按进入第 1 层选中的省）。
    # 光标默认停在第 1 项（北京市），短按一次 → 进「北京市」的市列表。
    ("city_cities", 11,  ["device online"], ["gesture CLICK"]),
    ("bookshelf",  100,  ["device online"]),
    # F7-1：跳转页进度条（确定值 lv_bar）。
    # 进入后连按 3 次 GESTURE_UP（每次 +10%）→ 目标进度 30%，
    # 让基准帧里进度条**有实心填充**，而不是一条空的槽（0% 验不出填充比例）。
    ("book_jump",  104,  ["device online"], ["gesture UP", "gesture UP", "gesture UP"]),
]


class Renderer:
    """驱动 host_render --serve，逐条命令取帧。"""

    def __init__(self, binary: Path):
        self.rfd, self.wfd = os.pipe()
        env = dict(os.environ, ABBOT_FRAME_FD=str(self.wfd))
        self.proc = subprocess.Popen(
            [str(binary), "--serve"],
            stdin=subprocess.PIPE,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            pass_fds=(self.wfd,),
            env=env,
        )
        os.close(self.wfd)
        self._read_exact(FRAME_BYTES)   # 启动帧

    def _read_exact(self, n: int) -> bytes:
        buf = bytearray()
        while len(buf) < n:
            chunk = os.read(self.rfd, n - len(buf))
            if not chunk:
                raise RuntimeError("帧通道已关闭")
            buf += chunk
        return bytes(buf)

    def command(self, line: str) -> bytes:
        self.proc.stdin.write((line + "\n").encode("utf-8"))
        self.proc.stdin.flush()
        return self._read_exact(FRAME_BYTES)

    def close(self):
        try:
            self.proc.stdin.write(b"quit\n")
            self.proc.stdin.flush()
        except Exception:
            pass
        try:
            self.proc.wait(timeout=5)
        except Exception:
            self.proc.kill()
        try:
            os.close(self.rfd)
        except Exception:
            pass


def to_png(raw: bytes) -> bytes:
    """RGB565 线序 → PNG（与 build.sh 的转换逻辑逐字节一致）。"""
    assert len(raw) == FRAME_BYTES, f"帧缓冲长度异常: {len(raw)}"
    rows = []
    for y in range(H):
        rows.append(b"\x00")
        line = raw[y * W * 2:(y + 1) * W * 2]
        px = bytearray()
        for x in range(W):
            b0 = line[x * 2]; b1 = line[x * 2 + 1]
            r = (b0 >> 3) & 0x1F
            g = ((b0 & 0x07) << 3) | ((b1 >> 5) & 0x07)
            b = b1 & 0x1F
            px += bytes(((r * 255) // 31, (g * 255) // 63, (b * 255) // 31))
        rows.append(bytes(px))
    data = b"".join(rows)

    def chunk(t, d):
        c = t + d
        return struct.pack(">I", len(d)) + c + struct.pack(">I", zlib.crc32(c) & 0xffffffff)

    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(data, 9))
            + chunk(b"IEND", b""))


def decode_png(data: bytes) -> bytes:
    """PNG → RGB888 原始字节（用于逐像素比对）。"""
    assert data[:8] == b"\x89PNG\r\n\x1a\n", "不是 PNG"
    pos = 8
    idat = b""
    w = h = None
    while pos < len(data):
        ln = struct.unpack(">I", data[pos:pos + 4])[0]
        typ = data[pos + 4:pos + 8]
        body = data[pos + 8:pos + 8 + ln]
        if typ == b"IHDR":
            w, h = struct.unpack(">II", body[:8])
        elif typ == b"IDAT":
            idat += body
        pos += 12 + ln
    raw = zlib.decompress(idat)
    stride = w * 3
    out = bytearray()
    prev = bytearray(stride)
    pos = 0
    for _ in range(h):
        ft = raw[pos]; pos += 1
        line = bytearray(raw[pos:pos + stride]); pos += stride
        if ft == 1:
            for i in range(3, stride):
                line[i] = (line[i] + line[i - 3]) & 0xFF
        elif ft == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 0xFF
        elif ft == 3:
            for i in range(stride):
                a = line[i - 3] if i >= 3 else 0
                line[i] = (line[i] + ((a + prev[i]) >> 1)) & 0xFF
        elif ft == 4:
            for i in range(stride):
                a = line[i - 3] if i >= 3 else 0
                b = prev[i]
                c = prev[i - 3] if i >= 3 else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                line[i] = (line[i] + pr) & 0xFF
        out += line
        prev = line
    return bytes(out)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", help="生成/更新基准帧的目录")
    ap.add_argument("--compare", help="与该目录的基准比对")
    ap.add_argument("--binary", default=str(DEFAULT_BIN))
    args = ap.parse_args()

    if not args.out and not args.compare:
        ap.error("需要 --out 或 --compare")

    binary = Path(args.binary)
    if not binary.is_file():
        print(f"找不到 host 渲染器: {binary}", file=sys.stderr)
        print("先跑: bash test/host_render/build.sh", file=sys.stderr)
        return 2

    outdir = Path(args.out or args.compare)
    outdir.mkdir(parents=True, exist_ok=True)

    rend = Renderer(binary)
    # 钉死时钟（见 FIXED_EPOCH 注释）—— 必须**第一个命令**，
    # 否则启动帧已经按真实日期渲染过了。
    rend.command("clock %d" % FIXED_EPOCH)
    frames = {}
    try:
        for scene in SCENES:
            name, page_id, pre = scene[0], scene[1], scene[2]
            # 可选的第 4 项：进入页面**之后**再发的命令（用来把页面驱动到某个状态）
            post = scene[3] if len(scene) > 3 else []
            # 可选的第 5 项：**自定义取帧命令**（整段替换默认流程）。
            # 用它做「不能靠 `page N` 直接跳页」的场景 —— 例如键盘页必须走
            # 真实入口（选热点 → 进键盘），直接跳页会绕过字符渲染。
            custom = scene[4] if len(scene) > 4 else None
            if custom is not None:
                frame = None
                for cmd in custom:
                    frame = rend.command(cmd)
                frames[name] = frame if frame is not None else rend.command("tick")
                continue
            for cmd in pre:
                rend.command(cmd)
            frame = rend.command(f"page {page_id}")
            for cmd in post:
                frame = rend.command(cmd)
            # 再取一帧：让该页完成布局与绘制（首帧可能还没画完）
            frame = rend.command("tick")
            frames[name] = frame
    finally:
        rend.close()

    hashes = {}
    diffs = []
    for name, frame in frames.items():
        png = to_png(frame)
        h = hashlib.sha256(frame).hexdigest()
        hashes[name] = h
        png_path = outdir / f"{name}.png"
        if args.out:
            png_path.write_bytes(png)
            print(f"写入基准: {png_path.name}  {h[:16]}")
        else:
            base_png = outdir / f"{name}.png"
            if not base_png.is_file():
                diffs.append((name, "基准缺失", 0))
                continue
            try:
                base = decode_png(base_png.read_bytes())
            except Exception as exc:
                # 基准文件损坏（手改/截断）也要**报告**，不能抛栈崩掉整轮比对
                diffs.append((name, f"基准文件损坏: {exc}", 0))
                continue
            cur = decode_png(png)
            if len(base) != len(cur):
                diffs.append((name, "尺寸不同", 0))
                continue
            n = sum(1 for a, b in zip(base, cur) if a != b)
            if n:
                # 换算成像素数（RGB888 → 3 字节/像素）
                px = 0
                for i in range(0, len(base), 3):
                    if base[i] != cur[i] or base[i + 1] != cur[i + 1] or base[i + 2] != cur[i + 2]:
                        px += 1
                diffs.append((name, f"{px} 个像素不同（{n} 字节）", px))
            else:
                print(f"一致: {name}")

    if args.out:
        (outdir / "hashes.json").write_text(
            json.dumps(hashes, indent=2, sort_keys=True, ensure_ascii=False) + "\n",
            encoding="utf-8")
        print(f"\n共 {len(frames)} 张基准帧 → {outdir}")
        return 0

    if diffs:
        print("\n=== 画面与基准不一致 ===")
        for name, why, n in diffs:
            print(f"  {name}: {why}")
            new_png = outdir / f"{name}.new.png"
            new_png.write_bytes(to_png(frames[name]))
            print(f"       新画面已存: {new_png}")
        print("\n确认这些变化是预期的之后，用 --out 更新基准。")
        return 1
    print(f"\n全部 {len(frames)} 个页面与基准逐像素一致 ✓")
    return 0


if __name__ == "__main__":
    sys.exit(main())
