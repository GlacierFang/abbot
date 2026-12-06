#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
server/tests/test_city_data.py —— 城市库（L-4b 服务端侧）的自检。

覆盖三件事：
1. **城市库文件**在位，且与固件仓那份**逐字节相同**（sha256 锁定）——
   两仓各自 vendor 同一份数据，靠这个哈希防漂移；
2. **按码查**：地级市 4 位码（`1301` → 石家庄）、直辖市 2 位（`11` → 北京）、
   **台湾第三方 id 原样查**（`tw1665194` → 云林县）；
3. **按中文名查**：361 个名字唯一，命中返回坐标，查不到返回 None。

运行（从 abbot/ 目录）：
    PYTHONPATH=server python3 server/tests/test_city_data.py

**不联网**：只查本地表，不抓天气。
"""

import hashlib
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "server"))

from app import city_data  # noqa: E402

# 固件仓 firmware/data/cities.json 的 sha256（源数据，34 省 / 361 城）
EXPECTED_SHA256 = "801f550dd99efe5024b098b32bf94928e784cb2eeeeb1d3158dfa4b93579cfdc"

FAILURES = []
CHECKS = 0


def check(name: str, ok: bool, detail: str = "") -> None:
    global CHECKS
    CHECKS += 1
    if ok:
        print(f"  PASS  {name}")
    else:
        print(f"  FAIL  {name}" + (f" — {detail}" if detail else ""))
        FAILURES.append(name)


def main() -> int:
    print("=== 服务端城市库自检（L-4b） ===")

    # ---- 1. 文件在位 + sha256 锁定 ----
    path = city_data.CITY_DATA_FILE
    check("城市库文件在位", path.exists(), str(path))
    if path.exists():
        sha = hashlib.sha256(path.read_bytes()).hexdigest()
        check(
            "城市库与固件那份逐字节相同（sha256 锁定）",
            sha == EXPECTED_SHA256,
            f"实际 {sha}",
        )

    # ---- 2. 规模 ----
    stats = city_data.stats()
    check("城市库有 361 个码", stats["codes"] == 361, str(stats))
    check("城市库有 361 个中文名", stats["names"] == 361, str(stats))

    # ---- 3. 按码查 ----
    hit = city_data.lookup_by_code("1301")
    check("按码 1301 → 石家庄", hit is not None and hit[0] == "石家庄", str(hit))
    check(
        "按码 1301 的坐标合理（河北一带）",
        hit is not None and 37.0 < hit[1] < 40.0 and 113.0 < hit[2] < 116.0,
        str(hit),
    )

    hit = city_data.lookup_by_code("11")
    check("按码 11 → 北京（直辖市码 == 省码）", hit is not None and hit[0] == "北京", str(hit))

    hit = city_data.lookup_by_code("tw1665194")
    check("按码 tw1665194 → 云林县（台湾第三方 id 原样查）",
          hit is not None and hit[0] == "云林县", str(hit))

    check("查不到：空码", city_data.lookup_by_code("") is None)
    check("查不到：未知码", city_data.lookup_by_code("99999999") is None)
    check("查不到：None", city_data.lookup_by_code(None) is None)

    # ---- 4. 按中文名查 ----
    hit = city_data.lookup_by_name("石家庄")
    check("按名 石家庄", hit is not None and hit[0] == "石家庄", str(hit))
    hit = city_data.lookup_by_name("云林县")
    check("按名 云林县（台湾条目也有中文名兜底）",
          hit is not None and hit[0] == "云林县", str(hit))
    check("查不到：未知名", city_data.lookup_by_name("不存在的城市") is None)

    # ---- 5. 名字唯一性（服务端按中文名查的前提） ----
    import json

    raw = json.loads(path.read_text(encoding="utf-8"))
    names = [c["name"] for p in raw for c in p["cities"]]
    codes = [c["id"] for p in raw for c in p["cities"]]
    check("361 个中文名互不重复", len(set(names)) == len(names) == 361)
    check("361 个码互不重复", len(set(codes)) == len(codes) == 361)

    print(f"\n=== {CHECKS - len(FAILURES)} PASS / {len(FAILURES)} FAIL ===")
    return 1 if FAILURES else 0


if __name__ == "__main__":
    sys.exit(main())
