#!/usr/bin/env bash
# watch_host_render.sh —— 让管理台「真机画面」**永远等于当前固件源码**。
#
# 为什么需要它：
#   「真机画面」是固件 UI 源码在 host 上编译出来的帧。
#   只要固件源码改了、host 渲染器没重新编译（或编译了但**进程还是旧的**），
#   这一屏就会悄悄落后于固件 —— 2026-12-08 就这么漂了两周：
#   线上进程跑着 12/6 的旧二进制，面板显示的是两周前的界面。
#
# 它做什么（每轮）：
#   1. 算固件源码的指纹（git HEAD + 参与编译的文件 mtime 清单）
#   2. 指纹变了 → 重新 build.sh 编 host 渲染器 → 重启 abbot 服务（换上新二进制）
#   3. 指纹没变 → 什么都不做
#
# 不做什么：不碰固件仓库、不推送、不改任何固件文件。
set -uo pipefail

FW_DIR=${FW_DIR:-/mnt/openclaw/.openclaw/workspace/abbot/firmware}
BUILD_SH=${BUILD_SH:-$FW_DIR/test/host_render/build.sh}
STATE_FILE=${STATE_FILE:-/tmp/abbot_host_render_watch.state}
LOG=${LOG:-/tmp/abbot_host_render_watch.log}
INTERVAL=${INTERVAL:-60}
SERVICE=${SERVICE:-openclaw-abbot}

log() { echo "[$(date '+%F %T')] $*" >> "$LOG"; }

fingerprint() {
    # 参与 host 编译的全部输入：固件 UI 源码 + 头文件 + host 侧胶水 + lv_conf
    {
        cd "$FW_DIR" || return 1
        # 只看**文件内容时间** —— 不看 git HEAD：
        # 提交一次并不会改代码，却会让指纹变 → 白白重建 + 重启（把面板打断）。
        find src include test/host_render -type f \
             \( -name '*.c' -o -name '*.cpp' -o -name '*.h' -o -name '*.sh' \) \
             -printf '%T@ %p\n' 2>/dev/null | sort
    } | md5sum | cut -d' ' -f1
}

# 模拟设备的「TF 卡」档案：设备已登记（paired）——
# 未登记时首页「拍题导学」只会弹一句提示，功能点不到。
# 模板进仓（server/tools/sim_seed_profile.json），运行期目录不进仓。
SIM_DIR=${SIM_DIR:-/mnt/openclaw/.openclaw/workspace/abbot/server/storage/sim}
SEED=${SEED:-$(dirname "$0")/sim_seed_profile.json}
if [ -f "$SEED" ]; then
    mkdir -p "$SIM_DIR/config"
    if [ ! -f "$SIM_DIR/config/profile.json" ]; then
        cp "$SEED" "$SIM_DIR/config/profile.json"
        log "已铺好模拟设备档案（paired=true）"
    fi
fi

log "看门狗启动：每 ${INTERVAL}s 检查一次固件源码指纹（$FW_DIR）"
while true; do
    cur=$(fingerprint)
    prev=$(cat "$STATE_FILE" 2>/dev/null || echo '')
    if [ -n "$cur" ] && [ "$cur" != "$prev" ]; then
        log "固件源码有变化（指纹 $prev → $cur），重建 host 渲染器"
        # build.sh 会先 rm -rf 产物目录 —— 编译失败就等于**面板直接瘫掉**（503）。
        # 所以先留一份上一版好的，失败就换回去：面板永远有画面可看。
        BIN=${BIN:-/mnt/openclaw/.openclaw/workspace/abbot/firmware/test/host_render/build/host_render}
        BACKUP=${BACKUP:-/tmp/abbot_host_render.lastgood}
        if [ -x "$BIN" ]; then cp -f "$BIN" "$BACKUP"; fi
        # --net：部署用的二进制是**模拟器**（带真加密 + 真联网），
        #         门禁模式（零系统包）留给 CI。
        if bash "$BUILD_SH" --net >> "$LOG" 2>&1; then
            log "重建成功，重启 $SERVICE 让面板用上新二进制"
            systemctl --user restart "$SERVICE" >> "$LOG" 2>&1
        else
            log "重建失败 —— 回滚到上一版二进制（错误见本日志）"
            if [ -x "$BACKUP" ]; then
                mkdir -p "$(dirname "$BIN")"
                cp -f "$BACKUP" "$BIN"
            fi
        fi
        echo "$cur" > "$STATE_FILE"
    fi
    sleep "$INTERVAL"
done
