# -*- coding: utf-8 -*-
"""
app/storage.py —— 文件型存储（设备档案 / 配额账本 / 课表 / 学科包 / 电子书 / 缓存）。

契约：REBUILD-SPEC §2。

铁律：
- 全部数据落在 `settings.storage_root` 下（TF 卡铁律在云端的对应物）。
- 所有 JSON / 二进制写入都是**原子写**（临时文件 + os.replace）。
- 读坏了返回默认值，**不炸**（网关不能因为一个坏文件起不来）。
- 进程内 `threading.Lock` 保护读改写。
"""

from __future__ import annotations

import json
import shutil
import os
import secrets
import threading
import hmac
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

from app.config import settings

DEVICES_FILE = "devices.json"
QUOTA_FILE = "quota.json"
SETTINGS_FILE = "settings.json"
SCHEDULE_REL = "schedules/latest.json"
MAX_DEVICES = 64   # 设备档案条数上限（登记接口无鉴权，防伪造设备撑爆文件）


def _now_iso() -> str:
    """UTC ISO8601（秒级，带时区），例：2026-12-04T09:30:00+00:00。"""
    return datetime.now(timezone.utc).replace(microsecond=0).isoformat()


def _read_json(path: Path, default: Any) -> Any:
    """读 JSON；文件不存在 / 读失败 / 解析失败 → 返回默认值。"""
    try:
        raw = path.read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError):
        return default
    try:
        return json.loads(raw)
    except json.JSONDecodeError:
        return default


def _atomic_write(path: Path, data: bytes) -> bool:
    """原子写：先写同目录临时文件，再 os.replace 覆盖。

    临时文件名**必须唯一**：固定名（<name>.tmp）时，两个线程同时写同一个文件
    会交错，os.replace 可能把半截 JSON 发布出去 —— read_devices() 读失败返回 {}
    → 所有设备档案瞬间全丢。
    """
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_name(
            "%s.%d.%d.tmp" % (path.name, os.getpid(), threading.get_ident())
        )
        tmp.write_bytes(data)
        os.replace(tmp, path)
        return True
    except OSError:
        return False


def _write_json(path: Path, data: Any) -> bool:
    try:
        blob = json.dumps(data, ensure_ascii=False, indent=2).encode("utf-8")
    except (TypeError, ValueError):
        return False
    return _atomic_write(path, blob)


ASSIGNMENTS_FILE = "assignments.json"

