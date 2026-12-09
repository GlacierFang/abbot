# 城市库数据（内置固件用）

## 这是什么

`cities.json` —— **省市两级城市静态库**，34 省（直辖市/自治区/特别行政区）+ 361 城，
每条带**行政区划码**与**经纬度**。

它被编译进固件 Flash（见 `src/data/city_db_data.c`），**设备端离线可查** ——
不需要联网、不需要服务端在线（顶层架构口径：需要长期持有的静态数据打包进固件 Flash）。

## 来源与许可（归属信息必须随数据一起走）

| 部分 | 来源 | 许可 |
|---|---|---|
| 行政区划骨架 | npm 包 `china-division` 2.7.0（31 省 + 342 地级市） | MIT License |
| 坐标 | GeoNames 的 CN / TW / HK / MO dump（<https://download.geonames.org/export/dump/>） | **CC BY 4.0（须署名 GeoNames）** |

一次性构建，运行时零查询。

## 文件校验

    sha256  801f550dd99efe5024b098b32bf94928e784cb2eeeeb1d3158dfa4b93579cfdc
    size    23112 字节

## 怎么更新

1. 换掉 `cities.json`（保持同样的结构）
2. 跑 `python3 tools/gen_city_db.py` —— 重新生成 `src/data/city_db_data.c`
3. 跑 `python3 tools/gen_city_db.py --check` —— 确认产物与源一致（CI 门禁会跑）
4. 若省/城数量变了，同步改 `include/city_db.h` 里的 `CITY_DB_PROVINCE_COUNT` /
   `CITY_DB_CITY_COUNT`（**不改会编译失败** —— 这是有意的护栏）

## 数据的两个已知事实

- **台湾省 22 个条目的 id 不是行政区划码**，是 GeoNames 侧配的第三方 id（形如 `tw1665194`）。
  照原样存（数据保真），按原样查也查得到，但**不能当行政区划码对外用**。
- 直辖市的**城市码 == 省码**（北京是 `11`），地级市是 4 位码（如石家庄 `1301`）。
