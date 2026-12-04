# abbot 恢复说明

本目录由 2026-12-03 的数据恢复作业生成。

- `firmware/` ← GitHub 仓库 `abbot-firmware`（**仍在开发中，非最终代码**）
- `server/` ← 从 PC 盘 carve 找回的 FastAPI 后台服务（`app/` 包 + `web/` 页面 + `tests/` + `tools/`）

**8 个后端模块是空的**（config / security / storage / weather / device_bridge / pack_builder / router_ai / speech_engine），
全盘没有第二份副本 → 需从本地备份补齐，或按 `app/main.py` 的调用面重写。

详细清单见 `/mnt/openclaw/docs/services/abbot.md`。
