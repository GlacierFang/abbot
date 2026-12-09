#!/usr/bin/env python3
"""生成固件内置城市库: data/cities.json -> src/data/city_db_data.c

为什么要有这个脚本:
    城市库是**要长期持有的静态数据**（顶层口径: 需要长期持有的静态数据打包进固件 Flash,
    不做"每次联网去服务端拉"）。固件仓必须自包含 —— CI / 别的机器上不一定有
    skills/little-prince/ 那份源数据, 所以仓内 vendor 一份 JSON 当**源**, 由本脚本生成
    编译进固件的 C 表。JSON 是源, 生成的 .c 是产物 —— 两者都入库, 谁都能重跑核对。

为什么生成 C 表而不是把 23KB JSON 原样塞进 Flash:
    1. 体积: **字符串池 + 偏移表**比 JSON 文本小一大截（实测数字见文件头）;
    2. 运行时零解析: 设备端不跑 JSON parser, 不吃堆内存, 查一次是查表;
    3. 编译期就把脏数据挡掉（缺字段/重码/坐标越界直接报错退出）;
    4. 表里只放**偏移**（uint16）而不是指针 —— 省掉每个指针 4 字节 + 一条重定位记录,
       这是本模块最占 Flash 的两块开销。

数据来源与许可（归属信息不能丢）:
    - 行政区划骨架: npm 包 `china-division` 2.7.0 —— MIT License;
    - 坐标: GeoNames 的 CN / TW / HK / MO dump —— CC BY 4.0（须署名 GeoNames）;
    - 一次性构建, 运行时零查询。详见 data/README.md。

用法:
    python3 tools/gen_city_db.py          # 生成并覆盖 src/data/city_db_data.c
    python3 tools/gen_city_db.py --check  # 只校验产物与源是否一致（CI 用）
"""
from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC = ROOT / "data" / "cities.json"
OUT = ROOT / "src" / "data" / "city_db_data.c"

GEO_NAMES_URL = "https://download.geonames.org/export/dump/"
CHINA_DIVISION = "npm china-division 2.7.0 (MIT License)"


def c_escape(s: str) -> str:
    """把字符串转成 C 字符串字面量的内容部分（不含引号）。"""
    out = []
    for ch in s:
        if ch == "\\":
            out.append("\\\\")
        elif ch == '"':
            out.append('\\"')
        else:
            out.append(ch)
    return "".join(out)


def fixed(v: float) -> int:
    """经纬度定点化: x10000 取整（源数据本来就是 4 位小数, 无损）。"""
    return int(round(float(v) * 10000))


def load():
    raw = SRC.read_bytes()
    sha = hashlib.sha256(raw).hexdigest()
    data = json.loads(raw.decode("utf-8"))
    return data, sha


def validate(data) -> int:
    """编译期挡脏数据 —— 生成前必须全部通过。"""
    if not isinstance(data, list) or not data:
        raise SystemExit("cities.json 顶层必须是非空 list")
    seen = {}
    total = 0
    for p in data:
        for key in ("province", "code", "cities"):
            if key not in p:
                raise SystemExit("省级对象缺字段: %s" % key)
        cities = p["cities"]
        if not isinstance(cities, list) or not cities:
            raise SystemExit("省 %s 的 cities 为空" % p["province"])
        for c in cities:
            for key in ("id", "name", "lat", "lon"):
                if key not in c or c[key] in (None, ""):
                    raise SystemExit("省 %s 的城市缺字段: %s" % (p["province"], key))
            lat = float(c["lat"])
            lon = float(c["lon"])
            if not (-90.0 <= lat <= 90.0) or not (-180.0 <= lon <= 180.0):
                raise SystemExit("坐标越界: %s %s" % (c["name"], c["id"]))
            if c["id"] in seen:
                raise SystemExit("城市码重复: %s（%s 与 %s）" % (c["id"], seen[c["id"]], c["name"]))
            seen[c["id"]] = c["name"]
            total += 1
    print("校验通过: %d 省 / %d 城, 城市码无重复" % (len(data), total))
    return total


