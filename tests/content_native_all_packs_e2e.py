"""Load every shipped native capability in the same generated content plugin."""

import hashlib
import json

from mainline_recovery_e2e import server, spare_port
from smoke import PASSWORD, ROOT, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port)
    xid = 'qa.all_native_packs'
    plugin = site / 'plugin' / xid
    manifests = {p.parent.name: json.loads(p.read_bytes())
                 for p in sorted((ROOT / 'capability-pack').glob('*/pack.json'))}
    assert len(manifests) == 21 and all('native' in pack for pack in manifests.values())
    capabilities = [{'key': key} for key in manifests]
    model = {'xid': xid, 'title': 'All native packs', 'policies': {'statusFlow': 'draft-review-published'},
             'fields': [{'name': 'title', 'type': 'text'}, {'name': 'content', 'type': 'textarea'},
                        {'name': 'status', 'type': 'number', 'storage': {'type': 'integer'}},
                        {'name': 'summary', 'type': 'text'}, {'name': 'slug', 'type': 'text'}],
             'capabilities': capabilities}
    admin, public = f'/admin/api/plugin/{xid}', f'/api/plugin/{xid}'

    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login',
                                {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def call(path, body=None, who=cookie):
            status, _, raw = request(port, 'GET' if body is None else 'POST', path, body, who)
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
            return output['build']['sources'], hashes

        sources, hashes = generate()
        capabilities.reverse()
        assert generate() == (sources, hashes)
        for key, pack in manifests.items():
            native = pack['native']
            for entry in native.get('sources', []):
                assert f'generated/packs/{key}/{entry}' in sources
            for field in ('headers', 'files'):
                for entry in native.get(field, []):
                    assert f'{key}/{entry}' in hashes
        call('/admin/plugin/enable', {'name': xid})
        first = call(admin + '/save', {'data': {'title': 'All-native document', 'status': 2,
                                               'content': 'Bundled document body', 'slug': 'demo'}})
        assert first['id'] == 1
        for key, pack in manifests.items():
            path = pack['acceptanceApiPath'].replace('{pluginXid}', xid)
            call(path, who=cookie if path.startswith('/admin/') else None)
            path = pack['acceptanceViewPath'].replace('{pluginXid}', xid)
            status, _, html = request(port, 'GET', path, cookie=cookie)
            assert status == 200 and len(html) > 50, (key, path, status, html[:200])
        alias = f'/plugin-static/{xid}/content/1.html'
        assert b'Bundled document body' in request(port, 'GET', alias)[2]
        call(admin + '/workflow/action', {'action': 'offline', 'id': 1})
        assert request(port, 'GET', alias)[0] == 404
        raw = call(public + '/search/query?q=Bundled', who=None)
        assert raw.get('data', []) == []
        call(admin + '/workflow/action', {'action': 'submit', 'id': 1})
        call(admin + '/workflow/action', {'action': 'approve', 'id': 1})
        assert b'Bundled document body' in request(port, 'GET', alias)[2]
        assert b'All-native document' in request(port, 'GET', f'/plugin/{xid}/detail?id=1')[2]
        call('/admin/plugin/disable', {'name': xid})
        assert request(port, 'GET', alias)[0] == 404
        call('/admin/plugin/enable', {'name': xid})
        assert b'Bundled document body' in request(port, 'GET', alias)[2]

    print('all 21 native packs generated deterministically, compiled, loaded, and passed acceptance routes')


if __name__ == '__main__':
    main()
