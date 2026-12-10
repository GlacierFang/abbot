#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
server/tests/test_schedule_normalize.py —— 课表星期键归一化的自检。

为什么要有这个测试：
    固件按**数字星期**（"1"~"7"）去课表 `days` 里查当天的课，
    而 AI 解析出来的课表键是**中文**（"周一"）——
    键对不上，设备永远查不到，首页那块课表就永远不显示
    （用户反馈「课表一直没有正常显示」）。

覆盖：
1. 中文键（周一~周日 / 星期一~星期日 / 礼拜一~礼拜日）→ 数字键
2. 数字键原样保留
3. 认不出来的键丢掉（留着只会让固件查不到）
4. 非 dict 输入不炸

运行（从 abbot/ 目录）：
    PYTHONPATH=server python3 server/tests/test_schedule_normalize.py
"""

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "server"))

from app.storage import Storage  # noqa: E402

FAILURES = []
CHECKS = 0


def check(name: str, ok: bool, detail: str = "") -> None:
    global CHECKS
    CHECKS += 1
    if ok:
        print(f"  PASS  {name}")
    else:
        FAILURES.append(name)
        print(f"  FAIL  {name}" + (f" — {detail}" if detail else ""))


def main() -> int:
    norm = Storage.normalize_schedule_days

    # ① 中文键 → 数字键
    out = norm({"周一": [1], "周二": [2], "周三": [3], "周四": [4],
                "周五": [5], "周六": [6], "周日": [7]})
    check("中文星期键全部翻成数字键",
          out == {"1": [1], "2": [2], "3": [3], "4": [4],
                  "5": [5], "6": [6], "7": [7]},
          str(out))

    # ② 数字键原样保留
    out = norm({"1": ["a"], "7": ["b"]})
    check("数字键原样保留", out == {"1": ["a"], "7": ["b"]}, str(out))

    # ③ 认不出来的键丢掉（留着只会让固件查不到）
    out = norm({"周一": [1], "礼拜天": [2], " nonsense ": [3], "8": [4]})
    check("认不出来的键被丢掉", set(out.keys()) == {"1", "7"}, str(out))

    # ④ 非 dict / 空输入不炸
    check("None 输入返回空 dict", norm(None) == {}, str(norm(None)))
    check("列表输入返回空 dict", norm([1, 2]) == {}, str(norm([1, 2])))
    check("空 dict 返回空 dict", norm({}) == {}, "")

    # ⑤ 混合键：数字与中文共存时各自的映射都要对
    out = norm({"1": ["num"], "周二": ["cn"]})
    check("混合键各自映射正确", out == {"1": ["num"], "2": ["cn"]}, str(out))

    print()
    if FAILURES:
        print(f"RESULT: FAIL — {len(FAILURES)}/{CHECKS} 项未通过：")
        for f in FAILURES:
            print(f"  - {f}")
        return 1
    print(f"RESULT: ALL PASS — {CHECKS} 项检查通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
