#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""归属（定向下发）的单测：不依赖运行中的网关。

覆盖三条规则：
  1. 没设归属 = 公共，所有设备都看得到（老数据必须是这个行为）
  2. 设了归属 = 只有那台设备看得到
  3. 清空归属 = 回到公共
"""

import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from app.storage import Storage  # noqa: E402


class TmpStorage(Storage):
    """把根目录指到临时目录，别碰真实 storage。"""

    def __init__(self, root: str) -> None:
        super().__init__()
        self._root = Path(root)

    @property
    def root(self) -> Path:
        return self._root


def main() -> int:
    fails = []

    def ck(name, ok):
        print(("  PASS  " if ok else "  FAIL  ") + name)
        if not ok:
            fails.append(name)

    with tempfile.TemporaryDirectory() as td:
        st = TmpStorage(td)
        st.init()

        # 1) 没有 assignments.json 时：全部可见（老数据不能断档）
        ck("默认无归属 = 公共", st.get_assign("packs", "p1") == "")
        ck("默认课表 = 公共", st.get_assign("schedule") == "")
        ck("默认可见", st.visible_to("packs", "p1", "devA"))

        # 2) 指定给 devA
        ck("写归属", st.set_assign("packs", "p1", "devA"))
        ck("devA 可见", st.visible_to("packs", "p1", "devA"))
        ck("devB 不可见", not st.visible_to("packs", "p1", "devB"))
        ck(
            "过滤清单",
            st.filter_visible("packs", ["p1", "p2"], "devB") == ["p2"],
        )

        # 3) 课表只有一个归属位
        st.set_assign("schedule", "", "devA")
        ck("课表指定 devA", st.get_assign("schedule") == "devA")
        ck("课表 devB 不可见", not st.visible_to("schedule", "", "devB"))

        # 4) 清空 = 回到公共
        st.set_assign("packs", "p1", "")
        ck("清空后回到公共", st.visible_to("packs", "p1", "devB"))
        ck("清空后不残留", "p1" not in st.read_assignments()["packs"])

        # 5) 归属落盘 → 新实例读得到
        st.set_assign("books", "b1", "devC")
        st2 = TmpStorage(td)
        ck("归属已落盘", st2.get_assign("books", "b1") == "devC")

    print()
    print("RESULT:", "ALL PASS" if not fails else ("FAILED: " + ", ".join(fails)))
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())