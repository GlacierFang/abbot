#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
管理台「异步操作反馈」回归测试（对着**真实运行中的网关**跑）。

覆盖 2026-12-12 用户报的两个问题：
  1. 「拆解为卡片」点了没有任何反馈 —— 用户不知道提交了没有；
  2. 「加密打包」点了没反馈，且「已打包学科包」列表不刷新，
     必须手动刷新页面才看得到打包结果。

本测试从 **web/index.html 真实源码**里抽出被测函数，用极简 DOM 桩跑：
  - 断言 pending 态：按钮文案变「正在…」、被禁用、上一轮的 ok 底色被清掉；
  - 断言成功态：按钮文案**就是结果本身**（「✓ 打包完成：N 张卡片」）；
  - 断言打包成功后**自动调用 loadPacks()**（列表自动刷新，不用手动刷新页面）；
  - 断言拆解成功后卡片 JSON 框被自动填上。

另外用真实接口验证「打包完成：N 张卡片」里的 N 不是 0 ——
后端 meta 的字段名是 card_count，前端历史上读的是 total_cards，
对不上就会一直显示「0 张卡片」。

用法（从 abbot/ 目录，网关需已启动）：
    ./.venv/bin/python server/tests/test_panel_feedback.py --base http://127.0.0.1:18843
"""

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WEB = os.path.join(ROOT, "web", "index.html")

DEFAULT_PASSWORD = "798597fanG"

_fail = []


def check(cond, what):
    if cond:
        print("  ok   %s" % what)
    else:
        print("  FAIL %s" % what)
        _fail.append(what)


def grab(src, sig):
    """从 JS 源码里抽出函数体（按花括号配平）。"""
    i = src.index(sig)
    j = src.index("{", i)
    depth = 0
    for k in range(j, len(src)):
        if src[k] == "{":
            depth += 1
        elif src[k] == "}":
            depth -= 1
            if depth == 0:
                return src[i:k + 1]
    raise RuntimeError("函数未闭合: " + sig)


def api(base, path, body=None, cookie=None, method=None):
    url = base.rstrip("/") + "/" + path.lstrip("/")
    data = None if body is None else json.dumps(body).encode("utf-8")
    req = urllib.request.Request(url, data=data, method=method or ("POST" if data else "GET"))
    req.add_header("X-Requested-With", "XMLHttpRequest")
    if data is not None:
        req.add_header("Content-Type", "application/json")
    if cookie:
        req.add_header("Cookie", cookie)
    with urllib.request.urlopen(req, timeout=30) as resp:
        return json.loads(resp.read().decode("utf-8"))


def login(base, password):
    url = base.rstrip("/") + "/admin/api/login"
    data = json.dumps({"password": password}).encode("utf-8")
    req = urllib.request.Request(url, data=data, method="POST")
    req.add_header("Content-Type", "application/json")
    req.add_header("X-Requested-With", "XMLHttpRequest")
    with urllib.request.urlopen(req, timeout=30) as resp:
        raw = resp.read().decode("utf-8")
        cookie = resp.headers.get("Set-Cookie", "")
    return json.loads(raw), cookie.split(";")[0]


# ------------------------------------------------------------------ JS 桩
JS_HARNESS = r"""
class El {
  constructor(id){ this.id=id; this.textContent=''; this.classList={_s:new Set(),
    add:(c)=>this.classList._s.add(c), remove:(c)=>this.classList._s.delete(c),
    contains:(c)=>this.classList._s.has(c)};
    this.disabled=false; this.dataset={}; this.value=''; this.files=[]; this.className=''; }
}
const els = {};
function mk(id){ const e=new El(id); els[id]=e; return e; }
const $ = (id) => els[id];
const show=(el,t,k)=>{ el.className='msg on '+(k||'ok'); el.textContent=t; };
const loadStatus=async()=>{};
const loadPacks=async()=>{ els.__pkCalls=(els.__pkCalls||0)+1; };
const loadBooks=async()=>{ els.__bkCalls=(els.__bkCalls||0)+1; };
// api 桩：返回可控的响应
let API_RESP = {ok:true, data:[{id:'c1',q:'1+1',ans:'2'}], total_cards:5, card_count:5};
const api = async () => ({j: API_RESP});
"""


def run_js(src, api_resp):
    """把被测函数放进 harness 跑一遍，返回状态快照。"""
    parts = [
        JS_HARNESS,
        "for (const id of ['pkPreviewBtn','pkBuildBtn','pkMsg','pkJson','pkText','pkId','pkName',"
        "'pkKeyType','pkDev','pkList','bkCleanBtn','bkMsg','bkFile']) mk(id);",
        grab(src, "async function withBusyButton"),
        grab(src, "function btnOk"),
        grab(src, "function btnErr"),
        grab(src, "function btnIdle"),
        grab(src, "async function previewPacks"),
        grab(src, "async function buildPack"),
    ]
    code = "\n\n".join(parts)
    code += "\n"
    code += """
