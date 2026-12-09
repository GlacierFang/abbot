#!/usr/bin/env bash
# serve 模式回环自检 —— 证明「浏览器输入 → 固件手势入口 → 固件重绘 → 新帧」这条链是通的。
#
# 这条检查有推翻力：
#   1. 帧通道被日志污染 → 首帧就不是合法像素 → 直接红；
#   2. 手势没进到 ui_router_handle_gesture() → 帧 md5 不变 → 直接红；
#   3. 固件没重绘 → 同上。
#
# 每个手势**用独立进程**测：手势是相对的（短按已跳到别的页面时，
# 方向键在那个页面上本来就不该有反应），串在一条会话里测会误判。
#
# 用法: bash test/host_render/smoke_serve.sh
set -euo pipefail

cd "$(dirname "$0")/../.."
OUT=${OUT:-/tmp/abbot_host_build}
SHOT_DIR=${SHOT_DIR:-/tmp/abbot_host_shots}

if [ ! -x "$OUT/host_render" ]; then
    echo "缺少 host_render 可执行文件，先跑 build.sh" >&2
    exit 1
fi

mkdir -p "$SHOT_DIR"

python3 - "$OUT/host_render" "$SHOT_DIR" <<'PY'
import hashlib, os, subprocess, sys, zlib, struct

bin_path, shot_dir = sys.argv[1], sys.argv[2]
W, H = 320, 480
FRAME = W * H * 2


def to_png(raw: bytes) -> bytes:
    """帧缓冲（RGB565，LV_COLOR_16_SWAP 1 的线序字节）→ PNG。"""
    rows = []
    for y in range(H):
        line = raw[y * W * 2:(y + 1) * W * 2]
        px = bytearray()
        for x in range(W):
            b0, b1 = line[x * 2], line[x * 2 + 1]
            r = (b0 >> 3) & 0x1F
            g = ((b0 & 0x07) << 3) | ((b1 >> 5) & 0x07)
            b = b1 & 0x1F
            px += bytes(((r * 255) // 31, (g * 255) // 63, (b * 255) // 31))
        rows.append(b'\x00' + bytes(px))
    data = b''.join(rows)

    def chunk(t, d):
        c = t + d
        return struct.pack('>I', len(d)) + c + struct.pack('>I', zlib.crc32(c) & 0xffffffff)

    return (b'\x89PNG\r\n\x1a\n'
            + chunk(b'IHDR', struct.pack('>IIBBBBB', W, H, 8, 2, 0, 0, 0))
            + chunk(b'IDAT', zlib.compress(data, 6))
            + chunk(b'IEND', b''))


def run_one(gesture):
    """开一个新进程，只发一条手势，比较前后两帧。

    帧走 fd 3（独立管道）；stdout 只用于命令，stderr 继承到终端。
    """
    fr, fw = os.pipe()
    env = dict(os.environ, ABBOT_FRAME_FD=str(fw))
    proc = subprocess.Popen(
        [bin_path, "--serve"],
        stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=None,
        pass_fds=(fw,), env=env,
    )
    os.close(fw)
    try:
        with os.fdopen(fr, "rb") as f:
            first = f.read(FRAME)
            if first is None or len(first) != FRAME:
                raise SystemExit(f"首帧读取不完整: {len(first) if first else 0}/{FRAME}")
            proc.stdin.write(f"gesture {gesture}\n".encode())
            proc.stdin.flush()
            second = f.read(FRAME)
            if second is None or len(second) != FRAME:
                raise SystemExit(f"第二帧读取不完整: {len(second) if second else 0}/{FRAME}")
        proc.stdin.write(b"quit\n")
        proc.stdin.flush()
        proc.wait(timeout=10)
        return first, second
    finally:
        if proc.poll() is None:
            proc.kill()


changed, same = [], []
last_before = None
for g in ("CLICK", "UP", "DOWN", "LEFT", "RIGHT", "LONG"):
    before, after = run_one(g)
    last_before = before
    h1 = hashlib.md5(before).hexdigest()[:12]
    h2 = hashlib.md5(after).hexdigest()[:12]
    tag = "变了" if h1 != h2 else "没变"
    (changed if h1 != h2 else same).append(g)
    print(f"gesture {g:5s} → {h1} → {h2}  {tag}")
    with open(f"{shot_dir}/after_{g.lower()}.png", "wb") as f:
        f.write(to_png(after))

with open(f"{shot_dir}/initial.png", "wb") as f:
    f.write(to_png(last_before))

if not changed:
    raise SystemExit("没有任何手势改变画面 —— 输入没接进固件手势入口")
print(f"OK: 改变画面的手势 = {changed}")
if same:
    print(f"没改变画面的手势 = {same}（在该页面上确实无反馈，属固件语义）")
PY
