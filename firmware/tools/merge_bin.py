#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""merge_bin.py —— 把 bootloader / partitions / app 合成一个可直接烧 0x0 的整包。

为什么要有这个（不是重复造轮子，是补一个洞）：
  CI 以前只发三个 bin（bootloader / partitions / firmware），**不发烧录偏移**，
  烧录偏移只能靠人记 —— 而本仓 ota_partitions.csv 里 app0 在 0x20000
  （多了一个 phy_init@0x10000），按常见的 0x10000 烧就整体错位 64KB，
  引导程序在 0x20000 找不到有效 app，固件根本没跑起来（真机表现为白屏）。

★ 关键约束（踩过一次的坑，别再改回去）：
  **不要改镜像头里的 flash 模式/频率**。本仓 PlatformIO 构出来的 bootloader 头是
  DIO@80MHz（ESP32-S3 + 8MB OPI PSRAM 的模组就按这个来）。esptool merge_bin 默认
  会把头改成 QIO —— 真机表现为 ROM 阶段无限看门狗重启（mode:QIO / ets_loader.c 78），
  二级引导程序读不到分区表。**默认行为是 keep：不碰那两个字节**，
  只在显式指定 --flash-params dio/qio 时才改。

用法:
  python3 tools/merge_bin.py --out dist/merged-firmware.bin \\
      --bootloader .pio/build/esp32s3/bootloader.bin \\
      --partitions-bin .pio/build/esp32s3/partitions.bin \\
      --app .pio/build/esp32s3/firmware.bin \\
      --partitions-csv ota_partitions.csv
