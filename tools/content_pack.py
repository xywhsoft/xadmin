"""Scaffold, validate, publish and stage xAdmin native capability packs."""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path, PureWindowsPath
import re
import sys
import tempfile
from urllib.parse import urljoin, urlsplit
from urllib.request import HTTPRedirectHandler, build_opener
from zipfile import BadZipFile, ZIP_DEFLATED, ZipFile, ZipInfo

MAX_PACK = 8 * 1024 * 1024
MAX_CATALOG = 1024 * 1024
MAX_TOTAL = 64 * 1024 * 1024


def require(condition, message):
    if not condition:
        raise ValueError(message)


def encoded(value):
    return (json.dumps(value, ensure_ascii=False, indent=2, sort_keys=True) + '\n').encode()


def digest(data):
    return hashlib.sha256(data).hexdigest()


def identifier(value):
    require(isinstance(value, str) and re.fullmatch(r'[a-z][a-z0-9_-]*(?:\.[a-z0-9_-]+)+', value)
            and len(value) <= 64 and not PureWindowsPath(value).is_reserved(), f'invalid pack ID {value!r}')
    return value


def safe_name(name):
    require(isinstance(name, str) and 0 < len(name) <= 144, 'invalid file name')
    for part in name.split('/'):
        require(re.fullmatch(r'[a-zA-Z0-9_][a-zA-Z0-9_.-]*', part)
                and not part.endswith('.') and not PureWindowsPath(part).is_reserved(), f'invalid file name {name}')
    return name


def metadata(pack):
    identifier(pack['packId'])
    require(re.fullmatch(r'[0-9]+\.[0-9]+\.[0-9]+(?:-[a-zA-Z0-9.-]+)?', pack['version'])
            and len(pack['version']) <= 48, 'expected major.minor.patch version')
    require(isinstance(pack['title'], str) and pack['title'].strip(), 'missing title')
    deps = pack.get('requires', {}).get('packs', [])
    require(isinstance(deps, list) and len(deps) <= 64, 'invalid dependencies')
    require(len({identifier(key) for key in deps}) == len(deps) and pack['packId'] not in deps,
            'duplicate or recursive dependency')
    row = {key: pack.get(key, '') for key in ('packId', 'title', 'version', 'description', 'author')}
    require(all(isinstance(v, str) and len(v) <= 2048 and '\0' not in v for v in row.values()), 'invalid metadata')
    row['requires'] = {'packs': deps}
    return row


def declared(pack):
    metadata(pack)
    native = pack['native']
    require(pack['formatVersion'] == 1 and native['version'] == 1, 'expected v1 native pack')
    require(pack.get('status', 'active') == 'active' and not pack.get('protection', {}).get('system'),
            'only active third-party packages can be published')
    require('storeSha256' not in pack, 'reserved store metadata')
    require(isinstance(native.get('order', 0), int), 'native.order must be an integer')
    require(isinstance(native.get('unityBuild', False), bool), 'native.unityBuild must be a boolean')
    names = {'pack.json'}
    for key in ('headers', 'sources', 'files', 'publicFiles'):
        files = native.get(key, [])
        require(isinstance(files, list), f'invalid native.{key}')
        names.update(safe_name(v) for v in files)
    for key in ('migrations', 'embed'):
        names.update(safe_name(v['file']) for v in native.get(key, []))
    for key in ('globalForm', 'instanceForm'):
        if key in pack.get('config', {}):
            names.add(safe_name(pack['config'][key]))
    for key in ('effects', 'hooks', 'symbols', 'patches', 'contracts'):
        if key in pack:
            names.add(safe_name(pack[key]))
    require(len(names) <= 256 and len({v.lower() for v in names}) == len(names), 'ambiguous or too many files')
    return names


def read_limited(stream, limit):
    data = stream.read(limit + 1)
    require(len(data) <= limit, 'input exceeds size limit')
    return data


def read_file(path, limit=MAX_PACK):
    with path.open('rb') as stream:
        return read_limited(stream, limit)


def build(path):
    root = path.resolve()
    manifest_path = (root / 'pack.json').resolve()
    require(manifest_path.is_relative_to(root), 'manifest outside package')
    manifest = read_file(manifest_path, MAX_CATALOG)
    pack = json.loads(manifest.decode('utf-8-sig'))
    buf = io.BytesIO()
    remaining = MAX_PACK
    with ZipFile(buf, 'w') as archive:
        for name in sorted(declared(pack)):
            file = (root / name).resolve()
            require(file.is_relative_to(root), f'file outside package {name}')
            data = encoded(pack) if name == 'pack.json' else read_file(file, remaining)
            remaining -= len(data)
            require(remaining >= 0, 'package too large')
            info = ZipInfo(name)
            info.create_system = 3
            info.external_attr = 0o100644 << 16
            archive.writestr(info, data, compress_type=ZIP_DEFLATED)
    data = buf.getvalue()
    require(len(data) <= MAX_PACK, 'archive too large')
    return pack, data


def unpack(data):
    with ZipFile(io.BytesIO(data)) as archive:
        files = archive.infolist()
        require(0 < len(files) <= 256 and sum(v.file_size for v in files) <= MAX_PACK, 'invalid archive size')
        names = {safe_name(v.filename) for v in files}
        require(len(names) == len(files) and 'pack.json' in names, 'invalid archive entries')
        payload = {name: archive.read(name) for name in names}
    pack = json.loads(payload['pack.json'].decode('utf-8-sig'))
    require(names == declared(pack), 'archive differs from declared files')
    return pack, payload


