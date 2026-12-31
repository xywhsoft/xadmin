"""Generate both site presets and run native fields, downloads and durable publication."""

from contextlib import closing
import json
import sqlite3
import time
from urllib.parse import urlencode

from mainline_recovery_e2e import server, spare_port
from probe_attachment import multipart, post
from smoke import PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port)
    blog = '/admin/api/plugin/site.blog'
    downloads = '/admin/api/plugin/site.downloads'
    blog_db = site / 'data/db/plugin/site.blog/plugin.db'

    def login():
        _, headers, body = request(port, 'POST', '/admin/login', {
            'username': USER, 'password': client_hash(USER, PASSWORD),
        })
        assert json.loads(body)['result']
        return headers['Set-Cookie'].split(';')[0]

    def call(path, body=None, *, success=True, public=False):
        status, _, raw = request(port, 'GET' if body is None else 'POST', path, body, None if public else cookie)
        assert status == 200, (path, status, raw[:1000])
        value = json.loads(raw)
        assert value['result'] is success, (path, value)
        return value

    def sql(path, statement, values=()):
        with closing(sqlite3.connect(path)) as conn, conn:
            return conn.execute(statement, values).fetchall()

    def wait_job(id_, status):
        for _ in range(100):
            if sql(blog_db, 'SELECT status FROM content_background_task WHERE id=?', (id_,)) == [(status,)]:
                return
            time.sleep(.1)
        raise AssertionError(f'job {id_} did not reach status {status}')

    with server(site, port):
        cookie = login()
        presets = call('/admin/content/presets')['data']
        assert {preset['id'] for preset in presets} == {'blog-v1', 'downloads-v1'}
        blog_model = next(preset['model'] for preset in presets if preset['id'] == 'blog-v1')
        for preset in presets:
            model = preset['model']
            xid = model['xid']
            call('/admin/content/save', model)
            call('/admin/content/generate', {'xid': xid})
            manifest = json.loads((site / f'plugin/{xid}/plugin.json').read_bytes())
            assert manifest['runtime']['contentEngine'] == 'native-core'
            call('/admin/plugin/enable', {'name': xid})
            status, _, page = request(port, 'GET', f'/plugin/{xid}')
            assert status == 200 and preset['id'].encode() in page

        topic = call(blog + '/category/save', {'title': 'Notes', 'slug': 'notes', 'status': 1})['id']
        call(blog + '/category/save', {'title': 'Nested', 'slug': 'nested', 'parentId': topic}, success=False)
        system = call(downloads + '/category/save', {'title': 'System', 'slug': 'system', 'status': 1})['id']
        child = call(downloads + '/category/save', {'title': 'Tools', 'slug': 'tools', 'parentId': system, 'status': 1})['id']

        clip = b'fixture attachment payload'
        ctype, body = multipart({'modelName': 'site.downloads', 'allowHotlink': '1'}, 'file', 'release.zip', clip)
        status, raw = post(port, '/admin/attachment/upload', cookie, ctype, body)
        reply = json.loads(raw)
        assert status == 200 and reply['result'], reply
        file = reply['data']
        release = {'title': 'Print Utility', 'summary': 'Ready for download', 'version': '2.0', 'files': [file]}
        call(downloads + '/save', {'data': dict(release, files='wrong')}, success=False)
        call(downloads + '/save', {'data': dict(release, files=[])}, success=False)
        item = call(downloads + '/save', {'categoryId': child, 'data': release})['id']
        detail = call(f'/api/plugin/site.downloads/detail?id={item}', public=True)['data']['data']
        assert detail['files'] == [file]
        status, _, html = request(port, 'GET', f'/plugin/site.downloads/detail?id={item}')
        assert status == 200 and file['url'].encode() in html and b'release.zip' in html, html[:1000]
        assert request(port, 'GET', file['url'])[::2] == (200, clip)
        download_db = site / 'data/db/plugin/site.downloads/plugin.db'
        assert sql(download_db, "SELECT name FROM sqlite_schema WHERE name='idx_cms_sort_version'")
        assert json.loads(sql(download_db, 'SELECT f_files FROM content_item WHERE id=?', (item,))[0][0]) == [file]

        bad = {'xid': 'qa.invalid_rules', 'title': 'Check preflight', 'fields': [
            {'name': 'title', 'type': 'text', 'validation': {'unknown': 1}},
            {'name': 'private_note', 'type': 'text', 'public': False},
        ]}
        advisor = call('/admin/content/advisor', bad)['data']
        assert advisor['status'] == 'error' and any(item.get('field') == 'title' for item in advisor['items'])
        call(blog + '/save', {'data': {'title': 'x' * 121}}, success=False)

        sql(blog_db, "CREATE TRIGGER job_fault BEFORE INSERT ON content_job_queue BEGIN SELECT RAISE(ABORT,'fixture'); END")
        call(blog + '/save', {'data': {'title': 'Rolled back', 'slug': 'rolled-back'}}, success=False)
        assert not sql(blog_db, "SELECT 1 FROM content_item WHERE title='Rolled back'")
        sql(blog_db, 'DROP TRIGGER job_fault')
        sql(blog_db, 'CREATE TRIGGER keep_job_pending AFTER INSERT ON content_job_queue BEGIN '
                     'UPDATE content_job_queue SET due=9223372036854775807 WHERE id=new.id; END')
        job_item = call(blog + '/save', {'categoryId': topic, 'data': {'title': 'Persisted post', 'slug': 'persisted',
                                                                     'content': 'old article text'}})['id']
        call(blog + '/save', {'id': job_item, 'categoryId': topic, 'data': {'title': 'Persisted post', 'slug': 'persisted',
                                                                          'content': 'current article text'}})
        jobs = sql(blog_db, 'SELECT id FROM content_job_queue WHERE active=1')
        assert len(jobs) == 1
        job_id = jobs[0][0]
        url = f'/plugin-static/site.blog/content/{job_item}.html'
        assert request(port, 'GET', url)[0] == 404

    # A skipped task update must roll back the lease before a handler can run.
    sql(blog_db, "CREATE TRIGGER skip_claim BEFORE UPDATE OF attempt_count ON content_background_task "
                 "BEGIN SELECT RAISE(IGNORE); END")
    try:
        sql(blog_db, 'UPDATE content_job_queue SET lease=1,attempts=1 WHERE id=?', (job_id,))
    except sqlite3.IntegrityError as exc:
        assert 'synchronize task claim' in str(exc)
    else:
        raise AssertionError('lease changed despite an ignored task update')
    assert sql(blog_db, 'SELECT lease,attempts FROM content_job_queue WHERE id=?', (job_id,)) == [(0, 0)]
    sql(blog_db, 'DROP TRIGGER skip_claim')
    sql(blog_db, 'UPDATE content_job_queue SET due=0,lease=1,attempts=1 WHERE id=?', (job_id,))

    with server(site, port):
        cookie = login()
        # Hold the write lock across a full periodic poll. Login belongs to
        # the host and should proceed while the job tries to claim its lease.
        with closing(sqlite3.connect(blog_db)) as writer:
            writer.execute('BEGIN IMMEDIATE')
            writer.execute('UPDATE content_job_queue SET due=0 WHERE id=?', (job_id,))
            until = time.monotonic() + 2.4
            while time.monotonic() < until:
                started = time.monotonic()
                assert request(port, 'GET', '/admin/login')[0] == 200
                assert time.monotonic() - started < 1.5, 'a content job blocked an unrelated request'
                time.sleep(.1)
            writer.commit()
        wait_job(job_id, 2)
        assert sql(blog_db, 'SELECT active,lease,attempts FROM content_job_queue WHERE id=?', (job_id,)) == [(0, 0, 2)]
        status, _, html = request(port, 'GET', url)
        assert status == 200 and b'current article text' in html and b'old article text' not in html
        status, _, html = request(port, 'GET', f'/plugin/site.blog/detail?id={job_item}')
        assert status == 200 and b'current article text' in html and b'blog-v1' in html
        row = call(blog + '/task/list?taskType=content.static.publish')['data'][0]
        assert (row['id'], row['attemptCount'], row['retryCount']) == (job_id, 2, 0)
        call(blog + '/task/create', {'taskType': 'content.static.publish', 'targetType': 'content', 'targetId': job_item}, success=False)

        rule = {'name': 'Second rule', 'pathPattern': '/retry/{id}.html', 'status': 1}
        rule['id'] = call(blog + '/static/rule/save', rule)['id']
        retry_item = call(blog + '/save', {'data': {'title': 'Retry demo', 'slug': 'retry-demo', 'content': 'retried body'}})['id']
        retry_id, = sql(blog_db, 'SELECT id FROM content_background_task WHERE target_id=? AND task_type=?',
                        (retry_item, 'content.static.publish'))[0]
        call(blog + '/static/rule/save', dict(rule, status=0))
        sql(blog_db, 'UPDATE content_job_queue SET due=0 WHERE id=?', (retry_id,))
        wait_job(retry_id, -1)
        assert sql(blog_db, 'SELECT attempts FROM content_job_queue WHERE id=?', (retry_id,)) == [(3,)]
        row, = call(blog + f'/task/detail?id={retry_id}')['rows']
        assert (row['attemptCount'], row['retryCount']) == (3, 0)
        call(blog + '/static/rule/save', rule)
        sql(blog_db, "CREATE TRIGGER skip_reset BEFORE UPDATE OF attempt_count ON content_background_task "
                     "WHEN new.attempt_count=0 BEGIN SELECT RAISE(IGNORE); END")
        call(blog + '/task/retry', {'id': retry_id}, success=False)
        assert sql(blog_db, 'SELECT active,attempts,status,attempt_count,retry_count FROM content_job_queue '
                            'JOIN content_background_task USING(id) WHERE id=?', (retry_id,)) == [(0, 3, -1, 3, 0)]
        sql(blog_db, 'DROP TRIGGER skip_reset')
        call(blog + '/task/retry', {'id': retry_id})
        wait_job(retry_id, 2)
        row, = call(blog + f'/task/detail?id={retry_id}')['rows']
        assert (row['attemptCount'], row['retryCount']) == (1, 1)
        assert b'retried body' in request(port, 'GET', f'/plugin-static/site.blog/retry/{retry_item}.html')[2]

        cancel_item = call(blog + '/save', {'data': {'title': 'Cancel demo', 'slug': 'cancel-demo'}})['id']
        cancel_id, = sql(blog_db, 'SELECT id FROM content_background_task WHERE target_id=? AND task_type=?',
                         (cancel_item, 'content.static.publish'))[0]
        call(blog + '/task/cancel', {'id': cancel_id})
        assert sql(blog_db, 'SELECT active FROM content_job_queue WHERE id=?', (cancel_id,)) == [(0,)]
        assert sql(blog_db, 'SELECT status FROM content_background_task WHERE id=?', (cancel_id,)) == [(-2,)]

        # Older compatibility code changed only the visible task state. Test
        # both mismatches without ever allowing a legacy retry to run silently.
        legacy_item = call(blog + '/save', {'data': {'title': 'Legacy cancel', 'slug': 'legacy-cancel'}})['id']
        legacy_id, = sql(blog_db, 'SELECT id FROM content_background_task WHERE target_id=? AND task_type=?',
                          (legacy_item, 'content.static.publish'))[0]
        call(blog + '/task/retry', {'id': legacy_id}, success=False)
        sql(blog_db, 'UPDATE content_background_task SET status=-2 WHERE id=?', (legacy_id,))
        sql(blog_db, 'UPDATE content_background_task SET status=0 WHERE id=?', (cancel_id,))

    with closing(sqlite3.connect(blog_db)) as db, db:
        db.executescript('DROP INDEX idx_content_background_task_feed; CREATE INDEX idx_content_background_task_recent '
                         'ON content_background_task(update_time DESC,id DESC);')
        prefix = 'q' * 95
        db.executemany("INSERT INTO content_background_task(task_type,target_type,status,target_id) VALUES(?,?,2,?)",
                       [(prefix, prefix, 10), (prefix + '中', prefix + '文', 11)])
        db.executemany("INSERT INTO content_background_task(task_type,target_type,status,target_id,update_time) "
                       "VALUES('qa.archive',?,?,?,64000000000000)", [('x', 0, 1), ('x', 2, 2), ('y', 0, 3), ('x', 0, 4)])

    with server(site, port):
        cookie = login()
        assert sql(blog_db, 'SELECT active,due,lease FROM content_job_queue WHERE id=?', (legacy_id,)) == [(0, 0, 0)]
        assert not sql(blog_db, "PRAGMA index_info(idx_content_background_task_recent)")
        assert sql(blog_db, "PRAGMA index_info(idx_content_background_task_feed)")
        history = blog + '/task/list?taskType=qa.archive&targetType=x&status=0'
        pending = call(history)['data']
        assert [r['targetId'] for r in pending] == [4, 1]
        assert pending[0]['updateTimeText'] and not pending[0]['finishTimeText']
        assert [r['targetId'] for r in call(history + '&limit=1')['data']] == [4]
        columns = ('id', 'taskType', 'targetType', 'targetId', 'status', 'progress', 'finishTimeText')
        for path in (history, blog + '/task/list?limit=3&status=2'):
            full = call(path)
            summary = call(path + '&summary=1')
            assert full['data'] and summary == dict(full, data=[{k: r[k] for k in columns} for r in full['data']])
            assert call(path + '&summary=0') == full
            first = full['data'][0]
            assert call(blog + f'/task/detail?id={first["id"]}&summary=1')['rows'] == [first]
        for key, value in [('taskType', prefix + '中'), ('targetType', prefix + '文')]:
            url = blog + '/task/list?' + urlencode({key: value})
            assert [r['targetId'] for r in call(url)['data']] == [11]
            assert not call(url + 'x')['data']
        stranded, = call(blog + f'/task/detail?id={cancel_id}')['rows']
        assert stranded['status'] == -2 and 'retry from the native capability' in stranded['error']
        call(blog + '/save', {'id': legacy_item, 'data': {'title': 'New job', 'slug': 'legacy-cancel'}})
        successor, = sql(blog_db, 'SELECT id FROM content_job_queue WHERE active=1 AND dedupe='
                                 '(SELECT dedupe FROM content_job_queue WHERE id=?)', (legacy_id,))[0]
        assert successor != legacy_id
        call(blog + '/task/retry', {'id': legacy_id}, success=False)

        # A generated compat package keeps the native queue dormant, but can
        # cancel an archived pending static job without pinning its dedupe key.
        extra = {'name': 'legacyNote', 'type': 'text', 'validation': {'legacyExtension': 1}}
        call('/admin/content/save', dict(blog_model, fields=blog_model['fields'] + [extra]))
        call('/admin/content/generate', {'xid': 'site.blog'})
        generated = json.loads((site / 'plugin/site.blog/plugin.json').read_bytes())
        assert generated['runtime']['contentEngine'] == 'managed-compat'
        call('/admin/plugin/reload', {'name': 'site.blog'})
        call(blog + '/task/cancel', {'id': successor})
        assert sql(blog_db, 'SELECT active,lease FROM content_job_queue WHERE id=?', (successor,)) == [(0, 0)]
        call(blog + '/task/retry', {'id': successor}, success=False)
        assert sql(blog_db, 'SELECT status FROM content_background_task WHERE id=?', (successor,)) == [(-2,)]

    print('PASS blog and download presets, typed fields, downloads, queue rollback, deduplication and restart recovery')


if __name__ == '__main__':
    main()
