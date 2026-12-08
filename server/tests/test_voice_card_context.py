# -*- coding: utf-8 -*-
"""
server/tests/test_voice_card_context.py —— F5-1 / F5-2 语音问答链路走查（服务端侧）。

走查发现并锁死三处真实缺陷（不是猜的，是两端代码字面对不上）：

1. 上下文判断大小写不匹配
   设备端发 context_page="CARD"（ui_router.cpp 的 ui_voice_enter("CARD", ...)），
   服务端判 context_page == "card" → 卡片分支一次都进不去。

2. 上下文正文取不到
   设备端 context 里只有 pack_id / card_id（id，没有正文），
   服务端读 context.get("question") → 永远空 → 卡片上下文与「答对没有」判定全废。
   → F8-2 的「答对记已学」在真实链路上从未触发过（代码写了，链路没通）。

3. 播报内容反了
   服务端 speech_text 填的是 transcript（学生刚说的话），
   而 _attach_audio() 拿 speech_text 去合成 TTS → 喇叭播出的是学生的提问，
   学生听不到答案。

本测试把 ASR 与模型打桩（不联网），验证：
  - 大写 CARD 现在能进卡片分支；
  - 只带 id 也能反查到卡片正文；
  - 判对错（correct）标记按预期下发 / 不下发；
  - speech_text 是 AI 的回答而不是学生原话。

运行（从 abbot/ 目录）：
    PYTHONPATH=/mnt/openclaw/.openclaw/workspace/vendor:server python3 server/tests/test_voice_card_context.py
"""

import base64
import json
import shutil
import struct
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "server"))
sys.path.insert(0, "/mnt/openclaw/.openclaw/workspace/vendor")

from app import config as app_config  # noqa: E402
from app import router_ai  # noqa: E402

FAILURES = []
CHECKS = 0


def check(name, ok, detail=""):
    global CHECKS
    CHECKS += 1
    if ok:
        print("  PASS  " + name)
    else:
        print("  FAIL  " + name + (" — " + detail if detail else ""))
        FAILURES.append(name)


class FakeSpeech:
    """桩语音引擎：RMS 恒定（够响）、转写固定、合成不联网。"""

    def __init__(self, transcript="为什么周长是 22 厘米"):
        self.transcript = transcript
        self.synthesized = []

    def rms(self, pcm):
        return 5000.0

    def transcribe(self, pcm):
        return self.transcript

    def synthesize(self, text, cache_dir):
        self.synthesized.append(text)
        cache_dir = Path(cache_dir)
        cache_dir.mkdir(parents=True, exist_ok=True)
        out = cache_dir / "stub.wav"
        out.write_bytes(b"RIFFstub")
        return out


def loud_pcm(seconds=1.0):
    """16kHz / 16bit / Mono 的有声 PCM（振幅 8000）→ base64。"""
    n = int(16000 * seconds)
    raw = b"".join(struct.pack("<h", 8000 if i % 2 == 0 else -8000) for i in range(n))
    return base64.b64encode(raw).decode()


class FakeModel:
    """桩模型：记录 prompt，返回可控的模型输出。"""

    def __init__(self, output):
        self.output = output
        self.prompts = []

    def __call__(self, system_prompt, user_text, *a, **kw):
        self.prompts.append(user_text)
        return self.output


def install_stubs(model, speech):
    router_ai.get_speech_engine = lambda: speech
    # 只拦**最底层的 _call_model** —— _call_model_judge（剥 JSON、读 correct、
    # 判不出就当没答对）那套解析逻辑是本块要验的东西，不能一起桩掉。
    # 桩要保持**实例方法**语义（_call_model_judge 内部是 self._call_model(...)）。
    router_ai.Router._call_model = (
        lambda self, system_prompt, user_text, *a, **kw: model(system_prompt, user_text, *a, **kw)
    )


