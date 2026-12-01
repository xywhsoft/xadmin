"""Verify the locked Windows runtime and run the xAdmin release gate."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]
RELEASE_TESTS = (
    'mainline_recovery_e2e.py',
    'plugin_resource_e2e.py',
    'plugin_dynamic_group_e2e.py',
    'content_core_e2e.py',
    'content_native_packs_e2e.py',
    'content_native_all_packs_e2e.py',
    'content_native_static_e2e.py',
    'content_native_site_e2e.py',
)


def verify_runtime(source):
    lock = json.loads((ROOT / 'tools/xs-runtime.lock.json').read_bytes())
    executable = ROOT / lock['artifact']
    if hashlib.sha256(executable.read_bytes()).hexdigest() != lock['sha256']:
        raise ValueError('xs.exe SHA-256 differs from the runtime lock')
    banner = subprocess.check_output([str(executable), '--version'], text=True).strip()
    if banner != lock['version_banner']:
        raise ValueError('xs.exe version and extension banner differs from the runtime lock')
    if lock['xserver_working_tree'] or lock['xserver_commit'][:7] not in banner:
        raise ValueError('the locked artifact lacks a clean xserver revision')
    source_lock = subprocess.check_output([
        'git', '-C', str(source), 'show', lock['xserver_commit'] + ':lib/xrt_sources.lock.json',
    ])
    if hashlib.sha256(source_lock).hexdigest() != lock['xrt_source_lock_sha256']:
        raise ValueError('the XRT source lock differs from the pinned SDK provenance')
    print(f'PASS xs.exe and XRT source lock at {lock["xserver_commit"]}', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--xserver-source', type=Path, default=ROOT.parent / 'xserver')
    parser.add_argument('--verify-only', action='store_true', help='Check artifact and source provenance only')
    args = parser.parse_args()
    try:
        verify_runtime(args.xserver_source.resolve())
        if not args.verify_only:
            environment = os.environ.copy()
            environment.setdefault('XADMIN_TEST_HTTP_TIMEOUT', '60')
            pack_tests = tuple(path.name for path in sorted((ROOT / 'tests').glob('content_native_*_e2e.py'))
                               if path.name not in RELEASE_TESTS)
            for test in RELEASE_TESTS + pack_tests:
                print(f'Running {test}', flush=True)
                subprocess.run([sys.executable, '-B', '-u', str(ROOT / 'tests' / test)], cwd=ROOT,
                               env=environment, check=True)
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        print(f'FAIL release gate: {exc}', file=sys.stderr)
        return 1
    if not args.verify_only:
        print('PASS xAdmin release gate')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
