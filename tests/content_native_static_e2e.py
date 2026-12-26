"""Generate and load the shipped static pack, including a legacy private DB."""

from contextlib import closing
from concurrent.futures import ThreadPoolExecutor
import json
import sqlite3
import time

from mainline_recovery_e2e import server, spare_port
from smoke import PASSWORD, ROOT, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.native_static'
    plugin = site / 'plugin' / xid
    dbfile = site / 'data/db/plugin' / xid / 'plugin.db'
    root = ROOT / 'content/capability-pack/content.static'
    manifest_file = site / 'content/capability-pack/content.static/pack.json'
    admin = f'/admin/api/plugin/{xid}'
    public = f'/api/plugin/{xid}'
    static = admin + '/static'
    model = {
        'xid': xid, 'title': 'Static publication',
        'fields': [{'name': 'title', 'type': 'text'}, {'name': 'content', 'type': 'textarea'},
                   {'name': 'slug', 'type': 'text'}, {'name': 'notes', 'title': 'Release notes', 'type': 'editor_md'},
                   {'name': 'formatted', 'type': 'editor_html'}],
        'pages': {'displayGroups': [{'title': 'Visible fields', 'fields': ['slug', 'privateNote']}]},
        'capabilities': [{'key': 'content.static', 'config': {'outputDir': 'docs', 'maxListRows': 3, 'maxTaskRetryRows': 2}},
                         {'key': 'content.access'}, {'key': 'content.audit-log'}, {'key': 'content.slug'}],
    }

    def login(user=USER):
        _, headers, body = request(port, 'POST', '/admin/login', {'username': user, 'password': client_hash(user, PASSWORD)})
        assert json.loads(body)['result']
        return headers['Set-Cookie'].split(';')[0]

    def query(sql, parameters=()):
        with closing(sqlite3.connect(dbfile)) as db:
            return db.execute(sql, parameters).fetchall()

    def change(sql, parameters=()):
        with closing(sqlite3.connect(dbfile)) as db, db:
            db.execute(sql, parameters)

    def call(path, payload=None, *, who='admin', success=True):
        status, _, raw = request(port, 'GET' if payload is None else 'POST', path, payload, cookie if who == 'admin' else who)
        assert status == 200, (path, status, raw[:900])
        result = json.loads(raw)
        assert result['result'] is success, (path, result)
        return result

    def build(engine):
        call('/admin/content/save', model)
        call('/admin/content/generate', {'xid': xid})
        manifest = json.loads((plugin / 'plugin.json').read_bytes())
        assert manifest['runtime']['contentEngine'] == engine
        return manifest

    def save(title, content, slug, *, id=0, draft=False, **fields):
        return call(admin + '/save', {'id': id, 'isDraft': draft, 'data': {
            'title': title, 'content': content, 'slug': slug, 'privateNote': 'admin-only note', **fields
        }})['id']

    def generate(item, rule=0, **values):
        success = values.pop('success', True)
        return call(static + '/generate', {'targetId': item, 'ruleId': rule, **values}, success=success)

    def preview(item):
        return call(public + f'/static/preview?targetId={item}', who=None)

    def artifact(url, token, status=200):
        code, headers, body = request(port, 'GET', url)
        assert code == status and token in body, (url, code, body[:800])
        return headers, body

    with server(site, port):
        cookie = login()
        build('managed-compat')
        call('/admin/plugin/enable', {'name': xid})
        rule = call(static + '/rule/save', {'name': 'Archives', 'pathPattern': '/archives/deadbeef-{id}.html',
                                          'templateName': 'detail', 'status': 1})['id']
        first = save('Archive title', 'legacy but current text', 'old-title')
        result = generate(first, rule)
        legacy_url = result['path']
        headers, _ = artifact(legacy_url, b'legacy but current text')
        assert 'no-store' in headers.get('Cache-Control', '')
        legacy_file = plugin / 'static' / f'archives/deadbeef-{first}.html'
        assert legacy_file.is_file()
        stored_rules = query('SELECT * FROM static_rule ORDER BY id')
        stored_tasks = query('SELECT * FROM static_task ORDER BY id')
        stored_artifacts = query('SELECT * FROM static_artifact ORDER BY id')

    # Seed the stale file offline, after Windows releases the legacy download handle.
    legacy_file.write_text('stale legacy bytes must not reach native clients', encoding='utf-8')
    manifest_file.write_bytes((root / 'pack.json').read_bytes())
    model['fields'].append({'name': 'privateNote', 'type': 'text', 'public': False})
    with server(site, port):
        cookie = login()
        manifest = build('native-core')
        files = {path.relative_to(root).as_posix() for path in (root / 'native').iterdir()}
        for path in files - {'native/workbench.js'}:
            relative = 'generated/packs/content.static/' + path
            assert (plugin / relative).read_bytes() == (root / path).read_bytes(), relative
            if path.endswith('.c'):
                assert relative in manifest['build']['sources']
        entry = (plugin / 'generated/main.c').read_text(encoding='utf-8')
        assert '#include "packs/content.static/native/static_pack.h"' in entry and 'INSERT INTO static_artifact' not in entry
        call('/admin/plugin/reload', {'name': xid})
        assert query('SELECT * FROM static_rule ORDER BY id') == stored_rules
        assert query('SELECT * FROM static_task ORDER BY id') == stored_tasks
        assert query('SELECT * FROM static_artifact ORDER BY id') == stored_artifacts
        assert preview(first)['data']['path'] == legacy_url
        headers, html = artifact(legacy_url, b'legacy but current text')
        assert b'stale legacy bytes' not in html and b'admin-only note' not in html
        assert not legacy_file.exists()
        archived = query('SELECT archive_key,pending FROM static_legacy_public WHERE path=?', (legacy_url,))
        assert len(archived) == 1 and archived[0][1] == 0
        archive = site / 'data/plugin_data' / xid / 'static-legacy' / (archived[0][0] + '.html')
        assert archive.read_text(encoding='utf-8') == 'stale legacy bytes must not reach native clients'
        assert 'no-store' in headers.get('Cache-Control', '')
        assert request(port, 'HEAD', legacy_url)[0] == 200
        assert request(port, 'GET', f'/admin/view/plugin/{xid}/pack/content_static', cookie=cookie)[2].count(b'data-static-workbench') == 1
        assert b'task/retry' in request(port, 'GET', f'/plugin-static/{xid}/content-packs/content.static/native/workbench.js')[2]
        assert request(port, 'GET', static + '/rule/list')[0] == 302
        assert request(port, 'GET', static + '/generate', cookie=cookie)[0] == 405

        with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
            view_grant = db.execute('SELECT id FROM auth WHERE name=? AND isDelete=0', (xid + '.static.view',)).fetchone()
            assert view_grant
            db.execute("UPDATE role SET authList=? WHERE name='smoke-denied'", (json.dumps([1, view_grant[0]]),))
        viewer = login(USER + '_denied')
        assert call(static + '/rule/list', who=viewer)['data'][0]['id'] == rule
        assert request(port, 'POST', static + '/generate', {'targetId': first}, viewer)[0] == 403
        assert request(port, 'POST', static + '/rule/delete', {'id': rule}, viewer)[0] == 403

        custom = plugin / 'template/static/post.html'
        custom.parent.mkdir(parents=True, exist_ok=True)
        custom.write_text('<article><h1>@@title@@</h1>{{$content}}|@@privateNote@@|'
                          '@@notes_html@@|@@formatted_html@@|@@display_groups_html@@'
                          '{{#form}}{"groups":[{"title":"Static embedded form","fields":'
                          '[{"name":"email","type":"input","label":"Email address"}]}]}{{#end}}</article>',
                          encoding='utf-8')
        call('/admin/plugin/reload', {'name': xid})
        call(static + '/rule/save', {'id': rule, 'name': 'Stories', 'pathPattern': '/article/{slug}.html',
                                    'templateName': 'post', 'status': 1})
        second = save('<New Article>', 'public @@title@@ value', 'new-article',
                      notes='**Rendered Markdown**', formatted='<em>Rendered HTML</em>')
        new_url = f'/plugin-static/{xid}/article/new-article.html'
        _, body = artifact(new_url, b'&lt;New Article&gt;')
        assert b'public @@title@@ value' in body and b'admin-only note' not in body
        assert b'<strong>Rendered Markdown</strong>' in body and b'<em>Rendered HTML</em>' in body
        assert b'<h2>Visible fields</h2>' in body and b'privateNote' not in body
        assert b'Static embedded form' in body and b'Email address' in body
        checked = call(admin + '/route-rule/plan')['data']
        assert checked['packsMounted']['static'] and checked['packsMounted']['slug']
        assert checked['staticRule']['rules'][0]['pathPattern'] == '/article/{slug}.html'
        assert call(admin + '/route-rule/validate')['data']['checkedStaticRules'] == 1
        assert call(static + '/rule/preview', {'pathPattern': '/article/{slug}.html', 'targetId': second})['data']['artifactUrl'] == new_url
        assert call(static + '/rule/list?status=1&pathPattern=article')['data'][0]['id'] == rule
        assert call(public + '/static/generate', {'targetId': second, 'ruleId': rule}, who=None)['path'] == new_url
        call(public + '/static/generate', {'targetId': second, 'ruleId': rule, 'path': '/custom.html'}, who=None, success=False)

        call(admin + '/access/rule/save', {'contentId': second, 'accessMode': 'private', 'status': 1})
        _, shell = artifact(new_url, b'noindex,nofollow')
        assert b'public @@title@@ value' not in shell and 'data' not in preview(second)
        call(public + '/static/generate', {'targetId': second, 'ruleId': rule}, who=None, success=False)
        private = generate(second, rule, path='/article/restricted.html')
        artifact(private['path'], b'noindex,nofollow')
        call(admin + '/access/rule/save', {'contentId': second, 'accessMode': 'public', 'status': 1})
        for _ in range(60):
            status, _, body = request(port, 'GET', private['path'])
            if status == 200 and b'public @@title@@ value' in body:
                break
            time.sleep(.1)
        else:
            raise AssertionError('public content did not return to its existing static URL')
        assert b'noindex,nofollow' not in body and b'admin-only note' not in body
        assert query('SELECT path FROM static_artifact WHERE target_id=?', (second,)) == [(private['path'],)]
        generate(second, rule)
        artifact(new_url, b'public @@title@@ value')

        change("CREATE TRIGGER stop_static_artifact BEFORE UPDATE ON static_artifact_file "
               "BEGIN SELECT RAISE(ABORT,'test artifact rollback'); END")
        failed = generate(second, rule, success=False, path='/bad-output.html')
        assert failed['taskId'] > 0 and failed['backgroundTaskId'] > 0
        assert call(static + f'/task/status?id={failed["taskId"]}')['data']['status'] == -1
        artifact(new_url, b'public @@title@@ value')
        assert request(port, 'GET', f'/plugin-static/{xid}/bad-output.html')[0] == 404
        change('DROP TRIGGER stop_static_artifact')
        assert call(static + '/task/retry', {'id': failed['taskId']})['sourceTaskId'] == failed['taskId']
        retry = call(static + '/task/retry-failed', {'limit': 20})
        assert retry['limit'] == 2 and retry['retried'] >= 1 and retry['succeeded'] >= 1
        stats = call(static + '/stats')['data']
        assert stats['artifactCount'] == 2 and stats['failedTaskCount'] > 0
        assert call(static + '/task/list?status=1&limit=99')['limit'] == 3
        assert call(static + f'/artifact/list?targetId={second}&path=article')['data'][0]['path'] == new_url
        assert call(admin + '/task/list?taskType=content.static.generate')['data']

        change("CREATE TRIGGER stop_static_clean_task BEFORE INSERT ON content_background_task "
               "WHEN new.task_type='content.static.clean' BEGIN SELECT RAISE(ABORT,'test cleanup rollback'); END")
        call(static + '/clean', {'targetId': second}, success=False)
        artifact(new_url, b'public @@title@@ value')
        change('DROP TRIGGER stop_static_clean_task')
        cleaned = call(static + '/artifact/clean', {'targetId': second})
        assert cleaned['cleaned'] == 1 and cleaned['rows'][0]['path'] == new_url
        artifact(new_url, b'Static artifact not found', 404)
        save('Draft title', 'unpublished', 'old-title', id=first, draft=True)
        artifact(legacy_url, b'Static artifact not found', 404)
        call(admin + '/delete', {'id': first})
        assert all(row[0] != first for row in query('SELECT target_id FROM static_artifact'))
        call(static + '/rule/delete', {'id': rule})
        assert not call(admin + '/route-rule/list?ruleType=static-path')['data']

        native_id = save('Native-only article', 'native private file', 'native-only')
        native_url = f'/plugin-static/{xid}/docs/{native_id}.html'
        artifact(native_url, b'native private file')
        assert not (plugin / 'static' / f'docs/{native_id}.html').exists()
        native_history = query('SELECT * FROM static_artifact WHERE target_id=?', (native_id,))
        missing_url = f'/plugin-static/{xid}/missing-legacy.html'
        blocked_url = f'/plugin-static/{xid}/blocked-legacy.html'
        blocked_file = plugin / 'static' / 'blocked-legacy.html'
        blocked_file.mkdir()
        change('INSERT INTO static_legacy_public(path) VALUES (?), (?)', (missing_url, blocked_url))

    compatibility_manifest = json.loads((root / 'pack.json').read_bytes())
    compatibility_manifest.pop('native')
    manifest_file.write_text(json.dumps(compatibility_manifest, ensure_ascii=False), encoding='utf-8')
    model['fields'].pop()
    model['capabilities'][0]['config']['autoGenerate'] = False
    with server(site, port):
        cookie = login()
        assert query('SELECT pending FROM static_legacy_public WHERE path=?', (missing_url,)) == [(0,)]
        assert query('SELECT pending FROM static_legacy_public WHERE path=?', (blocked_url,)) == [(1,)]
        blocked_file.rmdir()
        build('managed-compat')
        call('/admin/plugin/reload', {'name': xid})
        assert query('SELECT * FROM static_artifact WHERE target_id=?', (native_id,)) == native_history
        artifact(native_url, b'native private file')
        call(admin + '/access/rule/save', {'contentId': native_id, 'accessMode': 'private', 'status': 1})
        _, restricted = artifact(native_url, b'noindex,nofollow')
        assert b'native private file' not in restricted and 'data' not in preview(native_id)
        call(admin + '/access/rule/save', {'contentId': native_id, 'accessMode': 'public', 'status': 1})
        save('Native-only article', 'edited while on compatible build', 'native-only', id=native_id)
        artifact(native_url, b'Static artifact not found', 404)
        assert query('SELECT valid FROM static_artifact_file WHERE artifact_id=?', (native_history[0][0],)) == [(0,)]

    manifest_file.write_bytes((root / 'pack.json').read_bytes())
    model['capabilities'].append({'key': 'content.category', 'config': {'maxDepth': 3}})
    with server(site, port):
        cookie = login()
        build('native-core')
        call('/admin/plugin/reload', {'name': xid})
        artifact(native_url, b'edited while on compatible build')
        assert query('SELECT * FROM static_artifact WHERE target_id=?', (native_id,)) == native_history
        assert query('SELECT pending FROM static_legacy_public WHERE path=?', (blocked_url,)) == [(0,)]

        parent = call(admin + '/category/save', {'title': 'Archive', 'slug': 'archive', 'status': 1})['id']
        child = call(admin + '/category/save', {'title': 'Nested', 'slug': 'nested', 'parentId': parent, 'status': 1})['id']
        nested = call(admin + '/save', {'categoryId': child, 'data': {'title': 'Nested', 'content': 'nested story'}})['id']
        rule_body = {'targetType': 'category', 'categoryId': parent, 'accessMode': 'private', 'status': 1}
        call(admin + '/access/rule/save', rule_body)
        nested_url = generate(nested, path='/nested/custom.html')['path']
        artifact(nested_url, b'noindex,nofollow')
        call(admin + '/access/rule/save', dict(rule_body, accessMode='public'))
        for _ in range(60):
            status, _, body = request(port, 'GET', nested_url)
            if status == 200 and b'nested story' in body:
                break
            time.sleep(.1)
        else:
            raise AssertionError('category inheritance did not refresh the nested static URL')

        # Each URL has a different body and some targets are restricted. A
        # concurrent reload must leave the already opened files readable.
        model['capabilities'][0]['config']['autoGenerate'] = True
        build('native-core')
        call('/admin/plugin/reload', {'name': xid})
        samples = []
        for index in range(8):
            marker = f'parallel body {index:02d}'
            item = save('Parallel article', marker, f'parallel-{index}')
            restricted = index % 3 == 0
            if restricted:
                call(admin + '/access/rule/save', {'contentId': item, 'accessMode': 'private', 'status': 1})
            samples.append((f'/plugin-static/{xid}/docs/{item}.html', marker.encode(), restricted))

        def read_sample(sample):
            url, marker, restricted = sample
            _, body = artifact(url, b'noindex,nofollow' if restricted else marker)
            assert restricted == (marker not in body)

        with ThreadPoolExecutor(max_workers=12) as pool:
            reload = pool.submit(call, '/admin/plugin/reload', {'name': xid})
            list(pool.map(read_sample, samples * 48))
            reload.result()

    print('native static upgrade, rollback, access restrictions, and bidirectional compatibility passed')


if __name__ == '__main__':
    main()
