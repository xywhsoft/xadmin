"""Load every shipped native capability in the same generated content plugin."""

from contextlib import closing
import hashlib
import json
from pathlib import Path
import shutil
import sqlite3

from mainline_recovery_e2e import server, spare_port
from smoke import PASSWORD, ROOT, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port)
    xid = 'qa.all_native_packs'
    plugin = site / 'plugin' / xid
    manifests = {p.parent.name: json.loads(p.read_bytes())
                 for p in sorted((ROOT / 'content/capability-pack').glob('*/pack.json'))}
    assert len(manifests) == 21 and all('native' in pack for pack in manifests.values())
    pack_root = site / 'content/capability-pack'
    legacy_root = site / 'capability-pack'
    legacy_root.mkdir()
    custom = legacy_root / 'qa.legacy_local'
    custom.mkdir()
    (custom / 'hooks.json').write_bytes(b'')
    (custom / 'pack.json').write_text(json.dumps({
        'formatVersion': 1, 'packId': custom.name, 'name': custom.name,
        'title': 'Local\0capability', 'version': '1.0.0', 'description': '本地\0说明', 'author': 'A\0B',
    }), encoding='utf-8')
    duplicate = legacy_root / 'old-category-copy'
    duplicate.mkdir()
    (duplicate / 'pack.json').write_text(json.dumps({
        'formatVersion': 1, 'packId': 'content.category', 'title': 'Outdated legacy copy',
    }), encoding='utf-8')
    capabilities = [{'key': key} for key in manifests]
    model = {'xid': xid, 'title': 'All native packs', 'policies': {'statusFlow': 'draft-review-published'},
             'fields': [{'name': 'title', 'type': 'text'}, {'name': 'content', 'type': 'textarea'},
                        {'name': 'status', 'type': 'number', 'storage': {'type': 'integer'}},
                        {'name': 'summary', 'type': 'text'}, {'name': 'slug', 'type': 'text'}],
             'capabilities': capabilities}
    admin, public = f'/admin/api/plugin/{xid}', f'/api/plugin/{xid}'

    def login():
        _, headers, _ = request(port, 'POST', '/admin/login',
                                {'username': USER, 'password': client_hash(USER, PASSWORD)})
        return headers['Set-Cookie'].split(';')[0]

    def call(path, body=None, *, public_call=False):
        status, _, raw = request(port, 'GET' if body is None else 'POST', path, body,
                                 None if public_call else cookie)
        assert status == 200, (path, status, raw[:800])
        result = json.loads(raw)
        assert result['result'], (path, result)
        return result

    def generate():
        call('/admin/content/save', model)
        call('/admin/content/generate', {'xid': xid})
        output = json.loads((plugin / 'plugin.json').read_bytes())
        assert output['runtime']['contentEngine'] == 'native-core'
        tree = plugin / 'generated/packs'
        hashes = {file.relative_to(tree).as_posix(): hashlib.sha256(file.read_bytes()).hexdigest()
                  for file in tree.rglob('*') if file.is_file()}
        return output['build']['sources'], output['build']['sourceGroups'], hashes

    with server(site, port):
        cookie = login()
        packages = {pack['packId']: pack for pack in call('/admin/content/packs')['data']}
        assert set(packages) == set(manifests) | {custom.name}
        for key in manifests:
            assert Path(packages[key]['path']).resolve() == pack_root / key
        assert Path(packages[custom.name]['path']).resolve() == custom
        detail = call('/admin/content/pack?packId=' + custom.name)['data']
        for key in ('title', 'description', 'author'):
            assert packages[custom.name][key] == detail[key] == json.loads(detail['manifestJson'])[key]
        assert detail['effectsJson'] == detail['hooksJson'] == '{}'
        assert packages['content.category']['title'] == manifests['content.category']['title']
        with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
            original_id, = db.execute("SELECT id FROM content_pack WHERE pack_id='content.category'").fetchone()
        call('/admin/content/pack/options', {'packId': 'content.category', 'options': {'maxDepth': 8}})

    # An unreadable file is different from an absent optional file. Restore the prior catalog on failure.
    with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
        saved = db.execute('SELECT * FROM content_pack ORDER BY id').fetchall()
        unreadable = custom / 'effects.json'
        unreadable.mkdir()
        try:
            with server(site, port, ready_status=503):
                assert db.execute('SELECT * FROM content_pack ORDER BY id').fetchall() == saved
        finally:
            unreadable.rmdir()

    # Register a package from its old location, then move it while the server is down.
    moved = pack_root / 'content.category'
    previous = legacy_root / moved.name
    shutil.rmtree(duplicate)
    moved.rename(previous)
    with server(site, port):
        cookie = login()
        assert Path(call('/admin/content/pack?packId=content.category')['data']['path']).resolve() == previous
    previous.rename(moved)
    with server(site, port):
        cookie = login()
        assert Path(call('/admin/content/pack?packId=content.category')['data']['path']).resolve() == moved
        with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
            assert db.execute("SELECT id FROM content_pack WHERE pack_id='content.category'").fetchone() == (original_id,)
            value, = db.execute("SELECT options_json FROM content_pack_option WHERE pack_id='content.category'").fetchone()
            assert json.loads(value) == {'maxDepth': 8}
        sources, groups, hashes = generate()
        capabilities.reverse()
        assert generate() == (sources, groups, hashes)
        expected = {f'generated/packs/{key}/{source}': key for key, pack in manifests.items()
                    if len(pack['native'].get('sources', [])) > 1 for source in pack['native']['sources']}
        assert groups == expected
        assert len(sources) - len(groups) + len(set(groups.values())) == 24
        for key, pack in manifests.items():
            native = pack['native']
            for entry in native.get('sources', []):
                assert f'generated/packs/{key}/{entry}' in sources
            for field in ('headers', 'files'):
                for entry in native.get(field, []):
                    assert f'{key}/{entry}' in hashes
        with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
            db.execute("INSERT INTO menu(id,title,isDelete) VALUES(4294967296,'large',1)")

        def menus():
            with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
                return db.execute("SELECT id,parent FROM menu WHERE plugin_xid=? AND isDelete=0 ORDER BY id",
                                  (xid,)).fetchall()

        call('/admin/plugin/enable', {'name': xid})
        tree = menus()
        root, parent = tree[0]
        assert root > 2**32 and parent == 0 and len(tree) >= len(manifests) + 3
        assert all(parent == root for _, parent in tree[1:]), tree
        first = call(admin + '/save', {'data': {'title': 'All-native document', 'status': 2,
                                               'content': 'Bundled document body', 'slug': 'demo'}})
        assert first['id'] == 1
        for key, pack in manifests.items():
            path = pack['acceptanceApiPath'].replace('{pluginXid}', xid)
            call(path, public_call=not path.startswith('/admin/'))
            path = pack['acceptanceViewPath'].replace('{pluginXid}', xid)
            status, _, html = request(port, 'GET', path, cookie=cookie)
            assert status == 200 and len(html) > 50, (key, path, status, html[:200])
        alias = f'/plugin-static/{xid}/content/1.html'
        assert b'Bundled document body' in request(port, 'GET', alias)[2]
        call(admin + '/workflow/action', {'action': 'offline', 'id': 1})
        assert request(port, 'GET', alias)[0] == 404
        raw = call(public + '/search/query?q=Bundled', public_call=True)
        assert raw.get('data', []) == []
        call(admin + '/workflow/action', {'action': 'submit', 'id': 1})
        call(admin + '/workflow/action', {'action': 'approve', 'id': 1})
        assert b'Bundled document body' in request(port, 'GET', alias)[2]
        assert b'All-native document' in request(port, 'GET', f'/plugin/{xid}/detail?id=1')[2]
        call('/admin/plugin/disable', {'name': xid})
        assert not menus()
        assert request(port, 'GET', alias)[0] == 404
        call('/admin/plugin/enable', {'name': xid})
        assert menus() == tree
        assert b'Bundled document body' in request(port, 'GET', alias)[2]

    print('capability pack relocation, legacy discovery and options preservation passed')
    print('all 21 native packs generated deterministically, compiled, loaded, and passed acceptance routes')


if __name__ == '__main__':
    main()
