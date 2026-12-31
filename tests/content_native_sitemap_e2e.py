"""Exercise sitemap generation, exports, upgrade, and public visibility."""

from contextlib import closing
import json
import sqlite3
from time import localtime, sleep, strftime
from urllib.parse import urlencode
from xml.etree import ElementTree

from mainline_recovery_e2e import server, spare_port
from smoke import CONTENT_COMPAT_PACK, PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.sitemap'
    database = site / 'data/db/plugin' / xid / 'plugin.db'
    admin, public = f'/admin/api/plugin/{xid}', f'/api/plugin/{xid}'
    model = {
        'xid': xid, 'title': 'Maps',
        'fields': [{'name': 'title', 'type': 'text'},
                   {'name': 'address', 'type': 'text', 'semantic': {'role': 'slug'}},
                   {'name': 'summary', 'type': 'textarea', 'storage': {'key': 'abstract', 'type': 'text'}}],
        'capabilities': [
            {'key': 'content.category'}, {'key': 'content.slug', 'config': {'slugRoutePrefix': '/read/{pluginXid}'}},
            {'key': 'content.access', 'config': {'allowQueryReadLevel': True}}, {'key': 'content.audit-log'},
            {'key': 'content.sitemap', 'config': {'siteUrl': 'https://example.test/base///', 'cacheTtlSeconds': 60,
                                                   'maxRssRows': 2, 'maxEntryListRows': 2, 'maxRefreshRows': 2}},
            {'key': CONTENT_COMPAT_PACK},
        ],
    }

    with server(site, port):
        _, headers, raw = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
        assert json.loads(raw)['result']
        cookie = headers['Set-Cookie'].split(';')[0]

        def api(method, path, payload=None, *, ok=True, who=cookie):
            status, _, raw = request(port, method, path, payload, who)
            result = json.loads(raw)
            assert status == 200 and result['result'] is ok, (path, status, result)
            return result

        def build(spec, engine):
            api('POST', '/admin/content/save', spec)
            api('POST', '/admin/content/generate', {'xid': spec['xid']})
            generated = site / 'plugin' / spec['xid']
            manifest = json.loads((generated / 'plugin.json').read_bytes())
            assert manifest['runtime']['contentEngine'] == engine
            return generated, manifest

        def article(title, address, *, id=0, summary='', category=0, draft=False, ok=True):
            return api('POST', admin + '/save', {'id': id, 'isDraft': draft, 'categoryId': category,
                'data': {'title': title, 'address': address, 'summary': summary}}, ok=ok)

        def document(name, prefix=public, *, who=None):
            status, headers, body = request(port, 'GET', prefix + '/' + name, cookie=who)
            assert status == 200 and 'xml' in headers['Content-Type'], (name, status, body[:300])
            assert headers['Cache-Control'] == 'no-store', headers
            return ElementTree.fromstring(body), body

        def links(name='sitemap.xml', prefix=public):
            root, _ = document(name, prefix)
            return [node.text for node in root.findall('.//{*}loc')]

        def records():
            with closing(sqlite3.connect(database)) as db:
                return db.execute('SELECT id,content_id,loc,status FROM content_sitemap_entry ORDER BY id').fetchall()

        def check_task_fields():
            def counts():
                with closing(sqlite3.connect(database)) as db:
                    return db.execute('SELECT (SELECT count(*) FROM content_background_task), '
                                      '(SELECT count(*) FROM content_audit_log)').fetchone()

            before = counts()
            task = {'taskType': 'qa.sitemap', 'targetType': 'sitemap'}
            for fields in ({'taskType': 'qa.sitemap\0old'}, {'targetType': 'sitemap\0old'},
                           {'payload': '{}\0more'}, {'payload': {}}, {'targetId': '9'}, {'targetId': 3.5}):
                api('POST', admin + '/task/create', {**task, **fields}, ok=False)
            assert counts() == before

        def stats():
            return api('GET', admin + '/sitemap/stats')['data']

        def access(content, mode, **extra):
            target = {'targetType': 'category', 'targetId': -content} if content < 0 else {'contentId': content}
            api('POST', admin + '/access/rule/save', {**target, 'accessMode': mode, 'status': 1, **extra})

        build(model, 'managed-compat')
        api('POST', '/admin/plugin/enable', {'name': xid})
        # Compatibility mount overrides must live outside approved images.
        mounts = admin + '/contracts'
        custom = {'mounts': [{'slotKey': 'qa.content-panel', 'status': 'configured'}]}
        assert api('POST', mounts, custom)['customMounts'] == custom
        stable = site / 'data/plugin_data' / xid / 'custom/capability.mounts.json'
        assert json.loads(stable.read_bytes()) == custom
        build(model, 'managed-compat')
        package_mounts = site / 'plugin' / xid / 'custom/capability.mounts.json'
        package_mounts.parent.mkdir(parents=True, exist_ok=True)
        package_mounts.write_text(json.dumps({'mounts': [{'slotKey': 'qa.package-default'}]}), encoding='utf-8')
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert api('GET', mounts)['customMounts'] == custom
        assert json.loads(stable.read_bytes()) == custom
        original = article('Original', 'original')['id']
        cached = stats()
        assert cached['lastUpdateText'] == strftime('%Y-%m-%d %H:%M:%S', localtime((cached['lastUpdate'] - 62135596800000) // 1000))
        xml = next(item for item in cached['cacheFiles'] if item['path'] == 'sitemap/sitemap.xml')
        assert xml['updateTimeText'] == strftime('%Y-%m-%d %H:%M:%S', localtime(xml['updateTime'] // 1000000))
        original_rows = records()
        assert [row[1] for row in original_rows] == [original]
        assert api('GET', admin + '/sitemap/entry/list')['limit'] == 2
        # Compatibility writes through on save; supply a pending marker as
        # would remain after an interrupted/failed cache refresh.
        dirty = site / 'plugin' / xid / 'static/sitemap/dirty.json'
        meta = json.loads(dirty.with_name('cache.json').read_bytes())
        assert meta['expiresAt'] == meta['generatedAt'] + 60000 == cached['cacheExpiresAt']
        assert not cached['cacheExpired']
        dirty.write_text(json.dumps({'dirty': False, 'generatedAt': meta['generatedAt'] - 120000}), encoding='utf-8')
        assert stats()['cacheExpired']
        dirty.write_text(json.dumps({'dirty': True, 'reason': 'fixture', 'contentId': original}), encoding='utf-8')
        dirty_stats = stats()
        assert dirty_stats['cacheDirty'] and dirty_stats['dirtyContentId'] == original
        assert api('POST', admin + '/sitemap/refresh', {})['cacheWritten']
        assert not stats()['cacheDirty']
        check_task_fields()
        archived_task = api('POST', admin + '/task/create', {
            'taskType': 'content.sitemap.generate', 'targetType': 'sitemap', 'payload': '{}',
        })['id']
        with closing(sqlite3.connect(database)) as db:
            before = db.execute('SELECT * FROM content_background_task ORDER BY id').fetchall()
            with db:
                db.execute('CREATE TRIGGER skip_audit BEFORE INSERT ON content_audit_log BEGIN SELECT RAISE(IGNORE); END')
            api('POST', admin + '/task/create', {'taskType': 'qa.test', 'targetType': 'sitemap'}, ok=False)
            for op in ('cancel', 'retry'):
                api('POST', admin + '/task/' + op, {'id': archived_task}, ok=False)
            assert db.execute('SELECT * FROM content_background_task ORDER BY id').fetchall() == before
            with db:
                db.execute('DROP TRIGGER skip_audit')
        model['capabilities'].pop()
        generated, manifest = build(model, 'native-core')
        native = 'generated/packs/content.sitemap/native'
        for name in ('sitemap.h', 'sitemap_internal.h', 'sitemap_store.c', 'sitemap_document.c', 'sitemap_admin.c', 'cache.sql'):
            assert (generated / native / name).exists(), name
            if name.endswith('.c'):
                assert f'{native}/{name}' in manifest['build']['sources']
        entry = (generated / 'generated/main.c').read_text('utf-8')
        assert '#include "packs/content.sitemap/native/sitemap.h"' in entry and 'SELECT count(*) FROM content_item' not in entry
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert records() == original_rows
        api('POST', admin + '/task/cancel', {'id': archived_task})
        assert api('GET', admin + f'/task/detail?id={archived_task}')['rows'][0]['status'] == -2
        api('POST', admin + '/task/retry', {'id': archived_task})
        task = api('GET', admin + f'/task/detail?id={archived_task}')['rows'][0]
        assert task['status'] == 0 and task['retryCount'] == 1
        check_task_fields()
        new_task = api('POST', admin + '/task/create', {'taskType': 'qa.sitemap', 'targetType': 'sitemap'})['id']
        assert new_task > archived_task
        task = api('GET', admin + f'/task/detail?id={new_task}')['rows'][0]
        assert task['targetId'] == 0 and task['payload'] == '{}'

        # The configured base and the physical summary column feed XML directly.
        article('First <Article> &', 'first', id=original, summary='Text <summary> & "quotes"')
        public_url = f'https://example.test/base/read/{xid}/first'
        assert public_url in links()
        feed, raw = document('rss.xml')
        item = feed.find('.//item')
        assert item.findtext('title') == 'First <Article> &' and item.findtext('description') == 'Text <summary> & "quotes"', raw
        assert item.findtext('link') == public_url and b'&lt;summary&gt; &amp;' in raw
        robots = request(port, 'GET', public + '/robots.txt')
        assert robots[0] == 200 and f'https://example.test/base{public}/sitemap.xml'.encode() in robots[2]
        view = f'/admin/view/plugin/{xid}/pack/content_sitemap'
        assert request(port, 'GET', view)[0] == 302
        assert b'data-sitemap-panel' in request(port, 'GET', view, cookie=cookie)[2]
        asset = f'/plugin-static/{xid}/content-packs/content.sitemap/native/workbench.js'
        assert b'refresh-plan' in request(port, 'GET', asset)[2]

        parent = api('POST', admin + '/category/save', {'title': 'Members', 'slug': 'members', 'status': 1})['id']
        private = article('Paywalled entry', 'paywall', category=parent)['id']
        access(-parent, 'level', requiredReadLevel=100)
        article('Unpublished draft', 'draft', draft=True)
        assert links() == [public_url]
        _, raw = document('rss.xml?readLevel=999', who=cookie)
        assert b'Paywalled entry' not in raw and b'Unpublished draft' not in raw
        details = api('GET', admin + f'/sitemap/entry/list?contentId={private}&status=1&limit=999')
        assert details['limit'] == 2 and details['statusFilter'] == 1 and details['data'][0]['categoryId'] == parent

        snapshot = records()
        before = stats()
        assert before['cacheDirty'] and before['dirtyReason'] in ('content-sync', 'access-change')
        plan = api('GET', admin + '/sitemap/refresh-plan?limit=1')['data']
        assert plan['eligibleCount'] == plan['willRefreshRows'] == 1 and plan['accessFiltered'] and not plan['writesData'], plan
        assert records() == snapshot and stats() == before
        refreshed = api('POST', admin + '/sitemap/refresh?limit=999', {})
        assert refreshed['saved'] == 1 and refreshed['maxRefreshRows'] == 2 and refreshed['cacheWritten']
        assert api('GET', admin + f'/task/detail?id={refreshed["backgroundTaskId"]}')['rows'][0]['status'] == 2
        current = stats()
        assert not current['cacheDirty'] and current['cacheExpiresAt'] > current['generatedAt']
        exports = site / 'data/plugin_data' / xid / 'sitemap'
        export = exports / str(current['generatedAt'])
        assert all((export / file['path'].split('/')[-1]).stat().st_size == file['sizeBytes']
                   for file in current['cacheFiles'] if file['exists'])
        assert all(file['exists'] for file in current['cacheFiles']) and len(current['cacheFiles']) == 6
        assert (export / 'sitemap.xml').read_bytes() == document('sitemap.xml')[1]
        assert b'paywall' not in (export / 'rss.xml').read_bytes()
        assert request(port, 'GET', f'/plugin-static/{xid}/sitemap/sitemap.xml')[0] == 404
        assert next(row[3] for row in records() if row[1] == private) == 0

        with closing(sqlite3.connect(database)) as db, db:
            db.execute("CREATE TRIGGER reject_sitemap_index BEFORE INSERT ON content_sitemap_entry "
                       "WHEN new.title='Rejected item' BEGIN SELECT RAISE(ABORT,'test'); END")
            db.execute("CREATE TRIGGER reject_sitemap_task BEFORE INSERT ON content_background_task "
                       "WHEN new.task_type='content.sitemap.refresh' BEGIN SELECT RAISE(ABORT,'test'); END")
        snapshot = records()
        article('Rejected item', 'rejected', ok=False)
        api('POST', admin + '/sitemap/refresh', {}, ok=False)
        assert records() == snapshot and stats() == current and list(exports.iterdir()) == [export]
        assert links() == [public_url]
        with closing(sqlite3.connect(database)) as db, db:
            db.execute('DROP TRIGGER reject_sitemap_index')
            db.execute('DROP TRIGGER reject_sitemap_task')

        access(-parent, 'public')
        assert stats()['dirtyReason'] == 'access-change'
        assert f'https://example.test/base/read/{xid}/paywall' in links()
        article('Now moved', 'new address', id=original, summary='A new summary')
        resolve = api('GET', public + '/slug/resolve?' + urlencode({'slug': 'new address'}), who=None)['data']['url']
        assert 'https://example.test/base' + resolve in links()
        assert public_url not in links()
        api('POST', admin + '/delete', {'id': original})
        assert 'https://example.test/base' + resolve not in links()
        assert stats()['dirtyReason'] == 'content-remove'
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert links() == [f'https://example.test/base/read/{xid}/paywall']
        unspecified = article('Repaired address', '')['id']
        repaired = api('POST', admin + '/slug/repair', {'afterId': unspecified - 1, 'limit': 1, 'confirm': True})['data']
        assert repaired['saved'] == 1
        repaired_url = next(row[2] for row in records() if row[1] == unspecified)
        assert repaired_url.startswith(f'https://example.test/base/read/{xid}/') and repaired_url in links()

        plain = 'qa.sitemap_plain'
        plain_admin, plain_public = f'/admin/api/plugin/{plain}', f'/api/plugin/{plain}'
        spec = {'xid': plain, 'title': 'Standalone',
                'fields': [{'name': 'title', 'type': 'text'}, {'name': 'summary', 'type': 'text', 'public': False}],
                'capabilities': [{'key': 'content.sitemap', 'config': {'maxRefreshRows': 2, 'maxRssRows': 1, 'cacheTtlSeconds': 2}}]}
        build(spec, 'native-core')
        api('POST', '/admin/plugin/enable', {'name': plain})
        plain_db = site / 'data/db/plugin' / plain / 'plugin.db'
        with closing(sqlite3.connect(plain_db)) as db, db:
            db.execute("WITH RECURSIVE i(n) AS (SELECT 1 UNION ALL SELECT n+1 FROM i WHERE n<5002) "
                       "INSERT INTO content_item(title,status,create_time,update_time) SELECT 'Seed '||n,1,n,n FROM i")
        first, second = links(prefix=plain_public), links('sitemap.xml?page=2', plain_public)
        assert len(first) == 5000 and len(second) == 2 and not set(first) & set(second)
        assert links('sitemap-index.xml', plain_public) == [f'{plain_public}/sitemap.xml?page=1', f'{plain_public}/sitemap.xml?page=2']
        assert not links('sitemap.xml?page=9223372036854775807', plain_public)
        # A site import writing SQLite directly leaves the current cached XML
        # valid until its TTL expires. Normal content writes invalidate it at commit.
        with closing(sqlite3.connect(plain_db)) as db, db:
            imported = db.execute(
                "INSERT INTO content_item(title,status,create_time,update_time) VALUES('From import',1,5003,5003)"
            ).lastrowid
        imported_url = f'/plugin/{plain}?id={imported}'
        assert imported_url not in links(prefix=plain_public)
        sleep(2.1)
        assert links(prefix=plain_public)[0] == imported_url
        with closing(sqlite3.connect(plain_db)) as db, db:
            db.execute('DELETE FROM content_item WHERE id=?', (imported,))
        newest = api('POST', plain_admin + '/save', {'data': {'title': 'Private field check', 'summary': 'an internal note'}})['id']
        newest_url = f'/plugin/{plain}?id={newest}'
        assert links(prefix=plain_public)[0] == newest_url
        rss, raw = document('rss.xml', plain_public)
        assert len(rss.findall('.//item')) == 1 and b'an internal note' not in raw
        assert rss.findtext('.//item/description') == 'Private field check'
        blocked = site / 'data/plugin_data' / plain / 'sitemap'
        blocked.write_text('simulate storage failure', encoding='utf-8')
        api('POST', plain_admin + '/sitemap/refresh', {}, ok=False)
        assert api('GET', plain_admin + '/sitemap/stats')['data']['generatedAt'] == 0
        assert blocked.read_text('utf-8') == 'simulate storage failure'
        blocked.unlink()
        assert api('POST', plain_admin + '/sitemap/refresh', {})['saved'] == 2
        assert len(links('sitemap.xml?page=2', plain_public)) == 3
        api('POST', plain_admin + '/delete', {'id': newest})
        assert newest_url not in links(prefix=plain_public)

    print('native sitemap upgrade, XML/RSS paging, private exports, access, tasks and rollback passed')


if __name__ == '__main__':
    main()