"""
import argparse
import os
import sys

MODE_NAMES = {0: "QIO", 1: "QOUT", 2: "DIO", 3: "DOUT"}
SIZE_NAMES = {0: "1MB", 1: "2MB", 2: "4MB", 3: "8MB", 4: "16MB", 5: "32MB"}
FREQ_NAMES = {0: "40MHz", 1: "26MHz", 2: "20MHz", 3: "40MHz(DDR)", 0xF: "80MHz"}
BOOTLOADER_OFFSET = 0x0
PARTITION_TABLE_OFFSET = 0x8000


def image_params(blob):
    """读出 ESP32 镜像头的 flash 参数: byte2=spi_mode, byte3=(size<<4)|freq。"""
    if len(blob) < 4 or blob[0] != 0xE9:
        return None
    return blob[2], blob[3]


def params_text(params):
    if params is None:
        return "（不是 esp 镜像，无 flash 参数）"
    mode, sf = params
    return "%s @ %s / %s" % (MODE_NAMES.get(mode, mode),
                             FREQ_NAMES.get(sf & 0x0F, sf & 0x0F),
                             SIZE_NAMES.get((sf >> 4) & 0xF, (sf >> 4) & 0xF))


def app_offset_from_csv(path):
    """从 ota_partitions.csv 读出 app0（第一个 app 类型分区）的偏移。"""
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = [p.strip() for p in line.split(",")]
            if len(parts) < 4 or parts[1].lower() != "app":
                continue
            return int(parts[3], 0)
    raise SystemExit("merge_bin: 在 %s 里找不到 app 分区" % path)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--bootloader", required=True)
    ap.add_argument("--partitions-bin", required=True)
    ap.add_argument("--app", required=True)
    ap.add_argument("--partitions-csv", required=True)
    ap.add_argument("--flash-params", default="keep", choices=["keep", "qio", "qout", "dio", "dout"],
                    help="是否改写镜像头的 flash 模式；默认 keep（不动构建产物自带的值）")
    # 旧参数（esptool 时代的习惯用法）保留为**废弃的 no-op**：
    # 脚本重写后 CI 里若还传这些参数，不该把整条流水线打挂 ——
    # 但必须打印告警，免得有人以为 flash 模式真的被改了。
    ap.add_argument("--flash-mode", dest="legacy_flash_mode", default=None, help=argparse.SUPPRESS)
    ap.add_argument("--flash-size", dest="legacy_flash_size", default=None, help=argparse.SUPPRESS)
    ap.add_argument("--flash-freq", dest="legacy_flash_freq", default=None, help=argparse.SUPPRESS)
    ap.add_argument("--flash-args", default=None, help="烧录参数表输出路径")
    a = ap.parse_args()

    app_off = app_offset_from_csv(a.partitions_csv)
    boot = open(a.bootloader, "rb").read()
    parts = open(a.partitions_bin, "rb").read()
    app = open(a.app, "rb").read()

    boot_params = image_params(boot)
    app_params = image_params(app)
    print("bootloader 镜像头 flash 参数: %s" % params_text(boot_params))
    print("app       镜像头 flash 参数: %s" % params_text(app_params))

    # 两个镜像的 flash 参数必须一致 —— 不一致说明构建过程出了岔子，
    # 合并出来的东西二阶段引导程序读不了分区表（真机: 无限看门狗重启）。
    if boot_params is not None and app_params is not None and boot_params != app_params:
        print("merge_bin: 致命 —— bootloader 与 app 的 flash 参数不一致，不产出", file=sys.stderr)
        return 1

    if a.legacy_flash_mode or a.legacy_flash_size or a.legacy_flash_freq:
        print("警告: --flash-mode/--flash-size/--flash-freq 已废弃 —— "
              "flash 模式由构建产物决定，本脚本默认不动它（keep）")

    if a.flash_params != "keep":
        mode = {"qio": 0, "qout": 1, "dio": 2, "dout": 3}[a.flash_params]
        b = bytearray(boot)
        b[2] = mode
        boot = bytes(b)
        print("已按要求改写 flash 模式: %s" % a.flash_params)
    else:
        print("flash 参数: keep（不碰构建产物自带的值）")

    end = max(BOOTLOADER_OFFSET + len(boot),
              PARTITION_TABLE_OFFSET + len(parts),
              app_off + len(app))
    # 空隙用 0xFF 填（flash 擦除值），与 esptool merge_bin 一致。
    buf = bytearray(b"\xff" * end)
    buf[BOOTLOADER_OFFSET:BOOTLOADER_OFFSET + len(boot)] = boot
    buf[PARTITION_TABLE_OFFSET:PARTITION_TABLE_OFFSET + len(parts)] = parts
    buf[app_off:app_off + len(app)] = app

    # 自检: 三个位置的魔数必须对，否则这个包是坏的，宁可失败也别产出。
    problems = []
    if buf[0] != 0xE9:
        problems.append("0x0 不是 esp image (magic=0x%02X)" % buf[0])
    if bytes(buf[PARTITION_TABLE_OFFSET:PARTITION_TABLE_OFFSET + 2]) != b"\xaa\x50":
        problems.append("0x8000 分区表魔数不对")
    if buf[app_off] != 0xE9:
        problems.append("0x%X 应用镜像魔数不对 (0x%02X)" % (app_off, buf[app_off]))
    if problems:
        for p in problems:
            print("merge_bin: " + p, file=sys.stderr)
        return 1

    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    with open(a.out, "wb") as f:
        f.write(buf)

    print("app0 偏移（从 %s 读出）: 0x%X" % (a.partitions_csv, app_off))
    print("整包: %s  %d 字节" % (a.out, len(buf)))

    merged_name = os.path.basename(a.out)
    args_txt = """# 烧录参数 —— 乐鑫 Flash Download Tool（ESP32-S3）

## 方式 A（推荐）：只烧一个整包
  文件: %(merged)s
  烧录地址: 0x0
  ChipType: ESP32-S3
  SPI Mode: %(mode)s
  SPI Speed: %(speed)s

## 方式 B：分体包（偏移见下表，**别凭习惯填 0x10000**）
  0x0      bootloader.bin
  0x8000   partitions.bin
  0x%(app)06X   firmware.bin      <- app0 实际位置（多了一段 phy_init@0x10000）

## 整包自带的 flash 参数（由构建产物决定，别改）: %(params)s
## 工具里 SPI Mode 必须与上面一致: %(mode)s
""" % {
        "merged": merged_name,
        "app": app_off,
        "mode": MODE_NAMES.get(boot_params[0], "?") if boot_params else "DIO",
        "speed": FREQ_NAMES.get(boot_params[1] & 0x0F, "?") if boot_params else "40MHz",
        "params": params_text(boot_params),
    }
    fa = a.flash_args or (os.path.join(os.path.dirname(os.path.abspath(a.out)), "flash_args.txt"))
    with open(fa, "w", encoding="utf-8") as f:
        f.write(args_txt)
    print("烧录参数: %s" % fa)
    return 0


if __name__ == "__main__":
    sys.exit(main())