def render(data, sha: str) -> str:
    """生成 C 源: 一个字符串池 + 两张偏移表。"""
    pool = []          # [(text, offset)]
    blob = bytearray()
    offsets = {}

    def put(key: str, text: str) -> int:
        off = len(blob)
        blob.extend(text.encode("utf-8"))
        blob.append(0)
        offsets[key] = off
        return off

    province_rows = []
    first = 0
    for pi, p in enumerate(data):
        pname = put("p%d" % pi, p["province"])
        pcode = put("pc%d" % pi, p["code"])
        province_rows.append((pname, pcode, first, len(p["cities"])))
        first += len(p["cities"])

    city_rows = []
    for pi, p in enumerate(data):
        for ci, c in enumerate(p["cities"]):
            cname = put("c%d_%d" % (pi, ci), c["name"])
            ccode = put("cc%d_%d" % (pi, ci), c["id"])
            city_rows.append((cname, ccode, fixed(c["lat"]), fixed(c["lon"])))

    lines = []
    add = lines.append
    add("/*")
    add(" * city_db_data.c —— **生成产物, 请勿手改**")
    add(" *")
    add(" * 由 tools/gen_city_db.py 从 data/cities.json 生成:")
    add(" *     python3 tools/gen_city_db.py")
    add(" *     python3 tools/gen_city_db.py --check   # 只校验是否与源一致")
    add(" *")
    add(" * 数据来源与许可（归属信息随数据一起走, 不能丢）:")
    add(" *     - 行政区划骨架: %s" % CHINA_DIVISION)
    add(" *     - 坐标: GeoNames CN/TW/HK/MO dump, %s —— CC BY 4.0 (须署名 GeoNames)" % GEO_NAMES_URL)
    add(" *     - 一次性构建, 运行时零查询。")
    add(" *   源文件: data/cities.json")
    add(" *   sha256: %s" % sha)
    add(" *")
    add(" * 布局（Flash 省地方案）:")
    add(" *     - **字符串池** city_db_string_pool: 全部中文名与码, 各以 NUL 结尾;")
    add(" *     - 两张表里只存 **uint16 偏移**, 不存指针 —— 省掉每个指针 4 字节")
    add(" *       外加一条重定位记录（这是本模块最占 Flash 的两块开销）;")
    add(" *     - 坐标用**定点数**（lat_e4 / lon_e4 = 实际值 x10000）—— 源数据本来就是")
    add(" *       4 位小数, 定下来无损, 又省掉 float 与浮点比较的不确定性。")
    add(" *")
    add(" * 城市码说明: 大陆条目 id 是**行政区划码**（直辖市 id == 省码, 如北京 \"11\";")
    add(" * 地级市是 4 位码, 如石家庄 \"1301\"）。**台湾省 22 个条目的 id 不是行政区划码**,")
    add(" * 是 GeoNames 侧配的第三方 id（形如 \"tw1665194\"）—— 数据保真, 照原样存,")
    add(" * 按码查得到的仍是对的城, 但**不能当行政区划码对外用**。")
    add(" */")
    add('#include "city_db.h"')
    add("")
    add("/* 字符串池: %d 字节（含每串的结尾 NUL） */" % len(blob))
    add("/* 池长度（供访问器做越界检查; 单独一个变量, 免得头文件跟着数据改） */")
    add("const unsigned int city_db_pool_size = %d;" % len(blob))
    add("")
    add("const char city_db_string_pool[] = {")
    # 池子按 24 字节一行排, 便于人眼核对
    step = 24
    for pos in range(0, len(blob), step):
        chunk = blob[pos:pos + step]
        add("    " + " ".join("0x%02x," % b for b in chunk))
    add("};")
    add("")
    add("const city_db_province_t city_db_province_table[CITY_DB_PROVINCE_COUNT] = {")
    for pname, pcode, fc, cc in province_rows:
        add("    { %d, %d, %d, %d }," % (pname, pcode, fc, cc))
    add("};")
    add("")
    add("const city_db_city_t city_db_city_table[CITY_DB_CITY_COUNT] = {")
    for cname, ccode, lat, lon in city_rows:
        add("    { %d, %d, %d, %d }," % (cname, ccode, lat, lon))
    add("};")
    add("")
    return "\n".join(lines)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true", help="只校验产物是否与源一致")
    args = ap.parse_args()

    if not SRC.exists():
        raise SystemExit("缺少源数据: %s" % SRC)
    data, sha = load()
    total = validate(data)
    text = render(data, sha)

    if args.check:
        if not OUT.exists():
            print("产物缺失: %s" % OUT)
            return 1
        if OUT.read_text(encoding="utf-8") != text:
            print("产物与源不一致 —— 请重跑: python3 tools/gen_city_db.py")
            return 1
        print("产物与源一致（sha256 %s）" % sha[:16])
        return 0

    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(text, encoding="utf-8")
    print("已生成 %s（%d 省 / %d 城, 源 sha256 %s）" % (OUT, len(data), total, sha[:16]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