def main():
    print("=== F5-1 / F5-2 语音问答链路走查（服务端侧）===")

    tmp = Path(tempfile.mkdtemp(prefix="abbot_voice_"))
    app_config.settings._raw.setdefault("storage", {})["root"] = str(tmp)

    src_pack = ROOT / "server" / "storage" / "packs" / "zb_m7_math"
    dst_pack = tmp / "packs" / "zb_m7_math"
    dst_pack.parent.mkdir(parents=True, exist_ok=True)
    have_pack = src_pack.is_dir()
    if have_pack:
        shutil.copytree(src_pack, dst_pack)
    else:
        print("  （找不到 demo 学科包，反查用例将跳过）")

    router = router_ai.Router()
    pcm = loud_pcm()

    print("")
    print("--- 1) 缺陷 1：context_page 大小写 ---")
    speech = FakeSpeech()
    model = FakeModel(json.dumps({"correct": True, "answer": "因为两边分别是 4 和 9。"}))
    install_stubs(model, speech)

    res = router.voice(
        "dev_f5",
        {
            "context_page": "CARD",
            "context": {"pack_id": "zb_m7_math", "card_id": "c001"},
            "pcm_base64": pcm,
            "edu_stage": "JUNIOR",
            "enrollment_year": 2026,
        },
    )
    check("大写 CARD 也进卡片分支（结果带 correct 标记）", "correct" in res, str(list(res.keys())))
    check("correct 标记按模型判定下发为 true", res.get("correct") is True, str(res.get("correct")))

    print("")
    print("--- 2) 缺陷 2：只带 id 也要能取到卡片正文 ---")
    prompt = model.prompts[-1] if model.prompts else ""
    if have_pack:
        check("卡片题干进入了模型 prompt", "等腰三角形" in prompt, prompt[:200])
        check("标准答案进入了模型 prompt", "周长为9+9+4=22" in prompt, prompt[:300])
    else:
        check("（跳过：没有 demo 学科包可反查）", True)

    print("")
    print("--- 3) 缺陷 3：speech_text 必须是 AI 的回答 ---")
    check(
        "speech_text 是 AI 的回答，不是学生原话",
        res.get("speech_text") == "因为两边分别是 4 和 9。",
        repr(res.get("speech_text")),
    )
    check(
        "学生转写另存 transcript",
        res.get("transcript") == "为什么周长是 22 厘米",
        repr(res.get("transcript")),
    )
    check(
        "display_markdown 也是 AI 的回答",
        res.get("display_markdown") == "因为两边分别是 4 和 9。",
        repr(res.get("display_markdown")),
    )

    print("")
    print("--- 4) 反向用例：首页提问不该被当成卡片追问 ---")
    speech2 = FakeSpeech("今天天气怎么样")
    model2 = FakeModel("今天晴，22 度。")
    install_stubs(model2, speech2)
    res2 = router.voice(
        "dev_f5",
        {
            "context_page": "HOME",
            "context": {},
            "pcm_base64": pcm,
            "edu_stage": "JUNIOR",
            "enrollment_year": 2026,
        },
    )
    check("首页语音提问不带 correct 标记", "correct" not in res2, str(list(res2.keys())))
    check(
        "首页语音提问 speech_text 是 AI 回答",
        res2.get("speech_text") == "今天晴，22 度。",
        repr(res2.get("speech_text")),
    )

    print("")
    print("--- 5) 边界：反查不到那张卡 ---")
    speech3 = FakeSpeech("这道题怎么做")
    model3 = FakeModel(json.dumps({"correct": False, "answer": "先读题。"}))
    install_stubs(model3, speech3)
    res3 = router.voice(
        "dev_f5",
        {
            "context_page": "CARD",
            "context": {"pack_id": "zb_m7_math", "card_id": "不存在的卡"},
            "pcm_base64": pcm,
            "edu_stage": "JUNIOR",
            "enrollment_year": 2026,
        },
    )
    check(
        "查不到卡也照样返回结果（不崩）",
        isinstance(res3, dict) and bool(res3.get("display_markdown")),
        str(res3)[:120],
    )
    check(
        "查不到卡时 prompt 里没有别的卡的正文",
        "等腰三角形" not in (model3.prompts[-1] if model3.prompts else ""),
        (model3.prompts[-1] if model3.prompts else "")[:200],
    )

    print("")
    print("--- 6) 兼容：请求里直接带 question/answer ---")
    speech4 = FakeSpeech("我懂了")
    model4 = FakeModel(json.dumps({"correct": True, "answer": "很好。"}))
    install_stubs(model4, speech4)
    res4 = router.voice(
        "dev_f5",
        {
            "context_page": "card",
            "context": {"question": "直接带的题干", "answer": "直接带的答案"},
            "pcm_base64": pcm,
            "edu_stage": "JUNIOR",
            "enrollment_year": 2026,
        },
    )
    check("直接带 question 时正确识别为卡片追问", res4.get("correct") is True, str(res4.get("correct")))
    check(
        "直接带的题干进入 prompt",
        "直接带的题干" in (model4.prompts[-1] if model4.prompts else ""),
        (model4.prompts[-1] if model4.prompts else "")[:200],
    )

    print("")
    print("=== 结果：%d/%d 通过 ===" % (CHECKS - len(FAILURES), CHECKS))
    if FAILURES:
        print("失败项：")
        for f in FAILURES:
            print("  - " + f)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
