"""Generate, load and upgrade content forms using a real xs plugin and private SQLite."""

from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import json
import sqlite3
import time
from urllib.parse import urlencode

from mainline_recovery_e2e import server, spare_port
from smoke import CONTENT_COMPAT_PACK, PASSWORD, ROOT, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.nativeform'
    folder = site / 'plugin' / xid
    database = site / 'data/db/plugin' / xid / 'plugin.db'
    admin, form = f'/admin/api/plugin/{xid}', f'/admin/api/plugin/{xid}/form'
    public = f'/api/plugin/{xid}/form/submit'
    view = f'/admin/view/plugin/{xid}/pack/content_form'
    options = {'maxRequestBytes': 8192, 'maxSubmissionBytes': 1024, 'ipWindowLimit': 3, 'ipWindowSeconds': 30,
               'minSubmitSeconds': 2, 'maxFields': 5, 'maxListRows': 50, 'maxExportRows': 100, 'maxNotificationStatEvents': 2}
    model = {'xid': xid, 'title': 'Native forms', 'fields': [{'name': 'title', 'type': 'text'}],
             'capabilities': [{'key': 'content.access'}, {'key': 'content.audit-log'}, {'key': 'content.form', 'config': options},
                              {'key': CONTENT_COMPAT_PACK}]}
    schema = {'required': ['email'], 'fields': [
        {'name': 'email', 'type': 'email', 'maxLength': 120},
        {'name': 'code', 'type': 'text', 'required': True, 'pattern': '[A-Z]{2}[0-9]{2}', 'minLength': 4},
        {'name': 'qty', 'type': 'integer', 'min': 2, 'max': 10},
        {'name': 'choices', 'type': 'array', 'minItems': 1, 'maxItems': 2,
         'component': {'props': {'options': [{'key': 'a', 'label': 'A'}, 2]}}},
        {'name': 'confirmed', 'type': 'bool'},
    ]}
    valid = {'email': 'reader@example.test', 'code': 'AB12', 'qty': '2', 'choices': ['a', '2'], 'confirmed': True}

    def rows(sql, params=()):
        with closing(sqlite3.connect(database)) as db:
            return db.execute(sql, params).fetchall()

    def execute(sql, params=()):
        with closing(sqlite3.connect(database)) as db, db:
            db.execute(sql, params)

    def counts():
        return tuple(rows(f'SELECT COUNT(*) FROM {table}')[0][0] for table in
                     ('content_form_submission', 'content_form_notification', 'content_background_task'))

    with server(site, port):
        def login(username):
            _, headers, raw = request(port, 'POST', '/admin/login',
                                      {'username': username, 'password': client_hash(username, PASSWORD)})
            assert json.loads(raw)['result'], raw
            return headers['Set-Cookie'].split(';')[0]

        cookie = login(USER)

        def api(method, path, body=None, *, ok=True, who=cookie):
            status, _, raw = request(port, method, path, body, who)
            assert status == 200, (path, status, raw[:500])
            reply = json.loads(raw)
            assert reply['result'] is ok, (path, reply)
            return reply

        def build(engine):
            api('POST', '/admin/content/save', model)
            api('POST', '/admin/content/generate', {'xid': xid})
            manifest = json.loads((folder / 'plugin.json').read_bytes())
            assert manifest['runtime']['contentEngine'] == engine
            return manifest

        def save_definition(key, *, id_=0, content=0, definition=schema, status=1, success=True):
            return api('POST', form + '/save', {'id': id_, 'formKey': key, 'title': f'Form {key}',
                'contentId': content, 'schemaJson': json.dumps(definition), 'status': status}, ok=success)

        def submit(data=valid, *, key='contact', ok=True, **details):
            return api('POST', public, {'formKey': key, 'data': data, **details}, ok=ok, who=None)

        def listing(path, **filters):
            return api('GET', form + path + '?' + urlencode(filters))

        build('managed-compat')
        api('POST', '/admin/plugin/enable', {'name': xid})
        assert 'idx_form_submission_ip_time' in {row[1] for row in rows('PRAGMA index_list(content_form_submission)')}
        open_id, private_id, draft_id = [
            api('POST', admin + '/save', {'isDraft': draft, 'data': {'title': title}})['id']
            for title, draft in [('Open', False), ('Private', False), ('Draft', True)]
        ]
        save_definition('contact', content=open_id)
        legacy_form = listing('/list')['data'][0]['id']
        now_ms = time.time_ns() // 1_000_000
        for start in (now_ms, now_ms + 62135596800000):
            assert 'too quickly' in submit(startedAt=start, ok=False)['message']
        legacy = submit(startedAt=now_ms - 3000)['submissionId']
        for _ in range(2):
            execute('INSERT INTO content_form_submission(form_id,content_id,data_json,ip,status,create_time) '
                    'SELECT form_id,content_id,data_json,ip,status,create_time-3000 FROM content_form_submission WHERE id=?',
                    (legacy,))
        assert 'rate limit' in submit(ok=False)['message']
        execute('DELETE FROM content_form_submission WHERE id>?', (legacy,))
        legacy_notification = listing('/notification/list')['data'][0]['id']
        assert counts() == (1, 1, 1)
        execute('ALTER TABLE content_form_submission DROP COLUMN process_note')
        execute('ALTER TABLE content_form_submission DROP COLUMN processed_by')
        execute('ALTER TABLE content_form_submission DROP COLUMN process_time')
        with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
            grants = dict(db.execute('SELECT name,id FROM auth WHERE plugin_xid=? AND isDelete=0', (xid,)))
            form_view, form_manage, form_export = [grants[f'{xid}.form.{key}'] for key in ('view', 'manage', 'export')]
            assert len({form_view, form_manage, form_export}) == 3
            db.execute("UPDATE role SET authList=? WHERE name='smoke-denied'", (json.dumps([1, form_view]),))
        viewer = login(USER + '_denied')

        model['capabilities'].pop()
        manifest = build('native-core')
        native = 'generated/packs/content.form/native/'
        for name in ('form.h', 'form_internal.h', 'form_store.c', 'form_schema.c', 'form_submit.c', 'form_admin.c',
                     'form_notification.c', 'workbench.html.tpl', 'queries.sql'):
            assert (folder / (native + name)).read_bytes() == (ROOT / 'content/capability-pack/content.form/native' / name).read_bytes()
            if name.endswith('.c'):
                assert native + name in manifest['build']['sources']
        entry = (folder / 'generated/main.c').read_text(encoding='utf-8')
        assert '#include "packs/content.form/native/form.h"' in entry and 'content_form_submission' not in entry
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert listing('/list', limit=900)['limit'] == 50
        original = listing('/submission/list', formId=legacy_form)['data'][0]
        assert original['id'] == legacy and original['processTime'] == 0
        assert listing('/notification/list')['data'][0]['id'] == legacy_notification
        assert request(port, 'GET', view)[0] == 302
        assert b'data-form-workbench' in request(port, 'GET', view, cookie=cookie)[2]
        assert b'data-designer' in request(port, 'GET', view, cookie=cookie)[2]
        asset = f'/plugin-static/{xid}/content-packs/content.form/native/workbench.js'
        assert b'function showSchema' in request(port, 'GET', asset)[2]

        assert api('GET', form + '/list', who=viewer)['data'][0]['id'] == legacy_form
        assert request(port, 'GET', view, cookie=viewer)[0] == 200
        assert request(port, 'GET', form + '/submission/export', cookie=viewer)[0] == 403
        assert request(port, 'POST', form + '/delete', {'id': legacy_form}, viewer)[0] == 403

        save_definition('private', content=private_id)
        save_definition('draft', content=draft_id)
        save_definition('disabled', status=0)
        save_definition('free', definition={})
        free = next(row['id'] for row in listing('/list')['data'] if row['formKey'] == 'free')
        api('POST', admin + '/access/rule/save', {'contentId': private_id, 'accessMode': 'private', 'status': 1})
        for key in ('private', 'draft'):
            assert submit(key=key, ok=False)['message'] == 'content item not found'
            assert submit(key=key, contentId=open_id, ok=False)['message'] == 'content item not found'
        assert submit(key='free', contentId=private_id, ok=False)['message'] == 'content item not found'
        assert submit(key='disabled', ok=False)['message'] == 'form not found'
        assert submit(formId=99_999, ok=False)['message'] == 'form not found'
        assert submit([], ok=False)['message'] == 'invalid request body'
        assert submit({'email': None}, ok=False)['message'] == 'required fields missing: email'
        assert submit(dict(valid, email='bad'), ok=False)['message'] == 'email format is invalid'
        assert submit(dict(valid, qty=11), ok=False)['message'] == 'qty max is 10'
        assert submit(dict(valid, choices=['b']), ok=False)['message'] == 'choices option is invalid'
        assert submit(dict(valid, choices=['a', 'a', 2]), ok=False)['message'] == 'choices maxItems is 2'
        assert submit(dict(valid, confirmed='true'), ok=False)['message'] == 'confirmed type is invalid'
        assert submit(dict(valid, code='AB120'), ok=False)['message'] == 'code pattern is invalid'
        assert submit(dict(valid, large='x' * 1100), ok=False)['message'] == 'form submission is too large'
        assert submit(dict(valid, large='x' * 9000), ok=False)['message'] == 'form request body is too large'
        assert submit(_hp='filled', ok=False)['message'] == 'spam rejected'
        assert submit(startedAt=time.time_ns() // 1_000_000, ok=False)['message'] == 'form submitted too quickly'
        assert save_definition('bad', definition={'fields': [{'name': 'a'}, {'name': 'a'}]}, success=False)
        assert save_definition('bad', definition={'fields': [{'name': 'a', 'pattern': '['}]}, success=False)
        assert save_definition('bad', definition={'required': ['other'], 'fields': [{'name': 'a'}]}, success=False)
        assert save_definition('bad', definition={'fields': [{'name': str(i)} for i in range(6)]}, success=False)
        assert counts() == (1, 1, 1)

        current = submit(formId=legacy_form, startedAt=time.time_ns() // 1_000_000 - 2500)['submissionId']
        assert submit({}, key='free')['submissionId'] > current
        assert submit(ok=False)['message'] == 'form submission rate limit exceeded'
        execute('UPDATE content_form_submission SET create_time=create_time-31000')
        changed = dict(schema, fields=[dict(field, pattern='NEW[0-9]{2}') if field['name'] == 'code' else field for field in schema['fields']])
        save_definition('contact', id_=legacy_form, content=open_id, definition=changed)
        assert rows('SELECT schema_version FROM content_form WHERE id=?', (legacy_form,)) == [(1,)]
        assert submit(ok=False)['message'] == 'code pattern is invalid'
        execute('UPDATE content_form SET schema_json=? WHERE id=?', (json.dumps(schema), legacy_form))
        assert submit()['submissionId'] > current

        baseline = counts()
        execute("CREATE TRIGGER bad_form_notification BEFORE INSERT ON content_form_notification BEGIN SELECT RAISE(ABORT,'test blocked'); END")
        submit(ok=False)
        api('POST', form + '/submission/status', {'id': current, 'status': 2, 'processNote': 'try'}, ok=False)
        assert counts() == baseline and listing('/submission/list', status=2)['data'] == []
        execute('DROP TRIGGER bad_form_notification')
        execute("CREATE TRIGGER bad_form_task BEFORE INSERT ON content_background_task WHEN NEW.task_type LIKE 'content.form.%' BEGIN SELECT RAISE(ABORT,'test blocked'); END")
        submit(ok=False)
        api('POST', form + '/notification/replay', {'id': legacy_notification}, ok=False)
        assert counts() == baseline
        execute('DROP TRIGGER bad_form_task')
        execute("CREATE TRIGGER bad_form_audit BEFORE INSERT ON content_audit_log WHEN NEW.action LIKE 'form.%' BEGIN SELECT RAISE(ABORT,'test blocked'); END")
        api('POST', form + '/submission/status', {'id': current, 'status': 2}, ok=False)
        api('POST', form + '/notification/status', {'id': legacy_notification, 'status': 1}, ok=False)
        save_definition('rolledback', success=False)
        assert listing('/submission/list', status=2)['data'] == [] and counts() == baseline
        execute('DROP TRIGGER bad_form_audit')

        api('POST', form + '/submission/status', {'id': current, 'status': 4}, ok=False)
        api('POST', form + '/submission/status', {'id': current, 'status': 2, 'processNote': 'resolved'})
        processed = listing('/submission/list', formId=legacy_form, contentId=open_id, status=2)['data'][0]
        assert processed['id'] == current and processed['processNote'] == 'resolved' and processed['processTimeText']
        stats = listing('/submission/stats')['data']
        assert stats['totalCount'] == 4 and stats['processedCount'] == 1 and stats['formCount'] == 2
        assert stats['lastCreateTimeText'] and all(row['lastCreateTimeText'] for row in stats['statusStats'] + stats['formStats'])
        export = listing('/submission/export')
        assert export['limit'] == 100 and export['count'] == 4 and json.loads(export['json']) == export['data']

        read = api('POST', form + '/notification/status', {'id': legacy_notification, 'status': 1})
        assert read['readTime'] > 0 and read['readTimeText']
        notifications = listing('/notification/list', formId=legacy_form, contentId=open_id, status=1, event='form.submitted')['data']
        assert [row['id'] for row in notifications] == [legacy_notification]
        assert notifications[0]['createTimeText'] and notifications[0]['readTimeText'] == read['readTimeText']
        processed_notice = listing('/notification/list', formId=legacy_form, event='form.submission.processed')['data'][0]
        assert processed_notice['body'] == 'resolved'
        replay = api('POST', form + '/notification/replay', {'id': legacy_notification})
        assert replay['queued'] and replay['sourceEvent'] == 'form.submitted'
        task = api('GET', admin + f'/task/detail?id={replay["backgroundTaskId"]}')['rows'][0]
        assert task['status'] == 2 and json.loads(task['payload'])['newNotificationId'] == replay['newNotificationId']
        notifications = listing('/notification/stats')['data']
        assert notifications['totalCount'] == 6 and notifications['readCount'] == 1 and len(notifications['events']) == 2
        assert all(row['lastCreateTimeText'] for row in notifications['events'])

        execute('UPDATE content_form_submission SET create_time=create_time-31000')
        with ThreadPoolExecutor(max_workers=5) as pool:
            futures = [pool.submit(request, port, 'POST', public, {'formId': free, 'data': {}}) for _ in range(5)]
            messages = [json.loads(future.result()[2]) for future in futures]
        assert sum(item['result'] for item in messages) == 3, messages
        assert all(item['result'] or item['message'] == 'form submission rate limit exceeded' for item in messages)
        api('POST', form + '/delete', {'id': free})
        assert submit(formId=free, ok=False)['message'] == 'form not found'

        model['capabilities'].append({'key': CONTENT_COMPAT_PACK})
        build('managed-compat')
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert listing('/submission/list', status=2)['data'][0]['id'] == current
        save_definition('contact', id_=legacy_form, content=open_id, definition=changed)
        model['capabilities'].pop()
        build('native-core')
        api('POST', '/admin/plugin/reload', {'name': xid})
        execute('UPDATE content_form_submission SET create_time=create_time-31000')
        assert submit(ok=False)['message'] == 'code pattern is invalid'
        assert submit(dict(valid, code='NEW12'))['notificationSaved']
        assert listing('/notification/list', status=1)['data'][0]['id'] == legacy_notification

    print('native form upgrade, access, validation, rate limits, tasks, administration and rollback passed')


if __name__ == '__main__':
    main()
