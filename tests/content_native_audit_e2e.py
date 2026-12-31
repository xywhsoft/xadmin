"""Upgrade a populated audit-enabled site and exercise the native audit package."""

from contextlib import closing
import json
import sqlite3
import time
from urllib.parse import urlencode

from mainline_recovery_e2e import server, spare_port
from smoke import CONTENT_COMPAT_PACK, PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.native_audit'
    package = site / 'plugin' / xid
    database = site / 'data/db/plugin' / xid / 'plugin.db'
    api = f'/admin/api/plugin/{xid}'
    audit = api + '/audit-log'
    model = {
        'xid': xid, 'title': 'Audit migration',
        'fields': [{'name': 'title', 'type': 'text'}, {'name': 'score', 'type': 'integer'}, {'name': 'memo', 'type': 'text'}],
        'capabilities': [{'key': CONTENT_COMPAT_PACK},
                         {'key': 'content.audit-log', 'config': {'maxListRows': 50, 'maxCleanupRows': 100}}],
    }
    log = site / 'mainline-recovery.log'

    try:
        with server(site, port):
            _, headers, _ = request(port, 'POST', '/admin/login', {
                'username': USER, 'password': client_hash(USER, PASSWORD)})
            cookie = headers['Set-Cookie'].split(';')[0]

            def call(method, path, body=None, success=True):
                status, _, raw = request(port, method, path, body, cookie)
                data = json.loads(raw)
                assert status == 200 and data['result'] is success, (path, status, data)
                return data

            def build(expected):
                call('POST', '/admin/content/save', model)
                call('POST', '/admin/content/generate', {'xid': xid})
                manifest = json.loads((package / 'plugin.json').read_bytes())
                assert manifest['runtime']['contentEngine'] == expected
                return manifest

            def reject_invalid_cleanup():
                with closing(sqlite3.connect(database)) as db:
                    before = db.execute('SELECT * FROM content_audit_log ORDER BY id').fetchall()
                    for body in (b'{', {'limit': '1'}, {'keepDays': True}, {'keepDays': -1},
                                 {'keepDays': 2**63 - 1}, {'beforeTime': 10**17}):
                        call('POST', audit + '/cleanup', body, success=False)
                    assert before == db.execute('SELECT * FROM content_audit_log ORDER BY id').fetchall()

            build('managed-compat')
            call('POST', '/admin/plugin/enable', {'name': xid})
            old = call('POST', api + '/save', {'data': {'title': 'Legacy record', 'score': 2}})['id']
            legacy_row = call('GET', audit + '/list?action=content.create')['data'][0]
            assert legacy_row['targetId'] == old and legacy_row['summary'] == 'Legacy record'

            day = 86400000
            now = 62135596800000 + time.time_ns() // 1000000
            with closing(sqlite3.connect(database)) as db, db:
                db.executemany("INSERT INTO content_audit_log(action,create_time) VALUES(?,?)",
                               [('recent', now - 29 * day), ('expired', now - 100 * day)])
            reject_invalid_cleanup()
            with closing(sqlite3.connect(database)) as db:
                before = db.execute('SELECT * FROM content_audit_log ORDER BY id').fetchall()
                for table in ('content_audit_log', 'content_background_task'):
                    db.execute(f"CREATE TRIGGER reject_cleanup BEFORE INSERT ON {table} BEGIN SELECT RAISE(IGNORE); END")
                    call('POST', audit + '/cleanup', {'keepDays': 30}, success=False)
                    assert db.execute('SELECT * FROM content_audit_log ORDER BY id').fetchall() == before
                    assert not db.execute("SELECT 1 FROM content_background_task WHERE task_type='content.audit.cleanup'").fetchone()
                    db.execute('DROP TRIGGER reject_cleanup')
            cleanup = call('POST', audit + '/cleanup', {'keepDays': 30})
            assert cleanup['deletedCount'] == 1 and now - 30 * day <= cleanup['beforeTime'] < now - 29 * day
            assert call('GET', audit + '/list?action=recent')['data']
            assert not call('GET', audit + '/list?action=expired')['data']
            # Keep the migration fixture limited to the original content write.
            with closing(sqlite3.connect(database)) as db, db:
                db.execute("DELETE FROM content_audit_log WHERE action IN ('recent','audit.cleanup')")
                db.execute('DELETE FROM content_background_task WHERE id=?', (cleanup['backgroundTaskId'],))

            model['capabilities'].pop(0)
            manifest = build('native-core')
            sources = manifest['build']['sources']
            assert 'generated/packs/content.audit-log/native/audit_log.c' in sources
            generated = (package / 'generated/main.c').read_text(encoding='utf-8')
            assert '#include "packs/content.audit-log/native/audit_log.h"' in generated
            assert 'INSERT INTO content_audit_log' not in generated
            call('POST', '/admin/plugin/reload', {'name': xid})

            preserved = call('GET', audit + f'/detail?id={legacy_row["id"]}')['data']
            call('GET', audit + f'/detail?id={legacy_row["id"]:031d}9', success=False)
            assert preserved['targetId'] == old and preserved['detail']['score'] == 2
            page = f'/admin/view/plugin/{xid}/pack/content_audit_log'
            status, _, view = request(port, 'GET', page, cookie=cookie)
            assert status == 200 and f'data-xid="{xid}"'.encode() in view
            denied, _, unauthenticated = request(port, 'GET', audit + '/list')
            assert denied in (301, 302, 303, 401, 403, 404) and b'Legacy record' not in unauthenticated

            before, after = 'memo\0one\n中', 'memo\0two\n\n文'
            new = call('POST', api + '/save', {'isDraft': True, 'data': {'title': 'Native record', 'score': 4, 'memo': before}})['id']
            call('POST', api + '/save', {'id': new, 'data': {'title': 'Native revised', 'score': 8, 'memo': after}})
            updated = call('GET', audit + f'/list?action=content.update&targetId={new}&limit=999')['data']
            assert len(updated) == 1 and updated[0]['operatorType'] == 'admin' and updated[0]['ip']
            response = call('GET', audit + f'/detail?id={updated[0]["id"]}')['data']
            fields = {change['field']: change for change in response['detail']}
            memo = fields['memo']
            assert memo['before'] == memo['beforeValue'] == before and memo['after'] == memo['afterValue'] == after
            assert (memo['beforeLength'], memo['afterLength']) == (len(before.encode()), len(after.encode()))
            assert (memo['beforeLineCount'], memo['afterLineCount'], memo['diffMode']) == (2, 3, 'longText')
            assert fields['score']['beforeValue'] == 4 and fields['score']['afterValue'] == 8
            assert fields['title']['before'] == 'Native record' and fields['title']['after'] == 'Native revised'
            assert call('GET', audit + f'/list?action=content.publish&targetId={new}')['data']
            call('POST', api + '/delete', {'id': new})
            assert call('GET', audit + f'/list?action=content.delete&targetId={new}')['data']
            stats = call('GET', audit + '/stats')['data']
            assert stats['statLimit'] == 50 and stats['totalCount'] == 5 and stats['operatorCount'] == 1
            assert {'content.create', 'content.update', 'content.delete', 'content.publish'} == {
                row['action'] for row in stats['actionStats']}

            with closing(sqlite3.connect(database)) as db:
                with db:
                    db.execute("INSERT INTO content_audit_log(action,create_time) VALUES('old',1)")
                reject_invalid_cleanup()
                for failure in ("ABORT,'test'", "IGNORE"):
                    db.execute(f"CREATE TRIGGER reject_audit BEFORE INSERT ON content_audit_log BEGIN SELECT RAISE({failure}); END")
                    call('POST', api + '/save', {'data': {'title': 'Must roll back'}}, success=False)
                    assert not db.execute("SELECT 1 FROM content_item WHERE title='Must roll back'").fetchone()
                    call('POST', audit + '/cleanup', {'beforeTime': 2, 'limit': 1}, success=False)
                    assert db.execute("SELECT 1 FROM content_audit_log WHERE action='old'").fetchone()
                    assert not db.execute("SELECT 1 FROM content_background_task WHERE task_type='content.audit.cleanup'").fetchone()
                    db.execute('DROP TRIGGER reject_audit')
                with db:
                    db.execute("CREATE TRIGGER reject_task BEFORE INSERT ON content_background_task BEGIN SELECT RAISE(ABORT,'test'); END")
                call('POST', audit + '/cleanup', {'beforeTime': 2, 'limit': 1}, success=False)
                assert db.execute("SELECT count(*) FROM content_audit_log WHERE action='old'").fetchone()[0] == 1
                with db:
                    db.execute('DROP TRIGGER reject_task')

            cleaned = call('POST', audit + '/cleanup', {'beforeTime': 2, 'limit': 1})
            assert cleaned['deletedCount'] == 1 and cleaned['queued'] and cleaned['backgroundTaskId'] > 0
            tasks = call('GET', api + '/task/list?taskType=content.audit.cleanup&status=2')['data']
            assert len(tasks) == 1 and tasks[0]['id'] == cleaned['backgroundTaskId']
            task = call('GET', api + f'/task/detail?id={tasks[0]["id"]}')['rows'][0]
            assert task['createTimeText'] and task['createTimeText'] == task['updateTimeText'] == task['finishTimeText']
            assert json.loads(task['result']) == {'deleted': 1, 'beforeTime': 2, 'limit': 1}
            status, _, dashboard = request(port, 'GET', f'/admin/view/plugin/{xid}/tasks', cookie=cookie)
            assert status == 200 and b'data-filters' in dashboard and b'/task/' in dashboard
            assert call('GET', audit + '/list?action=audit.cleanup')['data'][0]['targetType'] == 'audit_log'

            call('POST', '/admin/plugin/reload', {'name': xid})
            assert call('GET', audit + f'/detail?id={legacy_row["id"]}')['data']['summary'] == 'Legacy record'

            # An exact filter must not match a shorter prefix or parse a partial detail.
            target, action = 't' * 63, 'a' * 95
            raw = '{}\0suffix'
            with closing(sqlite3.connect(database)) as db, db:
                db.execute('INSERT INTO content_audit_log(target_type,action) VALUES(?,?)', (target, action))
                row = db.execute('INSERT INTO content_audit_log(target_type,action,detail_json) VALUES(?,?,?)',
                                 (target + '中', action + '文', raw)).lastrowid
            for key, value in [('targetType', target + '中'), ('action', action + '文')]:
                url = audit + '/list?' + urlencode({key: value})
                res = call('GET', url)
                assert res[key] == value and [item['id'] for item in res['data']] == [row]
                assert not call('GET', url + 'x')['data']
            detail = call('GET', audit + f'/detail?id={row}')['data']
            assert detail['detailJson'] == raw and 'detail' not in detail

            # A limited page keeps the newest IDs at equal times for each filter combination.
            with closing(sqlite3.connect(database)) as db, db:
                ids = []
                for values in [('a', 17, 'edit'), ('b', 17, 'edit'), ('a', 18, 'edit'), ('a', 17, 'edit'), ('a', 17, 'save')]:
                    ids.append(db.execute("INSERT INTO content_audit_log(target_type,target_id,action,create_time) VALUES(?,?,?,?)",
                                          (*values, 10**14)).lastrowid)
            for query, order in [('', [4, 3]), ('action=edit', [3, 2]), ('targetId=17', [4, 3]),
                                 ('targetType=a', [4, 3]), ('targetType=a&targetId=17', [4, 3]),
                                 ('targetId=17&action=edit', [3, 1]), ('targetType=a&action=edit', [3, 2]),
                                 ('targetType=a&targetId=17&action=edit', [3, 0])]:
                rows = call('GET', audit + '/list?limit=2&' + query)['data']
                assert [r['id'] for r in rows] == [ids[i] for i in order]
    except Exception:
        print(log.read_text(encoding='utf-8', errors='replace')[-8500:])
        raise
    print('PASS imported audit history, native write snapshots, admin APIs and atomic cleanup')


if __name__ == '__main__':
    main()
