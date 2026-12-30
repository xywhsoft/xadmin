"""Verify and test an extracted xAdmin release without using deployment data."""

import argparse
from pathlib import Path
import shutil
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time
from zipfile import ZipFile

from package_release import (
    ROOT, commit_files, git, isolated_environment, release_payload, revision,
    verify_runtime, worktree_file, write_zip,
)
from release_seed import SEED_SQL, seed_database

RELEASE_TESTS = {
    'time_contract.py': ('--exe', 'xs.exe'),
    'audit_sdk.py': (),
    'smoke.py': ('--functional-only', '--skip-assets'),
    'install_wizard_e2e.py': (),
    'mainline_recovery_e2e.py': (),
    'probe_sched.py': (),
    'global_config_e2e.py': (),
    'identity_unit.py': (),
    'sms_unit.py': ('--skip-native',),  # The isolated gate has no third-party Python packages.
    'identity_e2e.py': (),
    'identity_application_e2e.py': (),
    'billing_e2e.py': (),
    'attachment_billing_e2e.py': (),
    'probe_notify.py': (),
    'content_parallel_e2e.py': (),
    'content_paid_e2e.py': (),
    'content_composition_e2e.py': (),
    'content_store_e2e.py': (),
    'content_model_e2e.py': (),
    'content_activation_e2e.py': (),
    'plugin_resource_e2e.py': (),
    'plugin_capability_e2e.py': (),
    'plugin_dynamic_group_e2e.py': (),
    'plugin_host_generation_e2e.py': (),
    'perfmon_lifecycle_e2e.py': (),
    'firewall_e2e.py': (),
    'filemanager_e2e.py': (),
    'comment_system_e2e.py': (),
    'standalone_page_e2e.py': (),
    'shared_404_e2e.py': (),
    'content_core_e2e.py': (),
    **{f'content_native_{name}_e2e.py': () for name in (
        'packs', 'all_packs', 'static', 'site', 'access', 'audit', 'category', 'comment',
        'form', 'media', 'metrics', 'redirect', 'related', 'revision', 'search',
        'sensitive', 'seo', 'sitemap', 'slug', 'taxonomy', 'transfer', 'workflow',
    )},
}
# Exact test-only inputs kept out of the distributable. Include all imports even
# for a partial run, since check files share helpers across the gate.
GATE_INPUTS = sorted({
    *(f'tests/{test}' for test in RELEASE_TESTS),
    'tests/write_regression.py', 'tests/probe_attachment.py', 'tests/mfa_e2e.py', 'tests/host.c', 'tests/plugin_dynamic_group_probe.c',
    'tests/identity_unit.c', 'tests/sms_unit.c',
    'tests/identity_delivery_host.c', 'tests/identity_oauth_host.c', 'tests/identity_management_host.c',
    'tests/plugins/billing-sdk/main.c', 'tests/plugins/billing-sdk/plugin.json',
    'tests/plugins/hello-sdk/config.defaults.json', 'tests/plugins/hello-sdk/config.schema.json',
    'tests/plugins/hello-sdk/inc/hello_extra.h', 'tests/plugins/hello-sdk/main.c',
    'tests/plugins/hello-sdk/option/runtime.json', 'tests/plugins/hello-sdk/page/admin.html',
    'tests/plugins/hello-sdk/plugin.json', 'tests/plugins/hello-sdk/src/hello_src_note.h',
    'tests/plugins/hello-sdk/static/hello.4f3a2b1c9d8e.css', 'tests/plugins/hello-sdk/static/hello.css',
    'tests/plugins/hello-sdk/static/hello.css.map', 'tests/plugins/hello-sdk/template/hello.tpl',
    'tools/release_seed.py',
})


def spare_port_pair():
    # These E2Es take a base port and also use its successor. Keep both bound
    # while selecting; release them immediately before starting the test.
    for _ in range(25):
        with socket.socket() as first, socket.socket() as second:
            first.bind(('127.0.0.1', 0))
            # Windows can assign the next ephemeral port to the readiness
            # client, making a probe of port + 1 connect to itself before XS binds.
            port = first.getsockname()[1] - 1
            if port < 1024:
                continue
            try:
                second.bind(('127.0.0.1', port))
            except OSError:
                continue
            return port
    raise ValueError('could not allocate two adjacent loopback test ports')


