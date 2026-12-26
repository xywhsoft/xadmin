"""Build a Windows xAdmin ZIP from an explicitly selected Git revision."""

import argparse
import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath
import re
import sqlite3
import stat
import subprocess
import sys
import tempfile
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

from release_seed import SEED_SQL, seed_database

ROOT = Path(__file__).resolve().parents[1]
MANIFEST = 'tools/release-files.txt'
LOCK = 'tools/xs-runtime.lock.json'
CONFIG = 'tools/xs.release.json'
ERROR_PAGE = '.errors/404.html'
SHA256 = re.compile(r'[0-9a-f]{64}\Z')
WINDOWS_DEVICE = re.compile(r'(?i)(CON|PRN|AUX|NUL|COM[1-9¹²³]|LPT[1-9¹²³])(?:\..*)?\Z')
COMMIT = re.compile(r'[0-9a-f]{40}\Z')
DEFAULT_FILES = {
    'data/install/options/attachment.json': 'data/options/attachment.json',
    'data/install/options/example.json': 'data/options/example.json',
    'data/install/options/global.json': 'data/options/global.json',
    'data/install/forms/demo_form.json': 'data/forms/demo_form.json',
    'data/install/forms/field_types.json': 'data/forms/field_types.json',
    CONFIG: 'xs.json',
}
# Never allow data/ as a general source directory. Only the exact installer
# inputs in REQUIRED may come from there; runtime defaults are generated below.
SOURCE_DIRS = frozenset({
    'content', 'docs', 'include', 'modules', 'page', 'plugin',
    'plugin_sdk', 'route_http', 'site', 'src', 'template', 'wwwroot',
})
REQUIRED = frozenset({
    'README.md', 'main.c', 'route.h', 'xs.exe', LOCK, SEED_SQL,
    'data/install/identity.example.json', 'docs/data-layout.md', 'tools/migrate_data_layout.py', 'tools/content_pack.py',
    'includes/.gitkeep', 'librarys/.gitkeep',
    'page/install.html', f'wwwroot/{ERROR_PAGE}', 'wwwroot/layui/layui.js', *DEFAULT_FILES,
})


def git(root, *args, data=None):
    # Do not let env-provided Git directories, worktrees or replacement refs
    # select different repository objects than the explicit root and commit.
    env = {key: val for key, val in os.environ.items() if not key.upper().startswith('GIT_')}
    env.update(GIT_NO_REPLACE_OBJECTS='1', GIT_OPTIONAL_LOCKS='0')
    result = subprocess.run(['git', '-C', str(root), *args], input=data, env=env,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=90)
    if result.returncode:
        raise ValueError(f'git {args[0]} in {root}: {result.stderr.decode(errors="replace").strip()}')
    return result.stdout


def revision(root, ref):
    commit = git(root, 'rev-parse', '--verify', '--end-of-options', ref + '^{commit}').decode('ascii').strip()
    if not COMMIT.fullmatch(commit):
        raise ValueError('expected a full Git commit ID')
    return commit


