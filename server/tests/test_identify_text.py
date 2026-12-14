#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""识物文本清洗的离线单测（不调模型）。"""
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from app.router_ai import _zh_only  # noqa: E402

fails = []
def ck(name, got, want):
    ok = got == want
    print(('  PASS  ' if ok else '  FAIL  ') + name + ('' if ok else '  got=%r want=%r' % (got, want)))
    if not ok:
        fails.append(name)

ck('去掉句尾英文', _zh_only('日本中小型犬种，忠实温顺 Originally bred for hunting'), '日本中小型犬种，忠实温顺')
ck('去掉下划线片段', _zh_only('日本小型犬种，原是 hunts_small_game'), '日本小型犬种，原是')
ck('中英混排保留中文', _zh_only('柴犬（Shiba Inu）日本犬种'), '柴犬日本犬种')
ck('纯中文原样', _zh_only('日本犬种，忠诚机敏'), '日本犬种，忠诚机敏')
ck('空串', _zh_only(''), '')
ck('全英文清空', _zh_only('Shiba Inu'), '')
ck('清掉空括号', _zh_only('柴犬（）日本'), '柴犬日本')

print()
print('RESULT:', 'ALL PASS' if not fails else ('FAILED: ' + ', '.join(fails)))
sys.exit(0 if not fails else 1)