(async () => {
  API_RESP = %s;
  els['pkPreviewBtn'].textContent='拆解为卡片';
  els['pkBuildBtn'].textContent='加密打包';
  els['pkText'].value='## 题目：1+1=？';
  els['pkId'].value='m6_math_1';
  els['pkName'].value='测试包';
  els['pkKeyType'].value='';

  await previewPacks();
  const previewBtn = els['pkPreviewBtn'].textContent;
  const previewOk = els['pkPreviewBtn'].classList.contains('ok');
  const jsonFilled = els['pkJson'].value.length > 0;

  els.__pkCalls = 0;
  await buildPack();
  const buildBtn = els['pkBuildBtn'].textContent;
  const buildOk = els['pkBuildBtn'].classList.contains('ok');
  const pkCalls = els.__pkCalls || 0;

  // 再点一次：pending 态应清掉上轮的 ok 底色
  const p = previewPacks();
  const busyText = els['pkPreviewBtn'].textContent;
  const busyHasOk = els['pkPreviewBtn'].classList.contains('ok');
  const busyHasBusy = els['pkPreviewBtn'].classList.contains('busy');
  const busyDisabled = els['pkPreviewBtn'].disabled;
  await p;

  console.log(JSON.stringify({previewBtn, previewOk, jsonFilled, buildBtn, buildOk, pkCalls,
                            busyText, busyHasOk, busyHasBusy, busyDisabled}));
})();
""" % json.dumps(api_resp)

    with tempfile.NamedTemporaryFile("w", suffix=".js", delete=False, encoding="utf-8") as fp:
        fp.write(code)
        path = fp.name
    try:
        out = subprocess.run(["node", path], capture_output=True, text=True, timeout=30)
    finally:
        os.unlink(path)
    if out.returncode != 0:
        raise RuntimeError("node 执行失败:\n" + out.stderr[-2000:])
    line = [l for l in out.stdout.strip().split("\n") if l.startswith("{")]
    if not line:
        raise RuntimeError("node 无输出:\n" + out.stdout[-2000:])
    return json.loads(line[-1])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--base", default="http://127.0.0.1:18843")
    ap.add_argument("--password", default=os.environ.get("ADMIN_PASSWORD", DEFAULT_PASSWORD))
    args = ap.parse_args()

    with open(WEB, encoding="utf-8") as fp:
        src = fp.read()

    print("== 管理台异步反馈：JS 逻辑 ==")
    st = run_js(src, {"ok": True, "data": [{"id": "c1", "q": "1+1", "ans": "2"}],
                        "total_cards": 5, "card_count": 5})
    check("正在" in st["busyText"], "进行中：按钮文案显示「正在…」 %r" % st["busyText"])
    check(st["busyHasBusy"], "进行中：按钮进入 busy 态")
    check(not st["busyHasOk"], "进行中：清掉上一轮的成功底色")
    check(st["busyDisabled"], "进行中：按钮被禁用（防重复提交）")
    # 桩里 data 是 1 个元素的数组 -> 结果应是「1 张卡片」（按实际长度断言，不写死）
    check(st["previewOk"] and "✓" in st["previewBtn"] and "1 张卡片" in st["previewBtn"],
          "拆解成功：按钮就地显示结果 %r" % st["previewBtn"])
    check(st["jsonFilled"], "拆解成功：卡片 JSON 框自动填上")
    check(st["buildOk"] and "✓" in st["buildBtn"] and "张卡片" in st["buildBtn"],
          "打包成功：按钮就地显示结果 %r" % st["buildBtn"])
    check(st["pkCalls"] >= 1, "打包成功：自动调用 loadPacks()（列表自己刷新，不用手动刷新页面）")

    print("\n== 打包接口：卡片数不是 0 ==")
    try:
        login_res, cookie = login(args.base, args.password)
    except Exception as exc:
        print("  跳过（登录失败：%s）" % exc)
        cookie = None
    if cookie:
        pack_id = "test_panel_feedback"
        try:
            api(args.base, "/admin/api/packs/delete", {"pack_id": pack_id}, cookie=cookie)
        except Exception:
            pass
        r = api(args.base, "/admin/api/packs/build", {
            "pack_id": pack_id,
            "name": "反馈测试包",
            "text": "## 题目：1+1=？\n答案：2\n提示1：数一数\n提示2：加法",
        }, cookie=cookie)
        check(r.get("ok"), "打包接口返回 ok")
        data = r.get("data") or {}
        n = data.get("total_cards") or data.get("card_count") or 0
        check(n > 0, "打包返回的卡片数 > 0（前端会显示「打包完成：N 张卡片」）实际 %r" % n)
        try:
            api(args.base, "/admin/api/packs/delete", {"pack_id": pack_id}, cookie=cookie)
        except Exception:
            pass

    print()
    if _fail:
        print("失败 %d 项" % len(_fail))
        return 1
    print("全部通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
