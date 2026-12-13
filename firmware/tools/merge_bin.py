#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""merge_bin.py —— 把 bootloader / partitions / app 合成一个可直接烧 0x0 的整包。

为什么要有这个（不是重复造轮子，是补一个洞）：
  CI 以前只发三个 bin（bootloader / partitions / firmware），**不发 flash_args**，
  烧录偏移就只能靠人记 —— 而本仓 ota_partitions.csv 里 app0 在 0x20000
  （多了一个 phy_init@0x10000），按常见的 0x10000 烧就会整体错位 64KB，
  引导程序在 0x20000 找不到有效 app，固件根本没跑起来（真机表现为白屏）。
  这个脚本把「app 偏移」从 ota_partitions.csv 现场读出来，
  并在产物旁生成 flash-args.txt —— 偏移从此只有一个真相源。

用法:
  python3 tools/merge_bin.py --out dist/merged-firmware.bin \\
      --bootloader .pio/build/esp32s3/bootloader.bin \\
      --partitions-bin .pio/build/esp32s3/partitions.bin \\
      --app .pio/build/esp32s3/firmware.bin \\
      --partitions-csv ota_partitions.csv \\
      --flash-mode qio --flash-size 16MB --flash-freq 40m
"""
import argparse
import os
import sys

MODES = {"qio": 0, "qout": 1, "dio": 2, "dout": 3}
# ESP32 镜像头 byte3 = (size 半字节 << 4) | 频率半字节 —— 半字节值已按 esptool 口径预先左移。
SIZES = {"1MB": 0x00, "2MB": 0x10, "4MB": 0x20, "8MB": 0x30, "16MB": 0x40, "32MB": 0x50}
FREQS = {"40m": 0x00, "26m": 0x01, "20m": 0x02}
BOOTLOADER_OFFSET = 0x0
PARTITION_TABLE_OFFSET = 0x8000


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


def patch_flash_params(blob, mode, size, freq):
    """改 ESP32 镜像头里的 flash 参数（与 esptool merge_bin 逐字节一致）。

    ESP32 镜像头: [0]=0xE9 魔数, [1]=段数, [2]=spi_mode, [3]=spi_freq<<4 | spi_size。
    0x20/0x21 那两个字节是 ESP8266 二级引导头的字段，ESP32 上不适用 —— 别改。
    """
    b = bytearray(blob)
    b[2] = MODES[mode]
    b[3] = (SIZES[size] | FREQS[freq]) & 0xFF
    return bytes(b)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--bootloader", required=True)
    ap.add_argument("--partitions-bin", required=True)
    ap.add_argument("--app", required=True)
    ap.add_argument("--partitions-csv", required=True)
    ap.add_argument("--flash-mode", default="qio", choices=list(MODES))
    ap.add_argument("--flash-size", default="16MB", choices=list(SIZES))
    ap.add_argument("--flash-freq", default="40m", choices=list(FREQS))
    ap.add_argument("--flash-args", default=None, help="flash-args.txt 输出路径")
    a = ap.parse_args()

    app_off = app_offset_from_csv(a.partitions_csv)
    boot = open(a.bootloader, "rb").read()
    parts = open(a.partitions_bin, "rb").read()
    app = open(a.app, "rb").read()
    boot = patch_flash_params(boot, a.flash_mode, a.flash_size, a.flash_freq)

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

    args_txt = """# flash-args.txt —— 用乐鑫 Flash Download Tool 烧这份固件时照抄
# 只烧一个文件，地址填 0x0（ChipType: ESP32-S3, SPI Speed: 40MHz）
0x0 %s
""" % os.path.basename(a.out)
    fa = a.flash_args or (os.path.join(os.path.dirname(os.path.abspath(a.out)), "flash-args.txt"))
    with open(fa, "w", encoding="utf-8") as f:
        f.write(args_txt)
    print("烧录参数: %s" % fa)
    return 0


if __name__ == "__main__":
    sys.exit(main())