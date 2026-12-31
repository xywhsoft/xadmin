"""Verify native import/export, upgrades, typed projection and transaction boundaries."""

from contextlib import closing
import json
import sqlite3
from urllib.parse import urlencode

from mainline_recovery_e2e import server, spare_port
from smoke import CONTENT_COMPAT_PACK, PASSWORD, ROOT, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.transfer'
    folder = site / 'plugin' / xid
    database = site / 'data/db/plugin' / xid / 'plugin.db'
    admin = f'/admin/api/plugin/{xid}'
    transfer = admin + '/import-export'
    public = f'/api/plugin/{xid}'
    model = {'xid': xid, 'title': 'Transfer migration',
             'fields': [{'name': 'title', 'type': 'text', 'required': True},
                        {'name': 'score', 'type': 'number', 'storage': {'type': 'integer', 'key': 'points'}, 'defaultValue': 7},
                        {'name': 'summary', 'type': 'textarea'}, {'name': 'hidden', 'type': 'text'}],
             'capabilities': [{'key': 'content.category'}, {'key': 'content.search'}, {'key': 'content.slug'},
                              {'key': 'content.audit-log'},
                              {'key': 'content.sensitive', 'config': {'strategy': 'block', 'fields': ['title']}},
                              {'key': 'content.import-export', 'config': {'maxBatchRows': 5, 'maxExportRows': 2, 'maxRequestBytes': 8192}},
                              {'key': CONTENT_COMPAT_PACK}]}

    def rows(sql, params=()):
        with closing(sqlite3.connect(database)) as db:
            return db.execute(sql, params).fetchall()

    def change(sql, params=()):
        with closing(sqlite3.connect(database)) as db, db:
            db.execute(sql, params)

    with server(site, port):
        def login(user):
            _, headers, raw = request(port, 'POST', '/admin/login', {'username': user, 'password': client_hash(user, PASSWORD)})
            assert json.loads(raw)['result']
            return headers['Set-Cookie'].split(';')[0]

        cookie = login(USER)

        def api(method, path, data=None, *, who=cookie, ok=True):
            status, _, raw = request(port, method, path, data, who)
            assert status == 200, (path, status, raw[:600])
            reply = json.loads(raw)
            assert reply['result'] is ok, (path, reply)
            return reply

        def build(engine):
            api('POST', '/admin/content/save', model)
            api('POST', '/admin/content/generate', {'xid': xid})
            manifest = json.loads((folder / 'plugin.json').read_bytes())
            assert manifest['runtime']['contentEngine'] == engine
            return manifest

        def batch(items, *, mode='insert', preview=False, ok=True, **extra):
            return api('POST', transfer + ('/import/preview' if preview else '/import/commit'),
                       {'items': items, 'conflictMode': mode, 'confirm': not preview, **extra}, ok=ok)

        def search(q):
            return api('GET', public + '/search/query?' + urlencode({'q': q}), who=None)['data']

        build('managed-compat')
        api('POST', '/admin/plugin/enable', {'name': xid})
        category = api('POST', admin + '/category/save', {'title': 'Archive', 'slug': 'archive', 'status': 1})['id']
        original = batch([{'title': 'Legacy alpha', 'slug': 'legacy-alpha', 'categoryId': category, 'score': 9}])
        item = original['data'][0]['contentId']
        assert item > 0
        change('CREATE TRIGGER skip_task BEFORE INSERT ON content_background_task BEGIN SELECT RAISE(IGNORE); END')
        skipped = api('POST', transfer + '/export/json', {})
        assert skipped['jobSaved'] and not skipped['queued'] and skipped['backgroundTaskId'] == 0
        api('POST', admin + '/task/create', {'taskType': 'qa.test', 'targetType': 'test'}, ok=False)
        assert not rows("SELECT id FROM content_audit_log WHERE action='task.create'")
        change('DROP TRIGGER skip_task')
        legacy_export = api('POST', transfer + '/export/json', {})
        assert legacy_export['queued'] and legacy_export['backgroundTaskId'] > 0
        legacy_stage = api('POST', transfer + '/import/stage', {'items': [{'title': 'Legacy staged'}]})
        old_path = folder / 'static' / legacy_stage['stagedPath']
        raw_stage = old_path.read_bytes()
        image_only = api('POST', transfer + '/import/stage', {'items': [{'title': 'Staged in old image'}]})
        image_only_path = folder / 'static' / image_only['stagedPath']
        image_only_bytes = image_only_path.read_bytes()
        with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
            approved, = db.execute('SELECT approved FROM plugin_content_activation WHERE xid=?', (xid,)).fetchone()
            approved_stage = site / '.live' / xid / str(approved) / 'static' / image_only['stagedPath']
            approved_stage.parent.mkdir(parents=True, exist_ok=True)
            image_only_path.rename(approved_stage)
            view = db.execute('SELECT id FROM auth WHERE name=? AND isDelete=0', (xid + '.import_export.view',)).fetchone()[0]
            db.execute("UPDATE role SET authList=? WHERE name='smoke-denied'", (json.dumps([1, view]),))
        reader = login(USER + '_denied')

        model['capabilities'].pop()
        model['fields'][-1]['public'] = False
        manifest = build('native-core')
        generated = folder / 'generated'
        rel = 'packs/content.import-export/native/'
        for name in ('transfer.h', 'transfer_internal.h', 'transfer_store.c', 'transfer_import.c', 'transfer_export.c',
                     'transfer_fields.c', 'transfer_jobs.c', 'transfer_stage.c', 'transfer.sql', 'transfer_stats.sql', 'workbench.html.tpl'):
            assert (generated / (rel + name)).read_bytes() == (ROOT / 'content/capability-pack/content.import-export/native' / name).read_bytes()
            if name.endswith('.c'):
                assert 'generated/' + rel + name in manifest['build']['sources']
        main = generated / 'main.c'
        entry = main.read_text(encoding='utf-8')
        assert '#include "packs/content.import-export/native/transfer.h"' in entry
        before_mutation = '#include "mutation.h"'
        probe = '''
#undef CONTENT_PACK_AFTER_COMMIT
#define CONTENT_PACK_AFTER_COMMIT 1
static void Content_AfterPackCommit(sqlite3* db, const ContentMutation* change)
{
    if (change->origin != CONTENT_MUTATION_IMPORT || !sqlite3_get_autocommit(db) || !change->after ||
        !ValueText(change->data, "title")) return;
    sqlite3_stmt* stmt = NULL;
    if (sqlite3_prepare_v2(db, "INSERT INTO transfer_probe(content_id,title) VALUES(?1,?2)", -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, change->id);
        sqlite3_bind_text(stmt, 2, ValueText(change->after, "title"), -1, SQLITE_STATIC);
        sqlite3_step(stmt);
    }
    sqlite3_finalize(stmt);
}
'''
        main.write_text(entry.replace(before_mutation, probe + before_mutation), encoding='utf-8')
        change('CREATE TABLE transfer_probe(content_id INTEGER,title TEXT)')
        private_stage = site / 'data/plugin_data' / xid / legacy_stage['stagedPath']
        private_stage.parent.mkdir(parents=True, exist_ok=True)
        private_stage.write_bytes(b'conflicting private version')
        api('POST', '/admin/plugin/reload', {'name': xid}, ok=False)
        assert old_path.read_bytes() == raw_stage and private_stage.read_bytes() == b'conflicting private version'
        private_stage.unlink()
        # A record from an older image may be missing from the candidate. Do
        # not approve an activation whose staged job would become unreadable.
        parked = old_path.with_suffix('.parked')
        old_path.rename(parked)
        try:
            api('POST', '/admin/plugin/reload', {'name': xid}, ok=False)
            assert parked.read_bytes() == raw_stage
        finally:
            parked.rename(old_path)
        with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
            generation, = db.execute('SELECT max(generation) FROM plugin_generation WHERE xid=?', (xid,)).fetchone()
            db.execute(f"CREATE TRIGGER reject_transfer_activation BEFORE UPDATE OF active_generation ON plugin_runtime "
                       f"WHEN new.xid='{xid}' AND new.active_generation={generation + 1} "
                       "BEGIN SELECT RAISE(ABORT,'test activation failure'); END")
        api('POST', '/admin/plugin/reload', {'name': xid}, ok=False)
        assert old_path.read_bytes() == raw_stage
        with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
            db.execute('DROP TRIGGER reject_transfer_activation')
        api('POST', '/admin/plugin/reload', {'name': xid})

        assert not old_path.exists()
        static_path = f'/plugin-static/{xid}/' + legacy_stage['stagedPath']
        assert request(port, 'GET', static_path)[0] == 404
        s, _, r = request(port, 'GET', transfer + f'/import/staged/download?id={legacy_stage["jobId"]}', cookie=cookie)
        assert s == 200 and r == raw_stage
        assert not approved_stage.exists() and not image_only_path.exists()
        assert (site / 'data/plugin_data' / xid / image_only['stagedPath']).read_bytes() == image_only_bytes
        s, _, r = request(port, 'GET', transfer + f'/import/staged/download?id={image_only["jobId"]}', cookie=cookie)
        assert s == 200 and r == image_only_bytes
        new_bytes = b'{"sourceName":"new \\"upload\\"", "items":[{"title":"new staged"}] }'
        staged = api('POST', transfer + '/import/stage', new_bytes)
        assert rows('SELECT payload FROM content_import_payload WHERE job_id=?', (staged['jobId'],)) == [(new_bytes,)]
        assert request(port, 'GET', f'/plugin-static/{xid}/' + staged['stagedPath'])[0] == 404
        assert request(port, 'GET', transfer + f'/import/staged/download?id={staged["jobId"]}', cookie=cookie)[2] == new_bytes
        assert request(port, 'GET', transfer + f'/import/staged/download?id={staged["jobId"]}', cookie=reader)[0] == 403
        assert api('GET', transfer + '/import/jobs?status=imported', who=reader)['data'][0]['id'] == original['jobId']
        change('UPDATE content_import_job SET source_name=? WHERE id=?', ('legacy\0source', original['jobId']))
        assert api('GET', transfer + '/import/jobs?status=imported')['data'][0]['sourceName'] == 'legacy\0source'
        for kind, job in (('import', original), ('export', legacy_export)):
            key = (job['jobId'],)
            table = 'content_' + kind + '_job'
            state = rows('SELECT status FROM ' + table + ' WHERE id=?', key)[0][0]
            for text in ('a' * 95, '中' * 32):
                change('UPDATE ' + table + ' SET status=? WHERE id=?', (text, *key))
                for needle in (text + 'x', text):
                    found = api('GET', transfer + '/' + kind + '/jobs?' + urlencode({'status': needle}))
                    assert found['statusFilter'] == needle
                    assert [r['id'] for r in found['data']] == ([key[0]] if needle == text else [])
            change('UPDATE ' + table + ' SET status=? WHERE id=?', (state, *key))
        assert request(port, 'GET', transfer + '/export/jobs', cookie=reader)[0] == 403
        assert request(port, 'POST', transfer + '/import/commit', {'items': [], 'confirm': True}, reader)[0] == 403
        assert request(port, 'GET', transfer + '/stats')[0] == 302
        page = f'/admin/view/plugin/{xid}/pack/content_import_export'
        html = request(port, 'GET', page, cookie=reader)[2]
        assert b'data-transfer-workbench' in html and b'data-full-jobs' in html
        script = f'/plugin-static/{xid}/content-packs/content.import-export/native/workbench.js'
        assert request(port, 'GET', script, cookie=cookie)[2] == (
            ROOT / 'content/capability-pack/content.import-export/native/workbench.js').read_bytes()

        _, headers, raw = request(port, 'GET', transfer + f'/export/download?id={legacy_export["jobId"]}', cookie=cookie)
        assert 'attachment;' in headers['Content-Disposition'] and json.loads(raw) == legacy_export['data']
        assert rows('SELECT f_points FROM content_item WHERE id=?', (item,)) == [(9,)]
        preview = batch([{'title': 'typed', 'score': '19', 'unknown': 12}, {'score': 2}, {'title': 'bad', 'score': 'invalid'}],
                        preview=True)
        assert (preview['successCount'], preview['failCount']) == (1, 2)
        assert preview['data'][0]['data']['score'] == 19 and 'unknown' not in preview['data'][0]['data']
        assert rows('SELECT title FROM content_item ORDER BY id') == [('Legacy alpha',)]
        assert batch([{'title': 'row'}] * 6, ok=False)['message'].endswith('<= 5 rows')
        api('POST', transfer + '/import/commit', {'items': []}, ok=False)
        api('POST', transfer + '/export/json', b'{"ignored":"' + b'x' * 9000 + b'"}', ok=False)
        api('POST', admin + '/sensitive/word/save', {'word': 'unwanted', 'status': 1})
        change("CREATE TRIGGER test_late_row BEFORE INSERT ON content_search_index "
               "WHEN NEW.title='derived rollback' BEGIN SELECT RAISE(ABORT,'test row'); END")
        partial = batch([{'title': 'native beta', 'score': '42', 'categoryId': category, 'slug': 'beta', 'hidden': 'internal only'},
                         {'title': 'derived rollback', 'score': 5, 'slug': 'broken'},
                         {'title': 'unwanted word', 'slug': 'blocked'}, {'title': 'native gamma', 'slug': 'gamma'}],
                        sourceName='source "quotes"')
        assert (partial['successCount'], partial['failCount'], partial['jobStatus']) == (2, 2, 'partial_failed')
        beta, gamma = [row['contentId'] for row in partial['data'] if row['ok']]
        assert rows('SELECT content_id,title FROM transfer_probe ORDER BY content_id') == [(beta, 'native beta'), (gamma, 'native gamma')]
        assert [row['id'] for row in search('native')] == [gamma, beta]
        assert rows('SELECT category_id FROM content_category_bind WHERE content_id=?', (beta,)) == [(category,)]
        assert rows("SELECT action FROM content_audit_log WHERE target_id=? AND target_type='content' AND action='content.import'", (beta,))
        assert rows('SELECT COUNT(*) FROM sensitive_hit_log')[0][0] == 1
        task = api('GET', admin + f'/task/detail?id={partial["backgroundTaskId"]}')['rows'][0]
        assert task['status'] == -1 and json.loads(task['payload'])['sourceName'] == 'source "quotes"'
        replay = api('POST', transfer + '/import/replay', {'id': partial['jobId']})
        assert [row['slug'] for row in replay['items']] == ['broken', 'blocked']
        stats = api('GET', transfer + '/stats')['data']
        assert any(row['id'] == partial['jobId'] for row in stats['importFailureSamples'])
        for kind in ('import', 'export'):
            assert rows(f'PRAGMA index_info(idx_{kind}_job_status)')[-1][2] == 'finish_time'
            counts = rows(f'SELECT status,count(*),sum(total_count) FROM content_{kind}_job '
                          'GROUP BY status ORDER BY count(*) DESC,status')
            assert [(job['status'], job['jobCount'], job['totalCount']) for job in stats[kind + 'Status']] == counts
            assert stats[kind + 'TotalCount'] == sum(row[2] for row in counts)
        change('DROP TRIGGER test_late_row')
        assert batch([{'id': beta, 'title': 'ignored'}], mode='skip')['data'][0]['message'] == 'skipped existing'
        modified = batch([{'contentId': beta, 'title': 'edited beta', 'slug': 'beta', 'categoryId': category,
                           'score': 55, 'hidden': 'internal only'}], mode='update')
        assert modified['data'][0]['contentId'] == beta
        assert [row['id'] for row in search('edited beta')] == [beta]

        export = api('POST', transfer + '/export/json', {'fields': ['title', 'score', 'hidden', 'unknown'], 'limit': 50})
        assert export['hasMore'] and export['nextOffset'] == 2 and export['limit'] == 2
        assert export['fieldPlan']['ignoredFields'] == ['unknown']
        assert export['data'][1] == {'id': beta, 'title': 'edited beta', 'score': 55, 'hidden': 'internal only',
                                     'categoryId': category, 'status': 1, 'isDraft': False}
        later = api('POST', transfer + '/export/json', {'fields': ['score'], 'offset': export['nextOffset']})
        assert later['data'][0]['id'] == gamma and later['data'][0]['score'] == 7 and 'title' not in later['data'][0]
        end = api('POST', transfer + '/export/json', {'offset': export['totalCount']})
        assert end['data'] == [] and end['exportedCount'] == 0 and not end['hasMore']
        assert end['nextOffset'] == export['totalCount'] and end['limit'] == 2
        assert json.loads(request(port, 'GET', transfer + f'/export/download?id={end["jobId"]}', cookie=cookie)[2]) == []
        assert 'hidden' not in api('GET', public + f'/detail?id={beta}', who=None)['data']['data']

        for kind, payload, state in (('import', 'reportJson', 'imported'), ('export', 'resultJson', 'finished')):
            for status in ('', state):
                path = transfer + '/' + kind + '/jobs?' + urlencode({'limit': 2, 'status': status})
                full = api('GET', path)
                summary = api('GET', path + '&summary=1')
                assert api('GET', path + '&summary=0') == full
                assert len(full['data']) == 2
                for row in full['data']:
                    assert row.pop(payload) and row['operatorId'] and row['finishTimeText']
                assert summary == full

        def counts():
            tables = ('content_item', 'content_import_job', 'content_export_job', 'content_import_payload',
                      'content_background_task', 'transfer_probe')
            return [rows('SELECT COUNT(*) FROM ' + table) for table in tables]

        baseline = counts()
        for bad in ({'conflictMode': 'update\0other'}, {'conflictMode': False},
                    {'sourceName': 'test\0suffix'}, {'sourceName': None}):
            payload = dict(items=[{'id': beta, 'title': 'unwanted edit'}], confirm=True, **bad)
            for path in ('preview', 'commit'):
                api('POST', transfer + '/import/' + path, payload, ok=False)
            if 'sourceName' in bad:
                api('POST', transfer + '/import/stage', payload, ok=False)
        assert rows('SELECT title FROM content_item WHERE id=?', (beta,)) == [('edited beta',)]
        # Only an omitted field list or [] may select all fields.
        for fields in (None, 'title', ['title', 7], ['title\0suffix']):
            for path in ('field-plan', 'export/json', 'import/preview', 'import/commit'):
                api('POST', transfer + '/' + path,
                    {'fields': fields, 'items': [{'title': 'ignored'}], 'confirm': True}, ok=False)
        assert api('POST', transfer + '/field-plan', {'fields': []})['data']['allFields']
        assert counts() == baseline
        change("CREATE TRIGGER test_task BEFORE INSERT ON content_background_task BEGIN SELECT RAISE(ABORT,'test task'); END")
        batch([{'title': 'rolled back'}], ok=False)
        api('POST', transfer + '/import/stage', {'items': []}, ok=False)
        api('POST', transfer + '/export/json', {'fields': ['title']}, ok=False)
        assert counts() == baseline
        assert search('rolled back') == []
        change('DROP TRIGGER test_task')
        change("CREATE TRIGGER test_abort_batch BEFORE INSERT ON content_item "
               "WHEN NEW.title='force rollback' BEGIN SELECT RAISE(ROLLBACK,'test transaction'); END")
        batch([{'title': 'first fatal row'}, {'title': 'force rollback'}], ok=False)
        assert search('first fatal row') == [] and rows("SELECT title FROM transfer_probe WHERE title='first fatal row'") == []
        change('DROP TRIGGER test_abort_batch')

        model['fields'][-1].pop('public')
        model['capabilities'].append({'key': CONTENT_COMPAT_PACK})
        build('managed-compat')
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert any(row['id'] == partial['jobId'] for row in api('GET', transfer + '/import/jobs?status=partial_failed')['data'])
        assert rows('SELECT f_points FROM content_item WHERE id=?', (beta,)) == [(55,)]

        trial = [{'title': 'Before'}, {'id': beta, 'title': 'Rejected', 'score': 99}, {'title': 'After'}]
        baseline = counts()
        for table, condition, cause in [('audit_log', "new.summary='Rejected'", "ROLLBACK,'lost batch'"),
                                        ('background_task', '1', 'IGNORE'), ('import_job', '1', "ABORT,'job failed'")]:
            change(f'CREATE TRIGGER reject_batch BEFORE INSERT ON content_{table} WHEN {condition} '
                   f'BEGIN SELECT RAISE({cause}); END')
            try:
                batch(trial, mode='update', ok=False)
                assert counts() == baseline
            finally:
                change('DROP TRIGGER reject_batch')
        change("CREATE TRIGGER reject_one BEFORE INSERT ON content_audit_log "
               "WHEN new.summary='Rejected' BEGIN SELECT RAISE(IGNORE); END")
        try:
            source = 'source "quoted"\\file'
            result = batch(trial, mode='update', sourceName=source)
            assert result['jobStatus'] == 'partial_failed' and [r['ok'] for r in result['data']] == [True, False, True]
            assert result['data'][1]['contentId'] == 0 and result['data'][1]['data'] == trial[1]
            assert rows('SELECT f_points FROM content_item WHERE id=?', (beta,)) == [(55,)]
            payload, = rows('SELECT payload_json FROM content_background_task WHERE id=?', (result['backgroundTaskId'],))[0]
            assert json.loads(payload)['sourceName'] == source
        finally:
            change('DROP TRIGGER reject_one')
        model['capabilities'].pop()
        model['fields'][-1]['public'] = False
        build('native-core')
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert request(port, 'GET', transfer + f'/import/staged/download?id={staged["jobId"]}', cookie=cookie)[2] == new_bytes
        assert json.loads(request(port, 'GET', transfer + f'/export/download?id={export["jobId"]}', cookie=cookie)[2]) == export['data']

    print('native transfer upgrade, private staging, typed export, batch rollback and post-commit callbacks passed')


if __name__ == '__main__':
    main()
