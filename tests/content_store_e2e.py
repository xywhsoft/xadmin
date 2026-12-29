"""Verify the catalog, package cache, model locks and generation in an isolated site."""
import hashlib
import io
import json
from pathlib import Path
import subprocess
import sys
from unittest.mock import patch
from write_regression import db_transaction

from mainline_recovery_e2e import server, spare_port
from smoke import USER, PASSWORD, client_hash, fixture, request

TOOLS = Path(__file__).resolve().parents[1] / 'tools'
sys.path.insert(0, str(TOOLS))
import content_pack as packs


def cli(*args, ok=True):
    result = subprocess.run([sys.executable, '-B', '-X', 'utf8', TOOLS / 'content_pack.py', *args],
                            capture_output=True, encoding='utf-8')
    assert (result.returncode == 0) == ok, (args, result.stdout, result.stderr)
    return result.stdout.strip()


def stage(site, key='qa.note', version='0.1.0'):
    root = site / 'scratch' / version
    dist = root / 'dist'
    cli('new', key, '--root', root)
    source = root / key
    path = source / 'pack.json'
    pack = json.loads(path.read_bytes())
    pack['version'] = version
    pack['requires']['packs'] = ['content.like']
    path.write_bytes(packs.encoded(pack))
    (source / 'unlisted.txt').write_text('not part of the package')
    check = cli('check', source)
    assert cli('build', source, '--out', dist) == check
    assert cli('build', source, '--out', dist) == check
    zip_file = next(dist.glob('*.zip'))
    assert set(packs.unpack(zip_file.read_bytes())[1]) == {'pack.json'}
    digest = cli('catalog', dist).split()[0]
    catalog = dist / 'catalog.json'
    assert hashlib.sha256(catalog.read_bytes()).hexdigest() == digest
    cli('sync', catalog, '--sha256', digest, '--site', site)
    return catalog, digest, zip_file


def main():
    port = spare_port()
    site = fixture(port)
    catalog, digest, archive = stage(site)
    snapshot = site / 'data/content-store/catalog.json'
    initial = snapshot.read_bytes()
    cli('sync', catalog, '--sha256', '0' * 64, '--site', site, ok=False)
    cli('sync', 'http://example.invalid/catalog.json', '--sha256', digest, '--site', site, ok=False)
    with patch.object(packs, 'build_opener') as client:
        def fetch(url, timeout):
            assert timeout > 0 and url.startswith('https://store.invalid/test/')
            return io.BytesIO((catalog.parent / url.split('/')[-1]).read_bytes())
        client.return_value.open.side_effect = fetch
        packs.sync('https://store.invalid/test/catalog.json', digest, site)
        assert client.return_value.open.call_count == 2
    row = json.loads(initial)['packs'][0]
    try:
        packs.validate(dict(formatVersion=1, packs=[row, dict(row, packId='content.like', requires=dict(packs=['qa.note']))]))
    except ValueError as error:
        assert 'cycle' in str(error)
    else:
        raise AssertionError('dependency cycle accepted')
    archive.write_bytes(b'broken')
    cli('sync', catalog, '--sha256', digest, '--site', site, ok=False)
    assert snapshot.read_bytes() == initial
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def api(path, body=None, ok=True):
            code, _, raw = request(port, 'GET' if body is None else 'POST', '/admin/' + path, body, cookie)
            reply = json.loads(raw)
            assert code == 200 and reply.get('result') == ok, (path, code, reply)
            return reply.get('data') or reply

        row, = api('content/catalog')['packs']
        assert row['packId'] == 'qa.note'
        entry = dict(packId=row['packId'], sha256=row['sha256'], expectedSha256='')
        api('content/catalog/install', dict(entry, sha256='0' * 64), False)
        api('content/catalog/install', dict(entry, packId=row['packId'] + '\0other'), False)
        with db_transaction(site / 'data/db/main.db') as db:
            db.execute("CREATE TRIGGER skip_pack BEFORE INSERT ON content_pack BEGIN SELECT RAISE(IGNORE); END")
        try:
            api('content/catalog/install', entry, False)
            assert not any(item['packId'] == 'qa.note' for item in api('content/packs'))
        finally:
            with db_transaction(site / 'data/db/main.db') as db:
                db.execute('DROP TRIGGER skip_pack')
        api('content/catalog/install', entry)
        api('content/catalog/install', entry, False)
        local = {p['packId']: p for p in api('content/packs')}
        assert local['qa.note']['dependencies'] == ['content.like']
        assert local['qa.note']['storeSha256'] == row['sha256']
        required = dict(key='content.like', packVersion=local['content.like']['version'])
        note = dict(key='qa.note', packVersion=row['version'], packSha256=row['sha256'])
        spec = dict(xid='qa.catalog', title='Catalog', fields=[dict(name='title', type='text')])
        for caps in [[note], [required, dict(note, packSha256='')], [required, dict(note, packVersion='1.2.3')],
                     [dict(required, packVersion='stale')], [required, dict(key='qa.note')]]:
            invalid = dict(spec, capabilities=caps)
            api('content/save', invalid, False)
            assert api('content/advisor', invalid)['status'] == 'error'
        spec['capabilities'] = [required, note]
        saved = api('content/save', spec)
        generate = dict(xid=spec['xid'], expectedRevision=saved['revision'])
        api('content/generate', generate)
        api('plugin/enable', dict(name=spec['xid']))
        api('api/plugin/qa.catalog/save', dict(data=dict(title='Pack test', qa_note='hello')))
        stage(site, version='0.2.0')
        updated, = api('content/catalog')['packs']
        change = dict(entry, sha256=updated['sha256'], expectedSha256=row['sha256'])
        api('content/catalog/install', change)
        assert 'packVersion' in api('content/generate', generate, False)['message']
        assert b'Pack test' in request(port, 'GET', '/plugin/qa.catalog')[2]
        note.update(packVersion=updated['version'], packSha256=updated['sha256'])
        rev = api('content/save', dict(spec=spec, expectedRevision=saved['revision']))['revision']
        api('content/generate', dict(generate, expectedRevision=rev))
        api('plugin/reload', dict(name=spec['xid']))
        assert b'Pack test' in request(port, 'GET', '/plugin/qa.catalog')[2]
    print('PASS reproducible builds, verified catalog sync, registration, dependency locks and upgrade')


if __name__ == '__main__':
    main()
