"""Generate, compile and load the native redirect package over an existing site."""

from contextlib import closing
import json
import sqlite3
from urllib.parse import urlencode

from mainline_recovery_e2e import server, spare_port
from smoke import CONTENT_COMPAT_PACK, PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.redirect'
    folder = site / 'plugin' / xid
    database = site / 'data/db/plugin' / xid / 'plugin.db'
    admin = f'/admin/api/plugin/{xid}'
    public = f'/api/plugin/{xid}/redirect/resolve'
    prefix = f'/travel/{xid}'
    model = {
        'xid': xid, 'title': 'Redirect migration',
        'fields': [{'name': 'title', 'type': 'text'},
                   {'name': 'address', 'type': 'text', 'semantic': {'role': 'slug'}}],
        'capabilities': [
            {'key': 'content.slug'},
            {'key': 'content.redirect', 'config': {'redirectRoutePrefix': '/travel/{pluginXid}',
                                                   'maxListRows': 5, 'maxImportRows': 3}},
            {'key': 'content.access'}, {'key': 'content.audit-log'}, {'key': CONTENT_COMPAT_PACK},
        ],
    }

    with server(site, port):
        def login(user):
            _, headers, raw = request(port, 'POST', '/admin/login',
                                      {'username': user, 'password': client_hash(user, PASSWORD)})
            assert json.loads(raw)['result'], raw
            return headers['Set-Cookie'].split(';')[0]

        cookie = login(USER)

        def api(method, path, payload=None, *, who=cookie, ok=True):
            status, _, raw = request(port, method, path, payload, who)
            response = json.loads(raw)
            assert status == 200 and response['result'] is ok, (path, status, response)
            return response

        def build(engine):
            api('POST', '/admin/content/save', model)
            api('POST', '/admin/content/generate', {'xid': model['xid']})
            generated = site / 'plugin' / model['xid']
            manifest = json.loads((generated / 'plugin.json').read_bytes())
            assert manifest['runtime']['contentEngine'] == engine, manifest['runtime']
            return manifest

        def save(source, target, code=301, status=1, id=0, *, ok=True):
            return api('POST', admin + '/redirect/save', {
                'id': id, 'sourcePath': source, 'targetUrl': target, 'statusCode': code, 'status': status,
            }, ok=ok)

        def resolve(path, *, ok=True):
            return api('GET', public + '?' + urlencode({'path': path}), who=None, ok=ok).get('data')

        def http(path, target, code):
            status, headers, _ = request(port, 'GET', path)
            assert status == code and headers['Location'] == target, (path, status, headers)
            assert headers['Cache-Control'] == 'no-store', headers

        def item(address, *, id=0, draft=False, ok=True):
            return api('POST', admin + '/save', {'id': id, 'isDraft': draft,
                                                'data': {'title': 'Article', 'address': address}}, ok=ok)

        def rules():
            with closing(sqlite3.connect(database)) as db:
                return db.execute('SELECT id,source_path,target_url,status_code,status,hit_count,last_hit_time,content_id '
                                  'FROM content_redirect WHERE delete_time=0 ORDER BY id').fetchall()

        build('managed-compat')
        api('POST', '/admin/plugin/enable', {'name': xid})
        source = prefix + '/old/path'
        legacy_id = save(source, '/legacy-target', 302)['id']
        hit = resolve(source)
        assert hit['id'] == legacy_id and hit['hitRecorded'] and hit['hitCount'] == 1, hit
        legacy_alias = '/old-entry/from/2024'
        alias_id = save(legacy_alias, '/archive-target')['id']
        legacy_destination = item('legacy-destination')['id']
        historical_source, historical_target = f'/{xid}/legacy-slug', f'/{xid}/legacy-destination'
        with closing(sqlite3.connect(database)) as db, db:
            db.execute("INSERT INTO content_route_rule(pack_id,source_pack,rule_type,rule_key,match_pattern,managed_flag,priority) "
                       "VALUES('content.redirect','content.redirect','redirect','archived','^/old-entry/[^?#]+$',1,10)")
            # The old writer used the same timestamp for the slug history and redirect.
            timestamp = 1796000000000000
            db.execute("INSERT INTO content_slug_history(content_id,old_slug,new_slug,create_time) "
                       "VALUES(?,'legacy-slug','legacy-destination',?)", (legacy_destination, timestamp))
            db.execute('INSERT INTO content_redirect(source_path,target_url,create_time,update_time) VALUES(?,?,?,?)',
                       (historical_source, historical_target, timestamp, timestamp))
        api('POST', admin + '/access/rule/save', {'contentId': legacy_destination, 'accessMode': 'private', 'status': 1})
        view = f'/admin/view/plugin/{xid}/pack/content_redirect'
        assert request(port, 'GET', view, cookie=cookie)[0] == 200

        model['capabilities'].pop()
        manifest = build('native-core')
        generated = folder / 'generated'
        bundle = generated / 'packs/content.redirect/native'
        for file in ('redirect.h', 'redirect_internal.h', 'redirect_store.c', 'redirect_routes.c', 'redirect_admin.c'):
            assert (bundle / file).is_file(), file
            if file.endswith('.c'):
                assert f'generated/packs/content.redirect/native/{file}' in manifest['build']['sources']
        entry = (generated / 'main.c').read_text('utf-8')
        assert '#include "packs/content.redirect/native/redirect.h"' in entry
        assert 'UPDATE content_redirect' not in entry
        api('POST', '/admin/plugin/reload', {'name': xid})
        migrated = rules()[0]
        assert migrated == (legacy_id, source, '/legacy-target', 302, 1, 1, hit['lastHitTime'], 0), migrated
        assert next(row for row in rules() if row[1] == historical_source)[-1] == legacy_destination
        assert request(port, 'GET', historical_source)[0] == 404
        resolve(historical_source, ok=False)
        api('POST', admin + '/access/rule/save', {'contentId': legacy_destination, 'accessMode': 'public', 'status': 1})
        http(historical_source, historical_target, 301)
        assert request(port, 'GET', admin + '/redirect/list')[0] == 302
        status, _, page = request(port, 'GET', view, cookie=cookie)
        assert status == 200 and b'data-redirect-panel' in page and b'data-route-rule-panel' in page
        for asset in ('content.redirect/native/workbench.js', 'route-rules.js'):
            status, _, body = request(port, 'GET', f'/plugin-static/{xid}/content-packs/{asset}')
            assert status == 200 and b'querySelector' in body, asset
        plan = api('GET', admin + '/route-rule/plan')['data']
        assert plan['packsMounted'] == {'slug': True, 'redirect': True, 'static': False}, plan
        assert plan['redirect']['dynamicPattern'] == prefix + '/{*target}', plan
        assert plan['runtimeRouteCount'] == 1, plan
        # A rejected host registration must not persist the rule in the private database.
        with closing(sqlite3.connect(site / 'data/db/main.db')) as main:
            main.execute("CREATE TRIGGER skip_route BEFORE INSERT ON plugin_resource "
                         "WHEN NEW.resource_ref LIKE '/rejected/%' BEGIN SELECT RAISE(IGNORE); END")
            failed = api('POST', admin + '/route-rule/save', {
                'sourcePack': 'content.redirect', 'ruleType': 'redirect', 'ruleKey': 'rejected',
                'matchPattern': '^/rejected/[^?#]+$', 'status': 1}, ok=False)
            main.execute('DROP TRIGGER skip_route')
            assert not failed['runtimeRefreshed'] and failed['runtimeRouteCount'] == 1
        with closing(sqlite3.connect(database)) as db:
            assert not db.execute("SELECT 1 FROM content_route_rule WHERE rule_key='rejected'").fetchone()
        http(legacy_alias, '/archive-target', 301)
        http(source, '/legacy-target', 302)
        http(public + '?' + urlencode({'url': source, 'go': 'true'}), '/legacy-target', 302)
        assert resolve(source)['hitCount'] == 4
        listed = api('GET', admin + '/redirect/list?sourcePath=old&targetUrl=legacy&status=1&limit=999')
        assert listed['count'] == 1 and listed['pageSize'] == 5 and listed['statusFilter'] == 1, listed
        assert listed['data'][0]['id'] == legacy_id and listed['data'][0]['lastHitTimeText']
        status, _, raw = request(port, 'POST', public + '?' + urlencode({'path': source}), {})
        assert status == 405 and not json.loads(raw)['result']
        save(source, '/duplicate', ok=False)
        save('/loop', '/loop', ok=False)
        save('/bad-header', '/home\r\nX-Injected: true', ok=False)
        save('/bad-null', '/home\x00anything', ok=False)
        assert save('/admin/example', '/home')['warning']
        assert save(source, '/disabled', status=0, id=legacy_id)['runtimeRefreshed']
        resolve(source, ok=False)
        assert save(source, '/reopened', id=legacy_id)['id'] == legacy_id
        assert resolve(source)['hitCount'] == 5

        redirect_import = admin + '/redirect/import'
        imported = [{'sourcePath': '/batch-a', 'targetUrl': '/batch-b', 'status': 1},
                    {'sourcePath': '/batch-b', 'targetUrl': '/batch-a', 'statusCode': 302, 'status': 1},
                    {'sourcePath': '/invalid', 'targetUrl': '/invalid', 'status': 1}]
        snapshot = rules()
        preview = api('POST', redirect_import, {'items': imported, 'confirm': False})
        assert (preview['valid'], preview['saved'], preview['failed']) == (2, 0, 1), preview
        assert all('loop' in row['warning'] for row in preview['data'][:2]) and rules() == snapshot, preview
        report = api('POST', redirect_import, {'items': imported, 'confirm': True})
        assert report['saved'] == 2 and report['runtimeRefreshed'], report
        api('POST', redirect_import, {'items': imported + imported[:1]}, ok=False)
        with closing(sqlite3.connect(database)) as db, db:
            db.execute("CREATE TRIGGER reject_redirect BEFORE INSERT ON content_redirect "
                       "WHEN new.source_path='/reject' BEGIN SELECT RAISE(ABORT,'test'); END")
        snapshot = rules()
        api('POST', redirect_import, {'items': [
            {'sourcePath': source, 'targetUrl': '/should-roll-back', 'status': 1},
            {'sourcePath': '/reject', 'targetUrl': '/rejected', 'status': 1},
        ], 'confirm': True}, ok=False)
        assert rules() == snapshot
        with closing(sqlite3.connect(database)) as db, db:
            assert db.execute("SELECT count(*) FROM content_audit_log WHERE target_type='content_redirect' "
                              "AND summary=?", (source,)).fetchone()[0] == 2
            db.execute('DROP TRIGGER reject_redirect')

        content_id = item('first')['id']
        item('second', id=content_id)
        first_path, second_path = f'/{xid}/first', f'/{xid}/second'
        http(first_path, second_path, 301)
        item('third', id=content_id)
        third_path = f'/{xid}/third'
        http(first_path, third_path, 301)
        http(second_path, third_path, 301)
        assert request(port, 'GET', third_path)[0] == 200
        assert resolve(first_path)['targetUrl'] == third_path
        item('first', id=content_id)
        http(third_path, first_path, 301)
        resolve(first_path, ok=False)

        # A failed historical redirect rolls back the item, its slug history and any retargeted rules.
        snapshot = rules()
        with closing(sqlite3.connect(database)) as db, db:
            db.execute("CREATE TRIGGER fail_history BEFORE INSERT ON content_redirect WHEN new.content_id>0 "
                       "BEGIN SELECT RAISE(ABORT,'test'); END")
            history_count = db.execute('SELECT count(*) FROM content_slug_history').fetchone()[0]
        item('rolled-back', id=content_id, ok=False)
        assert rules() == snapshot and request(port, 'GET', first_path)[0] == 200
        with closing(sqlite3.connect(database)) as db, db:
            assert db.execute('SELECT count(*) FROM content_slug_history').fetchone()[0] == history_count
            db.execute('DROP TRIGGER fail_history')
        api('POST', admin + '/access/rule/save', {'contentId': content_id, 'accessMode': 'private', 'status': 1})
        snapshot = rules()
        assert request(port, 'GET', second_path)[0] == 404
        resolve(second_path, ok=False)
        assert rules() == snapshot, 'a denied history request recorded a hit'
        api('POST', admin + '/access/rule/save', {'contentId': content_id, 'accessMode': 'public', 'status': 1})
        http(second_path, first_path, 301)
        item('first', id=content_id, draft=True)
        assert request(port, 'GET', second_path)[0] == 404
        resolve(second_path, ok=False)

        query_item = item('old address')['id']
        slug_api = f'/api/plugin/{xid}/slug/resolve?'
        old_query_url = api('GET', slug_api + urlencode({'slug': 'old address'}), who=None)['data']['url']
        item('new address', id=query_item)
        new_query_url = api('GET', slug_api + urlencode({'slug': 'new address'}), who=None)['data']['url']
        assert old_query_url.startswith(f'/plugin/{xid}/detail?slug=')
        http(old_query_url, new_query_url, 301)
        assert request(port, 'GET', new_query_url)[0] == 200

        api('POST', admin + '/redirect/delete', {'id': alias_id})
        resolve(legacy_alias, ok=False)
        api('POST', admin + '/redirect/delete', {'id': alias_id}, ok=False)
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert resolve(source)['id'] == legacy_id

        model = {'xid': 'qa.redirect_only', 'title': 'Standalone redirects',
                 'fields': [{'name': 'title', 'type': 'text'}],
                 'capabilities': [{'key': 'content.redirect', 'config': {'enablePrettyRedirectRoute': False}}]}
        build('native-core')
        api('POST', '/admin/plugin/enable', {'name': model['xid']})
        only = model['xid']
        api('POST', f'/admin/api/plugin/{only}/redirect/save',
            {'sourcePath': f'/{only}/r/old', 'targetUrl': '/target', 'status': 1})
        assert request(port, 'GET', f'/{only}/r/old')[0] == 404
        http(f'/api/plugin/{only}/redirect/resolve?' + urlencode({'path': f'/{only}/r/old', 'redirect': 1}), '/target', 301)

    print('native redirect upgrade, standalone install, wildcard routes, history access and atomic rollback passed')


if __name__ == '__main__':
    main()
