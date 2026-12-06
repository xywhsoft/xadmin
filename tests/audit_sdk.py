# -*- coding: utf-8 -*-
"""Check the SDK injection contract against the locked xserver revision."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
BAN = re.compile(r'\b(xvo\w+|XVO_DT_\w+|XHTTPD_\w+|XA_Now|XA_TimeToStr|XA_Dict\w+|Dict_Key|xdict|'
                 r'xrtCopyStr|xrtMakeXIDS|xrtStrToI64|xrtPathGetExt|xrtStringifyJSON|xrtParseJSON\w*)\b')


def audit(xrt_decl):
    fail = []
    host = (ROOT / 'modules/plugin_host.h').read_text(encoding='utf-8')
    sdk = (ROOT / 'plugin_sdk/xs_plugin.h').read_text(encoding='utf-8')
    injected = dict(re.findall(r'\{"(\w+)",\s+\(const void\*\)(\w+)\}', host))
    sdk_funcs = set(re.findall(r'\b(\w+)\s*\(', sdk))
    contract = {n for n in injected if n.startswith('XAdmin_') or n in
                ('HttpReplyFormat', 'LoadPage', 'xsHttpReplyAuto', 'xsHttpReplyFormat',
                 'xsReqMethodID', 'xsReqQueryValue')}
    if not contract:
        fail.append('未找到 SDK 注入契约，检查门禁匹配规则')
    if undeclared := sorted(contract - sdk_funcs):
        fail.append(f'注入表函数未在 SDK 声明: {undeclared}')

    preset = set(re.findall(r'\bXRT_API\s+[\w\s*]+?\**\s*\b(\w+)\s*\(', xrt_decl))
    if not preset:
        fail.append('XRT 声明没有预置符号，检查门禁输入')
    if dupes := sorted(preset.intersection(injected)):
        fail.append(f'注入表与 xsCreateTCC 预置重复: {dupes}')

    for name in ('value_util.h', 'util.h'):
        if (ROOT / 'modules' / name).read_bytes() != (ROOT / 'plugin_sdk' / name).read_bytes():
            fail.append(f'modules/{name} 与 plugin_sdk/{name} 内容漂移')
    for name in ('xs_plugin.h', 'value_util.h', 'util.h'):
        if hits := sorted(set(BAN.findall((ROOT / 'plugin_sdk' / name).read_text(encoding='utf-8')))):
            fail.append(f'plugin_sdk/{name} 含 v1 方言符号: {hits}')

    if fail:
        print('AUDIT FAIL', file=sys.stderr)
        for message in fail:
            print(' -', message, file=sys.stderr)
        return 1
    print(f'AUDIT PASS: 注入项={len(injected)}（契约 {len(contract)}），共享头一致，方言残留清零')
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    choices = parser.add_mutually_exclusive_group()
    choices.add_argument('--xserver-source', type=Path, default=ROOT.parent / 'xserver',
                         help='Git repo with the locked xserver commit (default: sibling xserver)')
    choices.add_argument('--xrt-decl', type=Path, help='declaration header already read by the isolated gate')
    args = parser.parse_args()
    try:
        if args.xrt_decl is not None:
            header = args.xrt_decl.read_bytes()
        else:
            sys.path.insert(0, str(ROOT / 'tools'))
            from package_release import git

            lock = json.loads((ROOT / 'tools/xs-runtime.lock.json').read_bytes())
            commit = lock['xserver_commit']
            if not re.fullmatch(r'[0-9a-f]{40}', commit):
                raise ValueError('invalid xserver commit in runtime lock')
            source = args.xserver_source.resolve()
            src_lock = git(source, 'show', f'{commit}:lib/xrt_sources.lock.json')
            if hashlib.sha256(src_lock).hexdigest() != lock['xrt_source_lock_sha256']:
                raise ValueError('the XRT source lock differs from the pinned SDK provenance')
            header = git(source, 'show', f'{commit}:lib/xrt_decl.h')
        return audit(header.decode('utf-8-sig'))
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as exc:
        print(f'AUDIT FAIL: {exc}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