class Storage:
    """存储门面。所有路径都从 `settings.storage_root` 派生。"""

    def __init__(self) -> None:
        self._lock = threading.RLock()

    # ------------------------------------------------------------ 路径
    @property
    def root(self) -> Path:
        """存储根目录（配置热改后跟着变）。"""
        return settings.storage_root

    @property
    def packs_dir(self) -> Path:
        return self.root / "packs"

    @property
    def books_dir(self) -> Path:
        return self.root / "books"

    @property
    def review_dir(self) -> Path:
        """复习卡留档目录（每周原文+卡片，给月度/学期综合用；不下发设备）。"""
        return self.root / "review"

    @property
    def schedules_dir(self) -> Path:
        return self.root / "schedules"

    @property
    def cache_dir(self) -> Path:
        return self.root / "cache"

    @property
    def tts_cache_dir(self) -> Path:
        """TTS 音频缓存目录（`*.wav`）。"""
        return self.cache_dir / "tts"

    @property
    def ota_dir(self) -> Path:
        """固件升级包目录（`fw_<ver>.bin` + manifest.json）。"""
        return self.root / "ota"

    @property
    def devices_path(self) -> Path:
        return self.root / DEVICES_FILE

    @property
    def quota_path(self) -> Path:
        return self.root / QUOTA_FILE

    @property
    def settings_path(self) -> Path:
        return self.root / SETTINGS_FILE

    @property
    def schedule_path(self) -> Path:
        return self.root / SCHEDULE_REL

    # ------------------------------------------------------------ 初始化
    def init(self) -> None:
        """建目录（幂等）。"""
        with self._lock:
            for path in (
                self.root,
                self.packs_dir,
                self.books_dir,
                self.review_dir,
                self.schedules_dir,
                self.cache_dir,
                self.tts_cache_dir,
                self.ota_dir,
            ):
                try:
                    path.mkdir(parents=True, exist_ok=True)
                except OSError as exc:
                    print(f"[storage] 建目录失败 {path}：{exc}")

    # ------------------------------------------------------------ 设备档案
    def read_devices(self) -> Dict[str, Dict[str, Any]]:
        """全部设备档案：`{device_id: {...}}`。"""
        data = _read_json(self.devices_path, {})
        return data if isinstance(data, dict) else {}

    def write_devices(self, devices: Dict[str, Dict[str, Any]]) -> bool:
        """覆盖写设备档案。"""
        return _write_json(self.devices_path, devices or {})

    def update_devices(self, mutator) -> bool:
        """**原子**的读-改-写设备档案（mutator 在锁内拿到整份档案改）。

        为什么要专门一个方法：设备心跳（touch_device）与管理台解绑/轮换密钥
        可能同时到达 —— 各读一份、各改一份、各写一份，**后写的覆盖先写的**
        → 刚解绑的设备又被写回来。
        """
        with self._lock:
            devices = self.read_devices()
            mutator(devices)
            return self.write_devices(devices)

    def get_device(self, device_id: str) -> Optional[Dict[str, Any]]:
        """取单个设备档案（没有则 None）。"""
        device = self.read_devices().get(str(device_id))
        return device if isinstance(device, dict) else None

    def register_device(
        self, device_id: str, proof: str = "", force: bool = False
    ) -> Tuple[str, bool, bool]:
        """登记设备，签发密钥。

        返回 `(device_secret_hex, created, refused)`：
        - 新设备 → 生成 32 字节密钥，`created=True`；
        - 已登记且 **proof 对得上** → 返回同一份密钥，`created=False`；
        - 已登记但 proof 不对 → **拒绝**（`refused=True`，**不回吐密钥**）。

        为什么要 proof：登记接口是**无鉴权**的（设备开机自报身份）。
        以前「已登记就回吐密钥」等于**任何知道 device_id 的人都能拿到设备密钥**
        → 可完整冒充该设备签名调用云端接口（读课表/学科包、耗配额、请求推固件）。
        device_id 形如 esp32s3_<mac8>，可枚举。
        proof 是设备侧持有的引导密钥对 device_id 的 HMAC —— 只有真设备算得出来，
        且明文引导密钥**从不离开设备**（只发 HMAC 结果）。
        """
        device_id = str(device_id or "").strip()
        if not device_id:
            return "", False, True
        proof = str(proof or "").strip()
        with self._lock:
            devices = self.read_devices()
            existing = devices.get(device_id)
            if isinstance(existing, dict) and existing.get("device_secret_hex"):
                # force：管理员通道（管理台里的「模拟设备」）可以无条件取密钥。
                if force:
                    return str(existing["device_secret_hex"]), False, False
                stored_proof = str(existing.get("register_proof") or "")
                # 没有存 proof（老设备档案）或 proof 不匹配 → 一律不回吐密钥。
                if not stored_proof or not proof:
                    return "", False, True
                if not hmac.compare_digest(stored_proof, proof):
                    return "", False, True
                return str(existing["device_secret_hex"]), False, False
            now = _now_iso()
            secret_hex = secrets.token_bytes(32).hex()
            # 设备总数上限：登记接口无鉴权，不限量的话伪造设备能把 devices.json
            # 撑爆（每登记一个就整份重写一次 → O(N²) 写放大）。
            if len(devices) >= MAX_DEVICES and not force:
                return "", False, True
            devices[device_id] = {
                "device_id": device_id,
                "device_secret_hex": secret_hex,
                "register_proof": proof,
                "registered_at": now,
                "last_seen": now,
                "city": (existing or {}).get("city", "") if isinstance(existing, dict) else "",
            }
            self.write_devices(devices)
            return secret_hex, True, False

    def set_device_name(self, device_id: str, name: str) -> bool:
        """给设备起个人看得懂的名字（管理台显示用；空串 = 清掉）。

        名字只影响显示，不参与鉴权 —— 设备身份始终是 `device_id`。
        """
        if not self.get_device(device_id):
            return False
        name = (name or "").strip()
        if len(name) > 32:
            name = name[:32]

        def _mut(devices: Dict[str, Dict[str, Any]]) -> bool:
            dev = devices.get(device_id)
            if dev is None:
                return False
            if name:
                dev["name"] = name
            else:
                dev.pop("name", None)
            return True

        return self.update_devices(_mut)

    def set_device_flag(self, device_id: str, key: str, value: bool = True) -> bool:
        """给设备写一个布尔标记（如 resync 重新下发）。"""
        if not self.get_device(device_id):
            return False

        def _mut(devices: Dict[str, Dict[str, Any]]) -> bool:
            dev = devices.get(device_id)
            if dev is None:
                return False
            if value:
                dev[key] = True
            else:
                dev.pop(key, None)
            return True

        return self.update_devices(_mut)

    def take_device_flag(self, device_id: str, key: str) -> bool:
        """读取并清除标记（一次性消费）。"""
        hit = {"value": False}

        def _mut(devices: Dict[str, Dict[str, Any]]) -> bool:
            dev = devices.get(device_id)
            if dev is None:
                return False
            hit["value"] = bool(dev.get(key))
            dev.pop(key, None)
            return True

        self.update_devices(_mut)
        return hit["value"]

    def get_device_dl_state(self, device_id: str) -> Dict[str, Dict[str, Any]]:
        """设备侧「内容下发节流」状态：rel_path -> {sha, ts, n}（没有则空）。"""
        dev = self.get_device(device_id) or {}
        state = dev.get("dl")
        return state if isinstance(state, dict) else {}

    def set_device_dl_state(
        self, device_id: str, state: Dict[str, Dict[str, Any]]
    ) -> bool:
        """覆盖设备侧「内容下发节流」状态。"""

        def _mut(devices: Dict[str, Dict[str, Any]]) -> bool:
            dev = devices.get(device_id)
            if dev is None:
                return False
            dev["dl"] = state
            return True

        return self.update_devices(_mut)

    def touch_device(self, device_id: str) -> bool:
        """更新设备的 `last_seen`（设备不存在则 False）。"""
        device_id = str(device_id or "").strip()
        if not device_id:
            return False
        with self._lock:
            devices = self.read_devices()
            device = devices.get(device_id)
            if not isinstance(device, dict):
                return False
            device["last_seen"] = _now_iso()
            devices[device_id] = device
            return self.write_devices(devices)

    def set_device_clock(self, device_id: str, clock: Dict[str, Any]) -> bool:
        """记录设备上报的墙钟副本（设备不存在 → False）。

        **不校准设备，也不改服务端时钟**（05 §5.3：只是对账用的副本）。
        """
        device_id = str(device_id or "").strip()
        if not device_id:
            return False
        with self._lock:
            devices = self.read_devices()
            device = devices.get(device_id)
            if not isinstance(device, dict):
                return False
            record = dict(clock or {})
            record["updated_at"] = _now_iso()
            device["clock"] = record
            devices[device_id] = device
            return self.write_devices(devices)

    # ------------------------------------------------------------ 配额账本
    def read_quota(self) -> Dict[str, Dict[str, Any]]:
        """配额账本：`{device_id: {date, used_count, charged_sessions, device_reported_remaining}}`。"""
        data = _read_json(self.quota_path, {})
        return data if isinstance(data, dict) else {}

    def write_quota(self, ledger: Dict[str, Dict[str, Any]]) -> bool:
        """覆盖写配额账本。"""
        return _write_json(self.quota_path, ledger or {})

    def update_quota(self, mutator) -> bool:
        """**原子**的读-改-写配额账本（mutator 在锁内拿到整本账改）。

        没有它的话：两台设备同时扣配额时各读一份各改一份 → 后写的覆盖先写的
        → **配额少扣**（学生能超额用深度导学）。
        """
        with self._lock:
            ledger = self.read_quota() or {}
            mutator(ledger)
            return self.write_quota(ledger)

    # ------------------------------------------------------------ 课表
    def read_schedule(self) -> Optional[Dict[str, Any]]:
        """读课表（`schedules/latest.json`）；没有则 None。"""
        data = _read_json(self.schedule_path, None)
        return data if isinstance(data, dict) else None

    def write_schedule(self, schedule: Dict[str, Any]) -> bool:
        """写课表到 `schedules/latest.json`（覆盖前留一份 .bak）。

        留备份是因为课表是**人工/AI 解析**出来的，删了没有别的地方能还原；
        写坏一次就等于丢一次。
        """
        try:
            if self.schedule_path.is_file():
                bak = self.schedule_path.with_suffix(".json.bak")
                bak.write_bytes(self.schedule_path.read_bytes())
        except OSError as exc:
            print(f"[storage] 课表备份失败（继续写）：{exc}")
        return _write_json(self.schedule_path, schedule or {})

    @staticmethod
    def normalize_schedule_days(days: Any) -> Dict[str, Any]:
        """把 `days` 的键统一成**数字星期**（"1"~"7"，周一=1 … 周日=7）。

        为什么必须转：固件按 `weekday` 数字串去 `days` 里查
        （`ui_data_parse_schedule()` → `snprintf(key, "%d", weekday)`），
        而服务端解析出来的课表键是**中文**（"周一"）—— 键对不上，
        固件永远查不到当天的课，首页那块就永远不显示。

        这里两种都收：数字键原样保留，中文键（周一~周日/星期一~星期日/
        礼拜一~礼拜日）翻成数字。认不出来的键丢掉 —— 留着只会让固件查不到。
        """
        if not isinstance(days, dict):
            return {}
        cn = {
            "周一": "1", "星期一": "1", "礼拜一": "1", "周1": "1", "一": "1",
            "周二": "2", "星期二": "2", "礼拜二": "2", "周2": "2", "二": "2",
            "周三": "3", "星期三": "3", "礼拜三": "3", "周3": "3", "三": "3",
            "周四": "4", "星期四": "4", "礼拜四": "4", "周4": "4", "四": "4",
            "周五": "5", "星期五": "5", "礼拜五": "5", "周5": "5", "五": "5",
            "周六": "6", "星期六": "6", "礼拜六": "6", "周6": "6", "六": "6",
            "周日": "7", "星期日": "7", "星期天": "7", "礼拜日": "7", "礼拜天": "7", "周7": "7",
            "天": "7", "日": "7",
        }
        out: Dict[str, Any] = {}
        for key, val in (days or {}).items():
            k = str(key).strip()
            if not k:
                continue
            if k.isdigit() and 1 <= int(k) <= 7:
                out[k] = val
                continue
            mapped = cn.get(k)
            if mapped is None:
                continue
            out[mapped] = val
        return out

    # ------------------------------------------------------------ 学科包 / 电子书
    def list_pack_ids(self) -> List[str]:
        """已打包的学科包 id（目录名，升序）。"""
        return self._list_child_dirs(self.packs_dir)

    def delete_pack(self, pack_id: str) -> bool:
        """删掉一个学科包（`packs/<pack_id>/` 整个目录）。

        管理台的「已打包学科包」列表用它删包。
        返回 True 表示目录本来就在、且已删掉。

        安全：只删 `packs/` 下面的一层目录，pack_id 里有斜杠或 .. 直接拒
        （与 `delete_book()` 同一套口径）。
        """
        name = str(pack_id).strip()
        if not name or "/" in name or "\\" in name or name in (".", ".."):
            return False
        d = self.packs_dir / name
        try:
            if not d.is_dir():
                return False
            shutil.rmtree(d)
            self.set_assign("packs", name, "")
            try:
                (self.review_dir / (name + ".json")).unlink()
            except OSError:
                pass
            return True
        except OSError:
            return False

    def list_pack_infos(self) -> List[Dict[str, Any]]:
        """已打包学科包的清单（给管理台列表用）。

        名字从 `meta.json` 的 `name` 取（目录名只是编号，用户看不懂）；
        卡片数也从 meta 取；字节数是目录里所有文件加起来。
        """
        out: List[Dict[str, Any]] = []
        for pid in self.list_pack_ids():
            meta = _read_json(self.packs_dir / pid / "meta.json", {})
            if not isinstance(meta, dict):
                meta = {}
            total = 0
            try:
                for f in (self.packs_dir / pid).iterdir():
                    if f.is_file():
                        total += f.stat().st_size
            except OSError:
                pass
            item = {
                "pack_id": pid,
                "name": str(meta.get("name") or pid),
                "card_count": int(meta.get("card_count") or 0),
                "key_type": str(meta.get("key_type") or ""),
                "bytes": total,
                "assigned_to": self.get_assign("packs", pid),
            }
            review = self.read_review_item(pid)
            if isinstance(review, dict):
                item["subject"] = str(review.get("subject") or "")
                item["kind"] = str(review.get("kind") or "")
                item["review_date"] = str(review.get("date") or "")
                item["sources"] = list(review.get("sources") or [])
            out.append(item)
        return out

    # ------------------------------------------------------------ 复习卡留档
    def read_review_item(self, pack_id: str) -> Optional[Dict[str, Any]]:
        """读一份复习卡留档（`review/<pack_id>.json`）；没有返回 None。"""
        data = _read_json(self.review_dir / (str(pack_id) + ".json"), None)
        return data if isinstance(data, dict) else None

    def write_review_item(self, pack_id: str, data: Dict[str, Any]) -> bool:
        return _write_json(self.review_dir / (str(pack_id) + ".json"), data or {})

    def list_review_items(self, kind: str = "", subject: str = "") -> List[Dict[str, Any]]:
        """列出留档（可按 kind / subject 过滤），按 date 升序。"""
        out: List[Dict[str, Any]] = []
        try:
            files = sorted(self.review_dir.glob("*.json"))
        except OSError:
            return []
        for path in files:
            item = _read_json(path, None)
            if not isinstance(item, dict):
                continue
            if kind and item.get("kind") != kind:
                continue
            if subject and item.get("subject") != subject:
                continue
            out.append(item)
        out.sort(key=lambda x: (str(x.get("date") or ""), str(x.get("pack_id") or "")))
        return out

    def list_book_ids(self) -> List[str]:
        """已入库的电子书 id（目录名，升序）。"""
        return self._list_child_dirs(self.books_dir)

    def list_book_files(self, book_id: str) -> List[str]:
        """某本书的全部文件名（排序）。

        正文 .txt **和配套目录 .toc 都要下发** —— 固件书架靠同名 .toc
        重建章节（doc/07 §2.2），只给 .txt 的话书能列出来、章节是空的。
        """
        d = self.books_dir / book_id
        try:
            if not d.is_dir():
                return []
            return sorted(p.name for p in d.iterdir() if p.is_file())
        except OSError:
            return []

    @staticmethod
    def _list_child_dirs(base: Path) -> List[str]:
        try:
            if not base.is_dir():
                return []
            return sorted(p.name for p in base.iterdir() if p.is_dir())
        except OSError:
            return []

    def list_pack_files(self, pack_id: str) -> List[str]:
        """列出学科包目录下的文件（排序）。

        设备端要把整个包（meta.json / index.idx / cards.enc）都拉到 TF 卡上，
        只给 meta.json 的话，卡片永远解密不出来。
        """
        d = self.packs_dir / pack_id
        try:
            return sorted(p.name for p in d.iterdir() if p.is_file())
        except OSError:
            return []

    def write_pack_file(self, pack_id: str, filename: str, data) -> bool:
        """写学科包文件：`packs/<pack_id>/<filename>`。"""
        return _atomic_write(self.packs_dir / str(pack_id) / str(filename), _as_bytes(data))

    def read_pack_file(self, pack_id: str, filename: str) -> bytes:
        """读学科包文件；不存在抛 FileNotFoundError。"""
        return (self.packs_dir / str(pack_id) / str(filename)).read_bytes()

    def write_book_file(self, book_id: str, filename: str, data) -> bool:
        """写电子书文件：`books/<book_id>/<filename>`（bytes 或 str 都收）。"""
        return _atomic_write(self.books_dir / str(book_id) / str(filename), _as_bytes(data))

    def read_book_file(self, book_id: str, filename: str) -> bytes:
        """读电子书文件；不存在抛 FileNotFoundError。"""
        return (self.books_dir / str(book_id) / str(filename)).read_bytes()


    def delete_book(self, book_id: str) -> bool:
        """删掉一本书（`books/<book_id>/` 整个目录）。

        管理台的「已上传书籍」列表用它删书。
        返回 True 表示目录本来就在、且已删掉。

        安全：只删 `books/` 下面的一层目录，book_id 里有斜杠或 .. 直接拒。
        """
        name = str(book_id).strip()
        if not name or "/" in name or "\\" in name or name in (".", ".."):
            return False
        d = self.books_dir / name
        try:
            if not d.is_dir():
                return False
            shutil.rmtree(d)
            self.set_assign("books", name, "")
            return True
        except OSError:
            return False

    # ------------------------------------------------------------ 城市（服务端权威源）
    # ------------------------------------------------------------ 归属（定向下发）
    #
    # 一份内容（学科包 / 电子书 / 课表）可以指定只发给某一台设备：
    #   assignments.json = {"packs": {pid: dev_id}, "books": {bid: dev_id}, "schedule": dev_id}
    # **字段缺失或空串 = 公共**：所有设备都下发（管理台不选设备就是这种）。
    # 放在单独文件里而不是塞进各内容目录，是为了改归属不必重写内容、也不必重建包。
    @property
    def assignments_path(self) -> Path:
        return self.root / ASSIGNMENTS_FILE

    def read_assignments(self) -> Dict[str, Any]:
        data = _read_json(self.assignments_path, {})
        if not isinstance(data, dict):
            return {}
        out: Dict[str, Any] = {"packs": {}, "books": {}, "schedule": ""}
        for kind in ("packs", "books"):
            sub = data.get(kind)
            if isinstance(sub, dict):
                out[kind] = {str(k): str(v or "") for k, v in sub.items()}
        sch = data.get("schedule")
        out["schedule"] = str(sch) if isinstance(sch, str) else ""
        return out

    def write_assignments(self, data: Dict[str, Any]) -> bool:
        return _write_json(self.assignments_path, data or {})

    def get_assign(self, kind: str, key: str = "") -> str:
        """取归属设备编号；空串表示公共（发给所有设备）。"""
        data = self.read_assignments()
        if kind == "schedule":
            return data.get("schedule", "")
        return (data.get(kind) or {}).get(key, "")

    def set_assign(self, kind: str, key: str, device_id: str) -> bool:
        """设置归属；device_id 为空即恢复成公共。"""
        with self._lock:
            data = self.read_assignments()
            device_id = (device_id or "").strip()
            if kind == "schedule":
                data["schedule"] = device_id
            elif kind in ("packs", "books"):
                sub = data.get(kind) or {}
                if device_id:
                    sub[key] = device_id
                else:
                    sub.pop(key, None)
                data[kind] = sub
            else:
                return False
            return self.write_assignments(data)

    def visible_to(self, kind: str, key: str, device_id: str) -> bool:
        """这份内容该不该发给这台设备。"""
        owner = self.get_assign(kind, key)
        return (not owner) or (owner == device_id)

    def filter_visible(self, kind: str, keys: List[str], device_id: str) -> List[str]:
        """按归属过滤 id 清单（顺序保持）。"""
        data = self.read_assignments()
        table = data.get(kind) or {}
        out = []
        for k in keys:
            owner = table.get(k, "")
            if (not owner) or (owner == device_id):
                out.append(k)
        return out

    def read_settings(self) -> Dict[str, Any]:
        """读 `settings.json`（城市表等）。"""
        data = _read_json(self.settings_path, {})
        return data if isinstance(data, dict) else {}

    def write_settings(self, data: Dict[str, Any]) -> bool:
        """写 `settings.json`。"""
        return _write_json(self.settings_path, data or {})

    def get_city(self, device_id: str) -> str:
        """取某设备上报的城市（没有则空串）。"""
        cities = self.read_settings().get("cities")
        if not isinstance(cities, dict):
            cities = {
                k: v for k, v in self.read_settings().items()
                if isinstance(v, str) and k != "cities"
            }
        return str(cities.get(str(device_id)) or "")

    def set_city(self, device_id: str, city: str) -> bool:
        """记录设备城市到服务端权威表 `settings.json` 的 `cities` 里。"""
        device_id = str(device_id or "").strip()
        city = str(city or "").strip()
        if not device_id or not city:
            return False
        with self._lock:
            data = self.read_settings()
            cities = data.get("cities")
            if not isinstance(cities, dict):
                cities = {}
            cities[device_id] = city
            data["cities"] = cities
            return self.write_settings(data)

    # ------------------------------------------------------------ 城市行政区划码（L-4b）
    def get_city_code(self, device_id: str) -> str:
        """取某设备上报的城市**行政区划码**（没有则空串）。

        与 `cities` 表**分开存**：`cities` 是人可读的城市名（老数据也在这），
        `city_codes` 是机器用的码（可能为空 —— 老固件不上报码）。
        """
        codes = self.read_settings().get("city_codes")
        if not isinstance(codes, dict):
            return ""
        return str(codes.get(str(device_id)) or "")

    def set_city_code(self, device_id: str, code: str) -> bool:
        """记录设备的城市行政区划码到 `settings.json` 的 `city_codes` 里。

        **空码不清除已有码**（与 `city` 语义一致：没上报不等于清掉）。
        """
        device_id = str(device_id or "").strip()
        code = str(code or "").strip()
        if not device_id or not code:
            return False
        with self._lock:
            data = self.read_settings()
            codes = data.get("city_codes")
            if not isinstance(codes, dict):
                codes = {}
            codes[device_id] = code
            data["city_codes"] = codes
            return self.write_settings(data)


def _as_bytes(data) -> bytes:
    if isinstance(data, (bytes, bytearray)):
        return bytes(data)
    if isinstance(data, str):
        return data.encode("utf-8")
    return str(data).encode("utf-8")


_STORAGE: Optional[Storage] = None
_STORAGE_LOCK = threading.Lock()


def get_storage() -> Storage:
    """进程级单例（首次调用时建目录）。"""
    global _STORAGE
    if _STORAGE is None:
        with _STORAGE_LOCK:
            if _STORAGE is None:
                storage = Storage()
                storage.init()
                _STORAGE = storage
    return _STORAGE