def worktree_file(root, name):
    """Read one known path without following symlinks or Windows junctions."""
    path = root
    parts = name.split('/')
    for index, part in enumerate(parts):
        path = path / part
        info = path.lstat()
        reparse = getattr(info, 'st_file_attributes', 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT
        valid = stat.S_ISREG(info.st_mode) if index == len(parts) - 1 else stat.S_ISDIR(info.st_mode)
        if reparse or not valid:
            raise ValueError(f'not a regular release input: {name}')
    return path.read_bytes()


def manifest_paths(raw):
    paths = []
    seen = set()
    for line in raw.decode('utf-8-sig').splitlines():
        if not line or line.startswith('#'):
            continue
        path = PurePosixPath(line)
        if (line != path.as_posix() or path.is_absolute() or
                any(not p or p in ('.', '..') or p.endswith((' ', '.')) or
                    re.search(r'[\\:*?"<>|\x00-\x1f]', p) or WINDOWS_DEVICE.fullmatch(p)
                    for p in line.split('/'))):
            raise ValueError(f'invalid release path: {line!r}')
        if line not in REQUIRED and (len(path.parts) < 2 or path.parts[0] not in SOURCE_DIRS):
            raise ValueError(f'not a release source path: {line}')
        if (line not in REQUIRED and (any(p.startswith('.') for p in path.parts) or
                path.suffix.lower() in {'.db', '.sqlite', '.sqlite3', '.dmp', '.dump', '.bak', '.log',
                                        '.tmp', '.zip', '.7z', '.exe', '.dll', '.key', '.pem', '.pfx'} or
                re.search(r'(?i)\.(?:db|sqlite3?)-(?:wal|shm|journal)\Z', line))):
            raise ValueError(f'not a distributable source asset: {line}')
        if line.casefold() in seen:
            raise ValueError(f'duplicate Windows release path: {line}')
        seen.add(line.casefold())
        paths.append(line)
    if missing := REQUIRED.difference(paths):
        raise ValueError(f'missing required paths in release allowlist: {", ".join(sorted(missing))}')
    for name in paths:
        if any(parent.as_posix().casefold() in seen for parent in PurePosixPath(name).parents):
            raise ValueError(f'release path has a parent that is also a file: {name}')
    return sorted(paths)


def commit_files(root, commit, paths):
    tree = {}
    for entry in git(root, 'ls-tree', '-r', '-z', commit).split(b'\0'):
        if entry:
            meta, name = entry.split(b'\t', 1)
            tree[name] = meta.split()
    objects = []
    for name in paths:
        entry = tree.get(name.encode('utf-8'))
        if entry is None:
            raise ValueError(f'release input {name} is not in commit {commit}')
        mode, kind, oid = entry
        if mode not in (b'100644', b'100755') or kind != b'blob':
            raise ValueError(f'release input is not a regular Git blob: {name}')
        objects.append(oid)
    stream = io.BytesIO(git(root, 'cat-file', '--batch', data=b'\n'.join(objects) + b'\n'))
    for name, oid in zip(paths, objects):
        header = stream.readline().split()
        if len(header) != 3 or header[:2] != [oid, b'blob']:
            raise ValueError(f'could not read release input: {name}')
        size = int(header[2])
        data = stream.read(size)
        if len(data) != size or stream.read(1) != b'\n':
            raise ValueError(f'truncated Git blob: {name}')
        yield name, data


def release_payload(root, commit=None):
    if commit is None:
        names = manifest_paths(worktree_file(root, MANIFEST))
        files = dict((name, worktree_file(root, name)) for name in names)
    else:
        raw = dict(commit_files(root, commit, [MANIFEST]))[MANIFEST]
        files = dict(commit_files(root, commit, manifest_paths(raw)))
    for source, dest in DEFAULT_FILES.items():
        files[dest] = files[source]
    validate_defaults(files)
    return files


def validate_defaults(files):
    config = json.loads(files['xs.json'])
    service_keys = {'enabled', 'class', 'name', 'ip', 'port', 'recv_limit', 'body_limit', 'host_default'}
    host = {'enabled': True, 'name': 'xadmin', 'path': 'wwwroot', 'devlang': 'c',
            'devfile': 'main.c', 'dev_inc': 'includes', 'dev_lib': 'librarys',
            'static': {'deny_dotfiles': True, 'error_pages': {'404': ERROR_PAGE},
                       'headers': {'Cache-Control': 'no-cache'}}}
    services = config.get('services') if isinstance(config, dict) and set(config) == {'services'} else None
    if not isinstance(services, list) or len(services) != 1 or not isinstance(services[0], dict):
        raise ValueError(f'{CONFIG} must define a single loopback HTTP service')
    service = services[0]
    if (set(service) != service_keys or service['ip'] != '127.0.0.1' or service['class'] != 'http' or
            service['enabled'] is not True or service['host_default'] != host):
        raise ValueError(f'{CONFIG} must use loopback and only the bundled application paths')

    options = json.loads(files['data/options/global.json'])
    values = {item['name']: item.get('value') for section in options['classList'] for item in section['options']}
    for name in ('cp_url', 'siteUrl', 'mail_enabled', 'mail_from_email', 'mail_reply_to',
                 'smtp_username', 'smtp_password', 'admin_log_auto_cleanup'):
        if values.get(name):
            raise ValueError(f'data/install/options/global.json must not set {name} in a clean release')


def write_zip(stream, files):
    # Stable order, timestamp and permissions; no checkout metadata in the ZIP.
    with ZipFile(stream, 'w', compression=ZIP_DEFLATED, compresslevel=9) as archive:
        for path, data in sorted(files.items()):
            record = ZipInfo(path, date_time=(1980, 1, 1, 0, 0, 0))
            record.create_system = 3
            record.external_attr = (0o100755 if path == 'xs.exe' else 0o100644) << 16
            archive.writestr(record, data, compress_type=ZIP_DEFLATED, compresslevel=9)


def isolated_environment(temp):
    """Keep Windows system execution support, not caller config or credentials."""
    names = {'SYSTEMROOT', 'WINDIR', 'SYSTEMDRIVE', 'NUMBER_OF_PROCESSORS',
             'PROCESSOR_ARCHITECTURE', 'PROCESSOR_ARCHITEW6432', 'PROCESSOR_IDENTIFIER'}
    env = {key: val for key, val in os.environ.items() if key.upper() in names}
    if os.name == 'nt':
        system = Path(env.get('SYSTEMROOT', r'C:\Windows'))
        env['COMSPEC'] = str(system / 'System32/cmd.exe')
        env['PATHEXT'] = '.COM;.EXE;.BAT;.CMD'
        env['PATH'] = os.pathsep.join(map(str, (system / 'System32', system,
                                               system / 'System32/WindowsPowerShell/v1.0')))
    else:
        env['PATH'] = os.defpath
    home, tmp = temp / 'home', temp / 'tmp'
    for folder in (home, tmp, home / 'appdata', home / 'localappdata'):
        folder.mkdir(parents=True, exist_ok=True)
    for key in ('HOME', 'USERPROFILE'):
        env[key] = str(home)
    for key in ('TMP', 'TEMP', 'TMPDIR'):
        env[key] = str(tmp)
    env['APPDATA'] = str(home / 'appdata')
    env['LOCALAPPDATA'] = str(home / 'localappdata')
    return env


def verify_runtime(root, xserver, env):
    lock = json.loads((root / LOCK).read_bytes())
    if (not isinstance(lock, dict) or lock.get('schema') != 1 or lock.get('artifact') != 'xs.exe' or
            lock.get('platform') != 'windows-x64' or lock.get('xserver_working_tree') is not False or
            not all(isinstance(lock.get(k), str) for k in ('sha256', 'xrt_source_lock_sha256', 'xserver_commit', 'version_banner')) or
            not SHA256.fullmatch(lock['sha256']) or not SHA256.fullmatch(lock['xrt_source_lock_sha256']) or
            not COMMIT.fullmatch(lock['xserver_commit'])):
        raise ValueError('invalid Windows x64 runtime lock')
    commit = lock['xserver_commit']
    if hashlib.sha256((root / 'xs.exe').read_bytes()).hexdigest() != lock['sha256']:
        raise ValueError('xs.exe SHA-256 differs from the runtime lock')
    source_lock = git(xserver, 'show', f'{commit}:lib/xrt_sources.lock.json')
    if hashlib.sha256(source_lock).hexdigest() != lock['xrt_source_lock_sha256']:
        raise ValueError('the XRT source lock differs from the pinned SDK provenance')
    if os.name != 'nt':
        raise ValueError('the locked Windows x64 runtime must be verified on Windows')
    banner = subprocess.check_output([str(root / 'xs.exe'), '--version'], cwd=root, env=env,
                                     encoding='utf-8', timeout=20).strip()
    # XS uses git --short (variable width) or an explicit 7-40 digit build revision.
    revision = re.match(r'\[xs\] XServer \S+ \(commit ([0-9a-f]{7,40}),', banner)
    if banner != lock['version_banner'] or not revision or not commit.startswith(revision[1]):
        raise ValueError('xs.exe version/extension banner differs from the clean runtime lock')
    if '[xs] XRT memory debug: on' in banner.splitlines():
        raise ValueError('xsd memory debug builds cannot be packaged as xs.exe')
    print(f'PASS xs.exe and XRT source lock at {commit}', flush=True)
    return commit


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--revision', default='HEAD', help='Git commit/ref to package (default: HEAD)')
    parser.add_argument('--xserver-source', type=Path, default=ROOT.parent / 'xserver')
    parser.add_argument('--output', type=Path, help='new ZIP path (default: dist/xadmin-<commit>-windows-x64.zip)')
    args = parser.parse_args()
    try:
        commit = revision(ROOT, args.revision)
        files = release_payload(ROOT, commit)
        seed_database(files[SEED_SQL])
        with tempfile.TemporaryDirectory(prefix='xap-') as temp:
            temp = Path(temp)
            isolated = temp / 'runtime'
            (isolated / 'tools').mkdir(parents=True)
            for path in ('xs.exe', LOCK):
                (isolated / path).write_bytes(files[path])
            verify_runtime(isolated, args.xserver_source.resolve(), isolated_environment(temp))
        output = args.output or ROOT / 'dist' / f'xadmin-{commit[:12]}-windows-x64.zip'
        output.parent.mkdir(parents=True, exist_ok=True)
        with output.open('xb') as stream:
            try:
                write_zip(stream, files)
            except BaseException:
                stream.close()
                output.unlink()
                raise
        print(f'PASS packaged Git revision {commit}: {output.resolve()}')
    except (OSError, ValueError, KeyError, TypeError, sqlite3.Error, subprocess.SubprocessError) as exc:
        print(f'FAIL release package: {exc}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