def check(args, temp, commit):
    files = release_payload(ROOT, commit)
    seed_database(files[SEED_SQL])
    archive_path = temp / 'xadmin.zip'
    with archive_path.open('xb') as stream:
        write_zip(stream, files)
    del files
    site = temp / 'release'
    # Extract only the freshly built allowlisted archive, never a user-supplied ZIP.
    with ZipFile(archive_path) as archive:
        archive.extractall(site)
    env = isolated_environment(temp)
    xserver = args.xserver_source.resolve()
    locked_commit = verify_runtime(site, xserver, env)
    if args.verify_only:
        return

    if commit is None:
        inputs = ((name, worktree_file(ROOT, name)) for name in GATE_INPUTS)
    else:
        inputs = commit_files(ROOT, commit, GATE_INPUTS)
    for name, data in inputs:
        target = site / name
        target.parent.mkdir(parents=True, exist_ok=True)
        with target.open('xb') as stream:
            stream.write(data)
    sdk_decl = temp / 'xrt_decl.h'
    sdk_decl.write_bytes(git(xserver, 'show', f'{locked_commit}:lib/xrt_decl.h'))

    # A few tests hash ROOT/data/db/main.db to prove non-mutation. Satisfy those
    # readers with a separate synthetic DB, never a file from the checkout.
    # smoke.fixture() creates each actual fixture independently from the SQL seed.
    database = site / 'data/db/main.db'
    database.parent.mkdir()
    seed_database((site / SEED_SQL).read_bytes(), database)
    env.update(XADMIN_TEST_HTTP_TIMEOUT='60', XADMIN_TEST_RUNTIME_ROOT=str(temp / 'sites'),
               PYTHONHASHSEED='0')
    tests = dict.fromkeys(args.test) if args.test else RELEASE_TESTS
    for test in tests:
        extra = RELEASE_TESTS[test]
        if test == 'audit_sdk.py':
            extra += ('--xrt-decl', str(sdk_decl))
        if test in {'smoke.py', 'install_wizard_e2e.py', 'global_config_e2e.py', 'identity_unit.py', 'sms_unit.py',
                    'identity_e2e.py', 'identity_application_e2e.py',
                    'billing_e2e.py', 'attachment_billing_e2e.py'}:
            extra += ('--port', str(spare_port_pair()))
        print(f'Running {test}', flush=True)
        subprocess.run([sys.executable, '-B', '-s', '-u', '-X', 'utf8', str(site / 'tests' / test), *extra],
                       cwd=site, env=env, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group()
    source.add_argument('--revision', default='HEAD', help='Git commit/ref to verify (default: HEAD)')
    source.add_argument('--worktree', action='store_true', help='test exact allowlisted files, including untracked inputs')
    parser.add_argument('--xserver-source', type=Path, default=ROOT.parent / 'xserver')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--verify-only', action='store_true', help='check snapshot, seed and locked runtime; do not start tests')
    mode.add_argument('--test', action='append', choices=RELEASE_TESTS, metavar='NAME',
                      help='run only this gate test (repeatable; not a complete gate)')
    parser.add_argument('--temp-root', type=Path, help='existing parent for the temporary workspace (use a short path on Windows)')
    parser.add_argument('--keep-workspace', action='store_true', help='retain the test workspace and logs for diagnosis')
    args = parser.parse_args()
    temp = None
    status = 0
    try:
        commit = None if args.worktree else revision(ROOT, args.revision)
        temp = Path(tempfile.mkdtemp(prefix='xag-', dir=args.temp_root)).resolve()
        print(f'Checking {commit or "explicit allowlisted worktree snapshot"}', flush=True)
        check(args, temp, commit)
    except (OSError, ValueError, KeyError, TypeError, sqlite3.Error, subprocess.SubprocessError) as exc:
        print(f'FAIL release gate: {exc}', file=sys.stderr)
        status = 1
    finally:
        if temp is not None:
            if args.keep_workspace:
                print(f'Gate workspace: {temp}', flush=True)
            else:
                # Windows process teardown can briefly hold a SQLite/log handle.
                for attempt in range(5):
                    try:
                        shutil.rmtree(temp)
                        break
                    except FileNotFoundError:
                        if not temp.exists():
                            break
                    except OSError as exc:
                        if attempt == 4:
                            print(f'FAIL cleaning temporary gate workspace {temp}: {exc}', file=sys.stderr)
                            status = 1
                    time.sleep(0.2)
    if status == 0 and not args.verify_only:
        print('PASS selected release tests' if args.test else 'PASS xAdmin release gate')
    return status


if __name__ == '__main__':
    raise SystemExit(main())