def archive_name(row):
    return f"{row['packId']}-{row['version']}.zip"


def validate(catalog):
    rows = catalog['packs']
    require(catalog['formatVersion'] == 1 and isinstance(rows, list) and len(rows) <= 128, 'invalid catalog')
    graph = {}
    for row in rows:
        require(re.fullmatch('[a-f0-9]{64}', row['sha256']) and row == dict(metadata(row), sha256=row['sha256']),
                'invalid catalog entry')
        key = row['packId']
        require(key not in graph, f'duplicate package {key}')
        graph[key] = row['requires']['packs']
    done = set()

    def visit(key, chain):
        if key in done or key not in graph:  # Other dependencies can be locally installed.
            return
        require(key not in chain, f'dependency cycle at {key}')
        for child in graph[key]:
            visit(child, chain | {key})
        done.add(key)

    for key in graph:
        visit(key, set())
    return rows


class DirectOnly(HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        raise ValueError('use direct HTTPS URLs without redirects')


def fetch(source, name, limit):
    if '://' not in source:
        path = Path(source)
        return read_file(path.parent / name if name else path, limit)
    url = urlsplit(source)
    require(url.scheme == 'https' and url.hostname and not url.username and not url.password
            and not url.fragment and not url.query, 'expected a direct HTTPS catalog URL')
    with build_opener(DirectOnly()).open(urljoin(source, name) if name else source, timeout=20) as response:
        return read_limited(response, limit)


def sync(source, expected, site):
    raw = fetch(source, '', MAX_CATALOG)
    require(digest(raw) == expected, 'catalog SHA-256 mismatch')
    rows = validate(json.loads(raw))
    store = site.resolve() / 'data/content-store'
    cache = store / 'cache'
    cache.mkdir(parents=True, exist_ok=True)
    remaining = MAX_TOTAL
    with tempfile.TemporaryDirectory(dir=store) as temp:
        staging = Path(temp)
        for row in rows:
            data = fetch(source, archive_name(row), min(remaining, MAX_PACK))
            require(digest(data) == row['sha256'], f"archive SHA-256 mismatch for {row['packId']}")
            pack, files = unpack(data)
            require(dict(metadata(pack), sha256=digest(data)) == row, 'manifest does not match catalog')
            remaining -= max(len(data), sum(map(len, files.values())))
            require(remaining >= 0, 'catalog payload too large')
            target = cache / row['sha256']
            if target.exists():
                present = {p.relative_to(target).as_posix() for p in target.rglob('*') if p.is_file()}
                require(present == set(files) and all(read_file(target / k) == v for k, v in files.items()),
                        f"local cache differs for {row['packId']}")
                continue
            folder = staging / row['sha256']
            for name, content in files.items():
                file = folder / name
                file.parent.mkdir(parents=True, exist_ok=True)
                file.write_bytes(content)
            folder.rename(target)
        snapshot = encoded(dict(formatVersion=1, sha256=expected, packs=rows))
        require(len(snapshot) <= MAX_CATALOG, 'catalog snapshot too large')
        (staging / 'catalog.json').write_bytes(snapshot)
        os.replace(staging / 'catalog.json', store / 'catalog.json')
    print(f'Verified {len(rows)} packages in {store}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='command', required=True)
    new = sub.add_parser('new')
    new.add_argument('pack_id', type=identifier)
    new.add_argument('--root', type=Path, default=Path.cwd())
    for action in ('check', 'build'):
        cmd = sub.add_parser(action)
        cmd.add_argument('directory', type=Path)
        if action == 'build':
            cmd.add_argument('--out', type=Path, required=True)
    catalog = sub.add_parser('catalog')
    catalog.add_argument('directory', type=Path)
    pull = sub.add_parser('sync')
    pull.add_argument('source')
    pull.add_argument('--sha256', required=True)
    pull.add_argument('--site', type=Path, required=True)
    args = parser.parse_args()
    if args.command == 'new':
        folder = args.root / args.pack_id
        folder.mkdir(parents=True)
        field = re.sub('[.-]', '_', args.pack_id)
        pack = dict(formatVersion=1, packId=args.pack_id, name=args.pack_id, title=args.pack_id,
                    description='', author='', version='0.1.0', requires=dict(packs=[]),
                    native=dict(version=1, order=1000, fields=[dict(name=field, title='Note', type='text')]))
        (folder / 'pack.json').write_bytes(encoded(pack))
        print(folder)
    elif args.command == 'sync':
        sync(args.source, args.sha256, args.site)
    elif args.command == 'catalog':
        rows = []
        for file in sorted(args.directory.glob('*.zip')):
            data = read_file(file)
            pack, _ = unpack(data)
            row = dict(metadata(pack), sha256=digest(data))
            require(file.name == archive_name(row), 'unexpected archive name')
            rows.append(row)
        catalog = dict(formatVersion=1, packs=rows)
        validate(catalog)
        data = encoded(catalog)
        require(len(data) <= MAX_CATALOG, 'catalog too large')
        (args.directory / 'catalog.json').write_bytes(data)
        print(digest(data), 'catalog.json')
    else:
        pack, data = build(args.directory)
        unpack(data)
        if args.command == 'build':
            args.out.mkdir(parents=True, exist_ok=True)
            target = args.out / archive_name(pack)
            require(not target.exists() or read_file(target) == data, 'version already built with different files')
            if not target.exists():
                target.write_bytes(data)
        print(digest(data), archive_name(pack))


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, TypeError, KeyError, AttributeError, BadZipFile, RuntimeError) as error:
        sys.exit(f'content pack error: {error}')
