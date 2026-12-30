# -*- coding: utf-8 -*-
"""notify 家族功能探针：管理员发送 → 会员列表/未读/详情/已读/删除 + 管理列表。"""
import json
import socketserver
import sqlite3
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from mainline_recovery_e2e import server, spare_port
from write_regression import without_audit
import smoke


def enable_mail(target, concurrency=None):
    config = target / 'data/options/global.json'
    settings = json.loads(config.read_bytes())
    for group in settings['classList']:
        for option in group.get('options', []):
            if option.get('name') == 'mail_enabled':
                option['value'] = True
            if concurrency and option.get('name') == 'mail_queue_concurrency':
                option['value'] = concurrency
    config.write_text(json.dumps(settings, ensure_ascii=False), encoding='utf-8')


def check_smtp(port, cookie, tls_dir):
    # Real xsmtp client. Only accept mail on this disposable loopback socket.
    class Capture(socketserver.StreamRequestHandler):
        timeout = 5

        def handle(self):
            self.wfile.write(b'220 local fixture\r\n')
            for line in self.rfile:
                commands.append(line.rstrip())
                if line == b'QUIT\r\n':
                    self.wfile.write(b'221 bye\r\n')
                    return
                if line == b'DATA\r\n':
                    self.wfile.write(b'354 send message\r\n')
                    for part in self.rfile:
                        if part == b'.\r\n':
                            break
                self.wfile.write(b'250 OK\r\n')

    def post(path, data):
        return json.loads(smoke.request(port, 'POST', path, data, cookie)[2])

    with socketserver.TCPServer(('127.0.0.1', 0), Capture) as smtp, ThreadPoolExecutor(1) as pool:
        smtp.timeout = 10
        cfg = dict(mail_from_email='sender@example.invalid', smtp_host='127.0.0.1', smtp_port=smtp.server_address[1],
                   smtp_auth=False, smtp_timeout_sec=5, smtp_secure='none')
        assert post('/admin/form', {'source': 'option', 'file': 'global.json', 'data': cfg})['result']
        address = 'alice@' + 'a' * 60 + '.' + 'b' * 60 + '.invalid'
        for suffix in ('', '?to=' + address.replace('@', '%40')):
            commands = []
            receiver = pool.submit(smtp.handle_request)
            result = post('/admin/option/tool/test-smtp' + suffix, {'to': 'other@example.invalid' if suffix else address})
            receiver.result()
            assert result['result'] and commands[1:4] == [
                b'MAIL FROM:<sender@example.invalid>', f'RCPT TO:<{address}>'.encode(), b'DATA'], (result, commands)
        if tls_dir:
            import ssl
            from sms_unit import native_fixture
            issuer = native_fixture(tls_dir)
            issuer.shutdown()
            issuer.server_close()
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            ctx.minimum_version = ctx.maximum_version = ssl.TLSVersion.TLSv1_2
            ctx.load_cert_chain(tls_dir / 'leaf.pem', tls_dir / 'leaf.key')
            smtp.socket = ctx.wrap_socket(smtp.socket, server_side=True)
            for strict in (False, True):
                commands = []
                cfg.update(smtp_secure='ssl', smtp_verify_peer=strict)
                assert post('/admin/form', {'source': 'option', 'file': 'global.json', 'data': cfg})['result']
                receiver = pool.submit(smtp.handle_request)
                result = post('/admin/option/tool/test-smtp', {'to': 'local@example.invalid'})
                receiver.result()
                assert result['result'] == (not strict) and (not commands if strict else b'DATA' in commands)
            print('PASS strict SMTP rejects the untrusted fixture before any mail command')
    print('PASS loopback SMTP envelope sender and complete recipient in query and request body')


def check_worker():
    port = spare_port()
    target = smoke.fixture(port)
    mail = target / 'modules/mail.h'
    source = mail.read_text(encoding='utf-8')
    hold = target / 'temp/hold'
    hold.touch()
    probe = target / 'temp/probe'
    # Keep the actual queue and SQLite connection. Replace both transport entry points.
    for name, code in [('Mail_RuntimeInit', 'memset(rt,0,sizeof(*rt)); return true;'),
                       ('Mail_SendOne', f"""
        bool test = !strcmp(toEmail, "probe@example.invalid");
        if (test) xrtFileDelete("{probe.as_posix()}");
        for (int i=0; i<400 && (test || !strcmp(subject,"wait")) && xrtFileExists("{hold.as_posix()}"); i++) xrtSleep(25);
        if (test && xrtFileExists("{hold.as_posix()}")) return false;
        if (test) {{ snprintf(error,errorCap,"smtp \\"quoted\\"\\r\\ndetail"); return false; }}
        if (!strcmp(subject, "manual")) return Mail_GetInt(cfg, "mail_rate_limit_per_minute", 0) == 17;
        if (Mail_GetInt(cfg, "mail_rate_limit_per_minute", 0) != 60) return false;
        if (!strcmp(subject, "retry")) {{ snprintf(error,errorCap,"test"); return false; }}
        return !strcmp(toEmail,"test@example.invalid") && !strcmp(textBody,"text") && !strcmp(htmlBody,"html");""")]:
        start = source.index('\n{', source.index('static bool ' + name + '('))
        source = source[:start] + '\n{\n' + code + source[source.index('\n}', start):]
    if 'xrtSmtpClientOpen(' in source or 'xrtNetEngineCreate(' in source:
        raise RuntimeError('Mail transport was not isolated')
    # Observe the new worker deferring a real batch without relying on reload timing.
    deferred = target / 'temp/deferred'
    source = source.replace('if (!locked) {', f'if (!locked) {{ xrtFileDelete("{deferred.as_posix()}");', 1)
    # Release each competing transaction only after a real result write timed out.
    blocked = target / 'temp/blocked'
    retry = 'begin = "BEGIN EXCLUSIVE";'
    assert source.count(retry) == 1
    source = source.replace(retry, retry + f' xrtFileDelete("{blocked.as_posix()}");')
    mail.write_text(source, encoding='utf-8')
    enable_mail(target, concurrency=1)  # These first delivery and retry checks require serial order.
    with closing(sqlite3.connect(target / 'data/db/main.db')) as db, db:
        db.executemany("INSERT INTO mail_task(id,toEmail,subject,textBody,htmlBody,maxRetryCount) "
                       "VALUES(?,'test@example.invalid',?,'text','html',3)",
                       enumerate(('wait', 'retry', 'skip', 'no-log', 'success'), 1))
        # Mix both sides of the zero-time range. Delivery still follows task ID.
        db.executemany('UPDATE mail_task SET nextRetryAt=? WHERE id=?', [(1, 2), (-1, 5)])
        db.execute("UPDATE mail_task SET status='sending',updateTime=1 WHERE id=5")
        db.execute("INSERT INTO mail_task(id,status,updateTime) VALUES(8,'sending',9223372036854775000)")
        db.execute("CREATE TRIGGER reject_log BEFORE INSERT ON mail_log WHEN NEW.taskId=4 "
                   "BEGIN SELECT RAISE(ROLLBACK,'fixture'); END")
        db.execute("INSERT INTO mail_task(id,nextRetryAt) VALUES(6,9223372036854775000)")
    with server(target, port), closing(sqlite3.connect(target / 'data/db/main.db', timeout=.5)) as db:
        _, headers, _ = smoke.request(port, 'POST', '/admin/login', {'username': smoke.USER,
            'password': smoke.client_hash(smoke.USER, smoke.PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def status():
            return json.loads(smoke.request(port, 'GET', '/admin/member/mail/status', cookie=cookie)[2])['data']

        def wait_for(query):
            for _ in range(300):
                if db.execute(query).fetchone():
                    return
                time.sleep(.02)
            raise AssertionError(query)

        def finished():
            for _ in range(100):
                result = status()
                if not result['running']:
                    return result
                time.sleep(.02)
            raise AssertionError(result)

        def release_delivery(begin):
            blocked.touch()
            db.execute(begin)
            try:
                assert db.execute("SELECT 1 FROM mail_task WHERE status='sending'").fetchone()
                hold.unlink()
                for _ in range(250):
                    if not blocked.exists():
                        return
                    time.sleep(.02)
                raise AssertionError(begin)
            finally:
                db.rollback()

        wait_for("SELECT 1 FROM mail_task WHERE id=1 AND status='sending'")
        assert status()['running']
        _, _, data = smoke.request(port, 'POST', '/admin/form', {'source': 'option', 'file': 'global.json',
            'data': {'mail_rate_limit_per_minute': 17}}, cookie)
        assert json.loads(data)['result'] and status()['batchLimit'] == 17
        db.execute('DELETE FROM mail_task WHERE id=3')
        db.commit()  # the waiting delivery must not hold a read transaction
        assert db.execute('SELECT status FROM mail_task WHERE id=1').fetchone() == ('sending',)
        release_delivery('BEGIN IMMEDIATE')
        wait_for("SELECT 1 FROM mail_task WHERE id=5 AND status='success'")
        assert db.execute('SELECT status FROM mail_task WHERE id=8').fetchone() == ('sending',)
        db.execute('DELETE FROM mail_task WHERE id=8')
        db.commit()
        assert db.execute('SELECT id,status,retryCount FROM mail_task ORDER BY id').fetchall() == [
            (1, 'success', 0), (2, 'pending', 1), (4, 'success', 0), (5, 'success', 0), (6, 'pending', 0)]
        assert db.execute('SELECT taskId,status FROM mail_log ORDER BY id').fetchall() == [
            (1, 'success'), (2, 'pending'), (5, 'success')]
        result = finished()
        assert result['pendingCount'] == 0
        assert abs(time.time() - result['lastRunTime']) < 30
        assert (result['lastLimit'], result['lastConcurrency'], result['lastSuccess'], result['lastFail']) == (60, 1, 3, 1)
        # Retrying a single task must not bypass backoff for earlier queue entries.
        db.execute("UPDATE mail_task SET subject='manual' WHERE id IN(2,6)")
        db.execute("INSERT INTO mail_task(id,subject,status) VALUES(7,'manual','fail')")
        # The simulated transport would accept the prefix of this legacy subject.
        db.execute("INSERT INTO mail_task(id,subject,nextRetryAt,maxRetryCount) VALUES(18,?,9223372036854775000,1)",
                   ('manual\0suffix',))
        db.commit()
        delayed = 'SELECT id,status,retryCount,nextRetryAt FROM mail_task WHERE id IN(2,6) ORDER BY id'
        before = db.execute(delayed).fetchall()
        _, _, data = smoke.request(port, 'POST', '/admin/member/mail/retry', {'id': 7}, cookie)
        assert json.loads(data)['result']
        wait_for("SELECT 1 FROM mail_task WHERE id=7 AND status='success'")
        assert db.execute(delayed).fetchall() == before
        _, _, data = smoke.request(port, 'POST', '/admin/member/mail/run_pending', {}, cookie)
        assert json.loads(data)['result']
        wait_for("SELECT 1 FROM mail_task WHERE id=6 AND status='success'")
        wait_for("SELECT 1 FROM mail_log WHERE taskId=18")
        assert db.execute("SELECT status,retryCount FROM mail_task WHERE id=18").fetchone() == ('fail', 1)
        assert db.execute("SELECT taskId FROM mail_log WHERE status='success' ORDER BY id").fetchall() == [
            (1,), (5,), (7,), (2,), (6,)]
        # A zero setting disables retries, and changing it cannot alter earlier tasks.
        db.execute("INSERT INTO member(id,username,email,status,isDelete) VALUES(901,'queue','test@example.invalid',1,0)")
        db.commit()
        for retries in (0, 1):
            for url, form in [('/admin/form', {'source': 'option', 'file': 'global.json',
                                               'data': {'mail_retry_count': retries}}),
                              ('/admin/member/mail', {'sendType': 'users', 'memberIds': '901',
                                                      'subject': 'retry', 'content': 'local'})]:
                assert json.loads(smoke.request(port, 'POST', url, form, cookie)[2])['result']
        for attempt, expected in [(1, 'pending'), (2, 'fail')]:
            assert json.loads(smoke.request(port, 'POST', '/admin/member/mail/run_pending', {}, cookie)[2])['result']
            wait_for(f"SELECT 1 FROM mail_task WHERE memberId=901 AND maxRetryCount=2 AND retryCount={attempt}")
            assert db.execute('SELECT status,retryCount FROM mail_task WHERE memberId=901 ORDER BY id').fetchall() == [
                ('fail', 1), (expected, attempt)]
        print('PASS configured zero and one retry, including the initial delivery and per-task limits')
        # Hold three deliveries. A later settings change must only affect the next batch.
        def configure(workers):
            form = {'source': 'option', 'file': 'global.json',
                    'data': {'mail_queue_concurrency': workers, 'mail_rate_limit_per_minute': 60}}
            assert json.loads(smoke.request(port, 'POST', '/admin/form', form, cookie)[2])['result']

        configure(3)
        hold.touch()
        db.executemany("INSERT INTO mail_task(id,toEmail,subject,textBody,htmlBody,maxRetryCount) "
                       "VALUES(?,'test@example.invalid',?,'text','html',1)", enumerate(['wait'] * 7 + ['retry'], 100))
        # The same claim statement must work for subsequent tasks after a failed step.
        db.execute("CREATE TRIGGER reject_claim BEFORE UPDATE ON mail_task WHEN NEW.id=103 "
                   "AND NEW.status='sending' BEGIN SELECT RAISE(ABORT,'fixture'); END")
        db.commit()
        try:
            assert json.loads(smoke.request(port, 'POST', '/admin/member/mail/run_pending', {}, cookie)[2])['result']
            wait_for("SELECT 1 FROM mail_task WHERE id=102 AND status='sending'")
            configure(1)
            assert status()['running'] and status()['pendingCount'] == 5
            assert db.execute("SELECT id FROM mail_task WHERE status='sending' ORDER BY id").fetchall() == [
                (100,), (101,), (102,)]
            release_delivery('BEGIN')
        finally:
            hold.unlink(missing_ok=True)
        wait_for("SELECT 1 WHERE (SELECT COUNT(*) FROM mail_log WHERE taskId>=100)=7")
        result = finished()
        assert (result['concurrency'], result['lastConcurrency'], result['lastSuccess'], result['lastFail']) == (1, 3, 6, 1)
        assert db.execute("SELECT taskId,status FROM mail_log WHERE taskId>=100 ORDER BY taskId").fetchall() == [
            (i, 'success' if i < 107 else 'fail') for i in range(100, 108) if i != 103]
        assert db.execute('SELECT status,retryCount FROM mail_task WHERE id=103').fetchone() == ('pending', 0)
        db.execute('DROP TRIGGER reject_claim')
        db.execute('DELETE FROM mail_task WHERE id=103')
        db.commit()
        print('PASS bounded concurrent delivery, ordered claims, configuration snapshot and one result per mail')
        probe.touch()
        _, _, raw = smoke.request(port, 'POST', '/admin/option/tool/test-smtp',
                                  {'to': 'probe@example.invalid\0suffix'}, cookie)
        assert not json.loads(raw)['result'] and probe.exists()
        # A slow test send must let the same admin keep using the site.
        hold.touch()
        probe.touch()
        with ThreadPoolExecutor(max_workers=1) as pool:
            send = pool.submit(smoke.request, port, 'POST', '/admin/option/tool/test-smtp',
                               {'to': 'probe@example.invalid'}, cookie)
            try:
                for _ in range(250):
                    if not probe.exists() or send.done():
                        break
                    time.sleep(.02)
                assert not probe.exists() and status()['enabled'] and not send.done()
            finally:
                hold.unlink()
            code, _, data = send.result()
            result = json.loads(data)
            assert code == 200 and not result['result'] and 'smtp "quoted"\r\ndetail' in result['message']
        print('PASS nonblocking SMTP test and quoted multiline errors')
        hold.touch()
        deferred.touch()
        db.executemany("INSERT INTO mail_task(id,toEmail,subject,textBody,htmlBody) "
                       "VALUES(?,'test@example.invalid','wait','text','html')", [(200,), (201,)])
        db.commit()
        try:
            assert json.loads(smoke.request(port, 'POST', '/admin/member/mail/run_pending', {}, cookie)[2])['result']
            wait_for("SELECT 1 FROM mail_task WHERE id=200 AND status='sending'")
            assert json.loads(smoke.request(port, 'POST', '/admin/tool/reload/host', {}, cookie)[2])['result']
            for _ in range(300):
                if not deferred.exists():
                    break
                time.sleep(.02)
            assert not deferred.exists()
            assert db.execute("SELECT status FROM mail_task WHERE id>=200 ORDER BY id").fetchall() == [
                ('sending',), ('pending',)]
        finally:
            hold.unlink()
        wait_for("SELECT 1 FROM mail_task WHERE id=201 AND status='success'")
        assert db.execute("SELECT taskId,status FROM mail_log WHERE taskId>=200 ORDER BY id").fetchall() == [
            (200, 'success'), (201, 'success')]
        print('PASS host reload defers queue claims until all prior deliveries have finished')
        print('PASS automatic mail startup, live config reload, nonblocking delivery, retry, log rollback and counters')


def main(tls=False):
    port = spare_port()
    target = smoke.fixture(port)
    # Only exercise local queue operations. Never start the SMTP worker in this site.
    mail = target / 'modules/mail.h'
    worker = 'G_MailThread = xrtThreadCreate(Mail_ThreadProc, NULL, 0);'
    source = mail.read_text(encoding='utf-8')
    if source.count(worker) != 1:
        raise RuntimeError("Could not disable the test mail worker")
    mail.write_text(source.replace(worker, 'G_MailThread = NULL;'), encoding='utf-8')
    enable_mail(target)

    def sql(statement, params=()):
        with closing(sqlite3.connect(target / 'data/db/main.db')) as db, db:
            return db.execute(statement, params).fetchall()

    sql('CREATE INDEX IF NOT EXISTS idx_notify_recipient_member ON notify_recipient(memberId,isDelete,isRead)')
    for name in ('idx_notify_recipient_message', 'idx_mail_task_due', 'idx_mail_log_task'):
        sql(f'CREATE TABLE {name}(x)')
        with server(target, port, ready_status=503):
            assert sql("SELECT name FROM sqlite_master WHERE type='index' AND name LIKE 'idx_notify_%'") == [
                ('idx_notify_recipient_member',)]
            assert not sql("SELECT 1 FROM sqlite_master WHERE name='mail_template'")
            assert not sql("SELECT 1 FROM menu WHERE href='/admin/view/member/mail'")
        sql(f'DROP TABLE {name}')
    with smoke.limited_json(target, 65536), server(target, port):
        indexes = {row[1] for row in sql('PRAGMA index_list(notify_recipient)')}
        assert 'idx_notify_inbox' in indexes and 'idx_notify_recipient_member' not in indexes
        assert 'idx_notify_recipient_message' in indexes
        assert sql("SELECT 1 FROM sqlite_master WHERE name='idx_mail_task_due' AND type='index'")
        assert [row[2] for row in sql('PRAGMA index_info(idx_mail_log_task)')] == ['taskId']
        r = smoke.request
        # 管理员登录
        s, h, b = r(port, 'POST', '/admin/login', {'username': smoke.USER,
            'password': smoke.client_hash(smoke.USER, smoke.PASSWORD)})
        assert json.loads(b)['result'], b
        ck = h['Set-Cookie'].split(';')[0]

        # 会员注册并登录
        member = 'notify_probe'
        s, _, b = r(port, 'POST', '/api/v1/register', {'username': member, 'password': smoke.PASSWORD})
        assert s == 201, b
        mid = json.loads(b)['data']['id']
        s, _, b = r(port, 'POST', '/api/v1/login', {'identifier': member, 'password': smoke.PASSWORD})
        assert s == 200, b
        bearer = {'Authorization': 'Bearer ' + json.loads(b)['data']['access_token']}

        # 未登录访问应 401
        assert r(port, 'GET', '/api/v1/notify/list')[0] == 401

        # 初始未读 0
        s, _, b = r(port, 'GET', '/api/v1/notify/unread_count', extra_headers=bearer)
        assert json.loads(b)['data']['unread'] == 0, b

        # 管理员发送（按用户定向）
        s, _, b = r(port, 'POST', '/admin/member/notify', {
            'sendType': 'users', 'memberIds': str(mid),
            'title': '探针标题', 'content': "探针内容<&>\"'", 'actionUrl': '/x'}, cookie=ck)
        ret = json.loads(b)
        assert ret['result'] and ret['data']['recipientCount'] == 1, b

        # 未读 1 → 列表 → 详情 → 已读 → 未读 0 → 删除
        s, _, b = r(port, 'GET', '/api/v1/notify/unread_count', extra_headers=bearer)
        assert json.loads(b)['data']['unread'] == 1, b
        s, _, b = r(port, 'GET', '/api/v1/notify/list', extra_headers=bearer)
        lst = json.loads(b)
        assert set(lst) == {'code', 'msg', 'count', 'data'} and lst['msg'] == 'success'
        assert lst['code'] == 0 and lst['count'] == 1 and lst['data'][0]['title'] == '探针标题', b
        escaped = '探针内容&lt;&amp;&gt;&quot;&#39;'
        assert lst['data'][0]['content'] == escaped
        rid = lst['data'][0]['id']
        s, _, b = r(port, 'GET', f'/api/v1/notify/detail?id={rid:063d}9999', extra_headers=bearer)
        assert json.loads(b)['code'] == 404, b
        s, _, b = r(port, 'GET', '/api/v1/notify/detail?id=%d' % rid, extra_headers=bearer)
        assert json.loads(b)['data']['content'] == escaped, b
        s, _, b = r(port, 'GET', '/api/v1/notify/detail?id=%d' % (rid + 9999), extra_headers=bearer)
        assert json.loads(b)['code'] == 404, b
        # Conversion failures must not publish an incomplete row or a successful null detail.
        detail = f'/api/v1/notify/detail?id={rid}'
        message = (lst['data'][0]['messageId'],)
        # Legacy metadata may contain NULL or embedded zeros. A URL must be valid in full.
        for kind, send, url, expected in (('公告\0新版', '组\0一', '/x\0y', ''), (None, None, None, ''),
                                          ('manual', 'users', '//' + 'x' * 65536, ''), ('manual', 'users', '/x', '/x')):
            sql('UPDATE notify_message SET type=?,sendType=?,actionUrl=? WHERE id=?', (kind, send, url, *message))
            row = json.loads(r(port, 'GET', detail, extra_headers=bearer)[2])['data']
            assert row == json.loads(r(port, 'GET', '/api/v1/notify/list', extra_headers=bearer)[2])['data'][0]
            assert row['type'] == (kind or '') and row['actionUrl'] == expected
            admin = json.loads(r(port, 'GET', '/admin/member/notify', cookie=ck)[2])['data'][0]
            assert admin['type'] == row['type'] and admin['sendType'] == (send or '')
        sql('UPDATE notify_message SET type=?,actionUrl=? WHERE id=?', ('t' * 35000, '/' + 'x' * 35000, *message))
        for path, msg in ((detail, 'Could not encode response'), ('/api/v1/notify/list', 'Inbox reply failed')):
            s, _, b = r(port, 'GET', path, extra_headers=bearer)
            assert s == 500 and json.loads(b) == {'code': 500, 'msg': msg, 'data': None}
        sql("UPDATE notify_message SET type='manual',actionUrl='/x' WHERE id=?", message)
        # A sparse escape still fits. Noncanonical read flags must not turn into true.
        sql('UPDATE notify_recipient SET isRead=2 WHERE id=?', (rid,))
        sql('UPDATE notify_message SET title=? WHERE id=?', ('<' + 'x' * 60000, *message))
        row = json.loads(r(port, 'GET', '/api/v1/notify/list', extra_headers=bearer)[2])['data'][0]
        assert row['title'] == '&lt;' + 'x' * 60000 and row['isRead'] is False
        assert row == json.loads(r(port, 'GET', detail, extra_headers=bearer)[2])['data']
        sql('UPDATE notify_recipient SET isRead=0 WHERE id=?', (rid,))
        # Both a raw oversize title and one expanded by escaping return the same JSON error.
        for title in ('x' * 65536, '&' * 14000):
            sql('UPDATE notify_message SET title=? WHERE id=?', (title, *message))
            s, h, b = r(port, 'GET', detail, extra_headers=bearer)
            assert s == 500 and h['Cache-Control'] == 'no-store'
            assert json.loads(b) == {'code': 500, 'msg': 'Could not encode response', 'data': None}
            s, _, b = r(port, 'GET', '/api/v1/notify/list', extra_headers=bearer)
            assert s == 500 and json.loads(b) == {'code': 500, 'msg': 'Inbox query failed', 'data': None}
        for invalid in ('FF', '26FF'):  # ordinary text and the HTML escaping path
            sql(f"UPDATE notify_message SET title=CAST(X'{invalid}' AS TEXT) WHERE id=?", message)
            for path in (detail, '/api/v1/notify/list', '/admin/member/notify'):
                auth = {'cookie': ck} if path.startswith('/admin') else {'extra_headers': bearer}
                s, _, b = r(port, 'GET', path, **auth)
                assert s == 500 and json.loads(b).get('data') is None, b
        sql("UPDATE notify_message SET title='探针标题' WHERE id=?", message)
        sql('ALTER TABLE notify_message RENAME TO unavailable')
        try:
            s, _, b = r(port, 'GET', detail, extra_headers=bearer)
            assert s == 500 and json.loads(b)['code'] == 500, b
        finally:
            sql('ALTER TABLE unavailable RENAME TO notify_message')
        assert json.loads(r(port, 'GET', detail, extra_headers=bearer)[2])['data']['content'] == escaped
        for op in ('read', 'delete'):
            s, _, b = r(port, 'POST', '/api/v1/notify/' + op, {'ids': f'{rid}\0,99'}, extra_headers=bearer)
            assert s == 200 and json.loads(b)['code'] == 400
            assert sql('SELECT isRead,isDelete FROM notify_recipient WHERE id=?', (rid,)) == [(0, 0)]
        s, _, b = r(port, 'POST', '/api/v1/notify/read', {'id': rid}, extra_headers=bearer)
        assert json.loads(b)['code'] == 0, b
        s, _, b = r(port, 'GET', '/api/v1/notify/unread_count', extra_headers=bearer)
        assert json.loads(b)['data']['unread'] == 0, b
        # 管理列表可见
        s, _, b = r(port, 'GET', '/admin/member/notify?page=1&limit=10', cookie=ck)
        assert json.loads(b)['count'] == 1 and json.loads(b)['data'][0]['recipientCount'] == 1, b
        pattern = '%25' * 130 + 'missing_suffix'
        s, _, b = r(port, 'GET', '/admin/member/notify?search=' + pattern, cookie=ck)
        assert json.loads(b)['count'] == 0, b
        # 全部已读 + 删除
        s, _, b = r(port, 'POST', '/admin/member/notify', {
            'sendType': 'users', 'memberIds': str(mid), 'actionUrl': '/inbox\0other',
            'title': '第二条\0&', 'content': '内容2\0<尾>'}, cookie=ck)
        assert json.loads(b)['result'], b
        assert sql('SELECT title,content FROM notify_message WHERE id=?', (json.loads(b)['data']['id'],)) == [
            ('第二条\0&', '内容2\0<尾>')]
        second = json.loads(r(port, 'GET', '/api/v1/notify/list?limit=1', extra_headers=bearer)[2])['data'][0]
        assert second['content'] == '内容2\0&lt;尾&gt;'
        assert json.loads(r(port, 'GET', f"/api/v1/notify/detail?id={second['id']}", extra_headers=bearer)[2])['data'] == second
        assert second['actionUrl'] == ''
        # Mixed read/unread rows page by receipt id, regardless of read state.
        def page(url, args):
            auth = {'cookie': ck} if url.startswith('/admin/') else {'extra_headers': bearer}
            status, _, body = r(port, 'GET', url + '?' + args, **auth)
            result = json.loads(body)
            assert status == 200 and result['code'] == 0
            return result['count'], [row['title'] for row in result['data']]

        for url in ('/api/v1/notify/list', '/admin/member/notify'):
            assert page(url, 'limit=1') == (2, ['第二条\0&amp;'])
            assert page(url, 'limit=1&page=2') == (2, ['探针标题'])
            assert page(url, 'limit=100&page=9223372036854775807') == (2, [])
        assert page('/admin/member/notify', 'search=%252%25') == (1, ['第二条\0&amp;'])
        sql('UPDATE notify_recipient SET isRead=NULL WHERE id=?', (rid,))
        assert page('/api/v1/notify/list', 'limit=2') == (2, ['第二条\0&amp;', '探针标题'])
        assert json.loads(r(port, 'GET', '/api/v1/notify/unread_count', extra_headers=bearer)[2])['data']['unread'] == 1
        s, _, b = r(port, 'POST', '/api/v1/notify/read_all', {}, extra_headers=bearer)
        assert json.loads(b)['code'] == 0, b
        s, _, b = r(port, 'GET', '/api/v1/notify/unread_count', extra_headers=bearer)
        assert json.loads(b)['data']['unread'] == 0, b
        # No unread rows. A second writer must not prevent an idempotent retry.
        state = 'SELECT id,isRead,readTime FROM notify_recipient ORDER BY id'
        before = sql(state)
        with closing(sqlite3.connect(target / 'data/db/main.db')) as writer:
            writer.execute('BEGIN IMMEDIATE')
            s, _, b = r(port, 'POST', '/api/v1/notify/read_all', {}, extra_headers=bearer, timeout=10)
            assert s == 200 and json.loads(b)['code'] == 0, b
        assert sql(state) == before
        print('PASS read-all retries need no writer when there is nothing unread')
        s, _, b = r(port, 'POST', '/api/v1/notify/delete', {'id': rid}, extra_headers=bearer)
        assert json.loads(b)['code'] == 0, b
        s, _, b = r(port, 'GET', '/api/v1/notify/list', extra_headers=bearer)
        assert json.loads(b)['count'] == 1, b  # 只剩第二条
        # 视图页可达
        assert r(port, 'GET', '/admin/view/member/notify', cookie=ck)[0] == 200
        assert r(port, 'GET', '/admin/view/member/notify/send', cookie=ck)[0] == 200
        sql("UPDATE member SET email='one@example.invalid' WHERE id=?", (mid,))
        sql("INSERT INTO member(id,username,groupId,email,status,isDelete) VALUES "
            "(9101,'two',2,'two@example.invalid',1,0),(9102,'inactive',2,'',0,0),"
            "(9103,'deleted',2,'',1,1),(9104,'empty',2,'',1,0)")
        group = sql("SELECT groupId FROM member WHERE id=?", (mid,))[0][0]

        def send(kind, ids='', mail=False, ok=True):
            payload = {'sendType': kind, 'groupIds': ids, 'memberIds': ids, 'content': 'local test',
                       'title': '测试', 'subject': 'queue test'}
            url = '/admin/member/' + ('mail' if mail else 'notify')
            status, _, raw = r(port, 'POST', url, payload, cookie=ck)
            reply = json.loads(raw)
            assert status == 200 and reply['result'] is ok, reply
            return reply.get('data')

        # No SMTP field or recipient list may be shortened to a valid prefix.
        draft = dict(sendType='users', memberIds=str(mid), subject='queue', content='body')
        for field in draft:
            bad = dict(draft, **{field: draft[field] + '\0suffix'})
            status, _, raw = r(port, 'POST', '/admin/member/mail', bad, cookie=ck)
            assert status == 200 and not json.loads(raw)['result']
        sql('UPDATE member SET email=? WHERE id=9104', ('bad@example.invalid\0suffix',))
        send('users', '9104', mail=True, ok=False)
        assert not sql('SELECT 1 FROM mail_task')

        def counts():
            return sql('SELECT (SELECT count(*) FROM notify_message), (SELECT count(*) FROM notify_recipient), '
                       '(SELECT count(*) FROM mail_task)')

        before = counts()
        send('all\0invalid', ok=False)
        send('groups', '2\0,1', ok=False)
        send('users', f'{mid}\0,9101', ok=False)
        for ids in (f'{mid},9101', f'{mid}\n9101', f'{mid}.9101', f'-{mid}', f'{mid}x', '9223372036854775808'):
            for mail in (False, True):
                send('single', ids, mail=mail, ok=False)
        for mail in (False, True):
            send('users', f'{mid}.9101', mail=mail, ok=False)
            send('users', f'{mid},-9101', mail=mail, ok=False)
            send('groups', '2x', mail=mail, ok=False)
        assert counts() == before
        assert send('single', f'  00{mid}\n')['recipientCount'] == 1
        send('users', '9102 9103 9223372036854775808', ok=False)
        for kind, ids, expected in [('all', '', sorted([mid, 9101, 9104])),
                                    ('groups', f'2，2、{group}', [9101, 9104, mid]),
                                    ('users', f'0009101,{mid},9101 9103 9223372036854775808', [9101, mid])]:
            sent = send(kind, ids)
            recipients = sql('SELECT memberId FROM notify_recipient WHERE messageId=? ORDER BY id', (sent['id'],))
            assert sent['recipientCount'] == len(expected) and [r[0] for r in recipients] == expected
        database = target / 'data/db/main.db'
        with without_audit(port, database, ck, r, '/admin/member/mail'), \
                closing(sqlite3.connect(database)) as writer, ThreadPoolExecutor(1) as pool:
            with writer:
                writer.execute("UPDATE member SET email='new@example.invalid' WHERE id=9101")
                batch = pool.submit(send, 'groups', f'{group},2,2', mail=True)
                time.sleep(.2)
                assert not batch.done()
            assert batch.result() == {'created': 2, 'skipped': 1}
        assert sql('SELECT toEmail FROM mail_task WHERE memberId=9101') == [('new@example.invalid',)]
        assert sql('SELECT memberId,status FROM mail_task ORDER BY id') == [(mid, 'pending'), (9101, 'pending')]
        queue = '/admin/member/mail/status'
        sql('ALTER TABLE mail_task RENAME TO offline')
        try:
            status, _, raw = r(port, 'GET', queue, cookie=ck)
            assert status == 500 and not json.loads(raw)['result'] and 'data' not in json.loads(raw)
        finally:
            sql('ALTER TABLE offline RENAME TO mail_task')
        assert json.loads(r(port, 'GET', queue, cookie=ck)[2])['data']['pendingCount'] == 2

        def tasks(query):
            status, _, raw = r(port, 'GET', '/admin/member/mail?' + query, cookie=ck)
            page = json.loads(raw)
            assert status == 200 and page['result'], page
            return page['count'], [row['memberId'] for row in page['data']]

        sql("UPDATE mail_task SET errorMessage=? WHERE memberId=9101", ("recipient's inbox full",))
        assert tasks('search=one@') == (1, [mid])
        assert tasks('search=%25queue%25') == (2, [9101, mid])
        assert tasks('search=recipient%27s') == (1, [9101])
        assert tasks('search=absent') == (0, [])
        assert tasks('search=' + pattern) == (0, [])
        first = sql('SELECT id FROM mail_task WHERE memberId=?', (mid,))[0][0]
        assert tasks(f'taskId={first:0127d}9999') == (0, [])
        status, _, raw = r(port, 'POST', f'/admin/member/mail/delete?id={first:063d}9999', {}, cookie=ck)
        assert status == 200 and not json.loads(raw)['result'], raw
        assert tasks(f'search=absent&taskId={first}') == (1, [mid])
        assert tasks('limit=100&page=21474838') == (2, [])
        assert tasks('limit=100&page=9223372036854775807') == (2, [])

        def mail_action(action, task=first):
            status, _, raw = r(port, 'POST', '/admin/member/mail/' + action, {'id': task}, cookie=ck)
            assert status == 200, raw
            return json.loads(raw)['result']

        # Hold the worker's uncommitted claim while a retry arrives on the HTTP connection.
        with closing(sqlite3.connect(target / 'data/db/main.db')) as worker_db, ThreadPoolExecutor(1) as pool:
            for state in ('sending', 'success'):
                sql("UPDATE mail_task SET status='pending' WHERE id=?", (first,))
                worker_db.execute("UPDATE mail_task SET status=? WHERE id=?", (state, first))
                retry = pool.submit(mail_action, 'retry')
                time.sleep(0.2)
                worker_db.commit()
                assert not retry.result()
                assert sql('SELECT status FROM mail_task WHERE id=?', (first,)) == [(state,)]
        sql("UPDATE mail_task SET status='fail',nextRetryAt=99,errorMessage='fail' WHERE id=?", (first,))
        assert mail_action('retry') and mail_action('retry')
        assert sql('SELECT status,nextRetryAt,errorMessage FROM mail_task WHERE id=?', (first,)) == [('pending', 0, '')]
        assert not mail_action('retry', 999999)

        sql('INSERT INTO mail_log(taskId) VALUES (?),(?),(999999)', (first, first))
        logs = sql('SELECT id,taskId FROM mail_log ORDER BY id')
        for table, target_id in [('mail_log', logs[1][0]), ('mail_task', first)]:
            for action in ('IGNORE', "ABORT,'fixture'", "FAIL,'fixture'"):
                sql(f'CREATE TRIGGER skip BEFORE DELETE ON {table} WHEN OLD.id={target_id} '
                    f'BEGIN SELECT RAISE({action}); END')
                assert not mail_action('delete')
                assert tasks(f'taskId={first}') == (1, [mid])
                assert sql('SELECT id,taskId FROM mail_log ORDER BY id') == logs
                sql('DROP TRIGGER skip')
        sql("UPDATE mail_task SET status='sending' WHERE id=?", (first,))
        assert not mail_action('delete') and not mail_action('delete', 999999)
        assert sql('SELECT id,taskId FROM mail_log ORDER BY id') == logs
        sql("UPDATE mail_task SET status='success' WHERE id=?", (first,))
        assert mail_action('delete') and not mail_action('delete')
        assert tasks(f'taskId={first}') == (0, [])
        assert sql('SELECT taskId FROM mail_log') == [(999999,)]
        sql("UPDATE mail_task SET subject=?,errorMessage=?,status=NULL,toEmail=NULL WHERE memberId=9101",
            ('排\0队', '错\0误'))
        status, _, raw = r(port, 'GET', '/admin/member/mail', cookie=ck)
        row, = json.loads(raw)['data']
        assert status == 200 and row['subject'] == '排\0队' and row['errorMessage'] == '错\0误'
        assert row['toEmail'] == row['status'] == '' and row['sendTime'] == '-'
        # A later oversized row must discard the entire page, including after JSON escaping.
        sql("INSERT INTO mail_task(memberId,sendTime) VALUES(9102,-1)")
        for text in ('x' * 65536, '\t' * 33000):
            sql('UPDATE mail_task SET subject=? WHERE memberId=9101', (text,))
            status, _, raw = r(port, 'GET', '/admin/member/mail?limit=2', cookie=ck)
            assert status == 500 and 'data' not in json.loads(raw)
        sql('UPDATE mail_task SET subject=NULL,sendTime=createTime,retryCount=? WHERE memberId=9101', (2**34,))
        status, _, raw = r(port, 'GET', '/admin/member/mail?limit=2', cookie=ck)
        latest, sent = json.loads(raw)['data']
        assert status == 200 and latest['sendTime'] == '-' and sent['subject'] == ''
        assert sent['sendTime'] == sent['createTime'] == row['createTime'] and sent['retryCount'] == 2**34

        def update(name, payload, expected=(200, 0)):
            status, _, raw = r(port, 'POST', '/api/v1/notify/' + name, payload, extra_headers=bearer)
            assert (status, json.loads(raw)['code']) == expected, raw

        def receipts():
            return sql('SELECT id,isRead,isDelete,readTime,deleteTime FROM notify_recipient ORDER BY id')

        def concurrent_update(name, payload, fields, stamp):
            # Another writer commits one of our IDs while the batch waits for the write lock.
            with ThreadPoolExecutor(1) as pool, closing(sqlite3.connect(target / 'data/db/main.db')) as writer:
                with writer:
                    writer.execute(f'UPDATE notify_recipient SET {fields} WHERE id=?', (chosen[0],))
                    pending = pool.submit(update, name, payload)
                    time.sleep(.2)
                    assert not pending.done()
                pending.result()
                assert sql(f'SELECT {stamp} FROM notify_recipient WHERE id=?', (chosen[0],)) == [(123,)]

        # A rejected or silently skipped row must roll back the entire update.
        chosen = [row[0] for row in sql('SELECT id FROM notify_recipient WHERE memberId=? AND isRead=0 '
                                        'AND isDelete=0 ORDER BY id LIMIT 3', (mid,))]
        before = receipts()
        for action in ('IGNORE', "FAIL,'fixture'", "ABORT,'fixture'"):
            sql(f'CREATE TRIGGER skip BEFORE UPDATE ON notify_recipient WHEN OLD.id={chosen[1]} '
                f'BEGIN SELECT RAISE({action}); END')
            for name in ('read', 'delete', 'read_all'):
                update(name, {'ids': chosen}, (500, 500))
                assert receipts() == before
            sql('DROP TRIGGER skip')
        # changes() alone cannot detect an AFTER trigger restoring one receipt.
        for name, flag in (('read', 'isRead'), ('delete', 'isDelete')):
            sql(f'CREATE TRIGGER revert AFTER UPDATE ON notify_recipient WHEN NEW.id={chosen[1]} '
                f'AND NEW.{flag}=1 BEGIN UPDATE notify_recipient SET {flag}=0 WHERE id=NEW.id; END')
            update(name, {'ids': chosen}, (500, 500))
            assert receipts() == before
            sql('DROP TRIGGER revert')

        other = sql('SELECT id FROM notify_recipient WHERE memberId=9101 LIMIT 1')[0][0]
        ids = chosen + [chosen[0], rid, other, 999999, -1, 0]
        for invalid in ({'ids': []}, {'ids': [], 'id': chosen[0]}, {'ids': [-1, 0, None, '42']},
                        {'ids': '0 9223372036854775808'}, {'id': 0, 'ids': str(chosen[0])}):
            update('read', invalid, (200, 400))
        assert receipts() == before
        for text in (f'-{chosen[0]}', f'{chosen[0]}.{chosen[1]}', f'{chosen[0]},bad'):
            for action in ('read', 'delete'):
                update(action, {'ids': text}, (200, 400))
                assert receipts() == before
        concurrent_update('read', {'ids': ids}, 'isRead=1,readTime=123', 'readTime')
        assert [row[0] for row, old in zip(receipts(), before) if row != old] == chosen
        assert all(row[1:3] == (1, 0) for row in receipts() if row[0] in chosen)
        # A retry must not overwrite the original read time, even in a mixed batch.
        marked = receipts()
        update('read', {'ids': ids})
        assert receipts() == marked
        fresh = sql('SELECT id FROM notify_recipient WHERE memberId=? AND isRead=0 AND isDelete=0 LIMIT 1', (mid,))[0][0]
        update('read', {'ids': [chosen[0], fresh]})
        assert [row[0] for row, old in zip(receipts(), marked) if row != old] == [fresh]
        before = receipts()
        concurrent_update('delete', {'ids': ', '.join(str(i) for i in ids if i > 0)},
                          'isDelete=1,deleteTime=123', 'deleteTime')
        after = receipts()
        assert all(row[1:3] == (1, 1) if row[0] in chosen else row == old for row, old in zip(after, before))
        update('delete', {'ids': ids})
        assert receipts() == after

        for table in ('notify_message', 'notify_recipient', 'mail_task'):
            condition = '' if table == 'notify_message' else 'WHEN NEW.memberId=9101'
            for action in ('IGNORE', "ABORT,'fixture'", "FAIL,'fixture'"):
                before = counts()
                sql(f'CREATE TRIGGER skip BEFORE INSERT ON {table} {condition} BEGIN SELECT RAISE({action}); END')
                send('users', f'{mid},9101', mail=table == 'mail_task', ok=False)
                if table == 'notify_recipient':
                    send('single', '9101', ok=False)
                    send('groups', f'{group},2,2', ok=False)
                    send('all', ok=False)
                assert counts() == before
                sql('DROP TRIGGER skip')
        # A skipped insert in the second batch must also roll back the first.
        members = list(range(10035, 10000, -1))
        with closing(sqlite3.connect(database)) as db, db:
            db.executemany('INSERT INTO member(id,username,email,status,isDelete) VALUES(?,?,?,1,0)',
                           [(i, f'batch{i}', f'{i}@example.invalid') for i in members])
        recipients = ','.join(map(str, members[:16] + [9104, members[0]] + members[16:]))
        before = counts()
        sql(f'CREATE TRIGGER skip BEFORE INSERT ON mail_task WHEN NEW.memberId={members[16]} '
            'BEGIN SELECT RAISE(IGNORE); END')
        send('users', recipients, mail=True, ok=False)
        assert counts() == before
        sql('DROP TRIGGER skip')
        assert send('users', recipients, mail=True) == {'created': 35, 'skipped': 1}
        assert sql('SELECT memberId,toEmail FROM mail_task WHERE memberId>10000 ORDER BY id') == [
            (i, f'{i}@example.invalid') for i in members]
        sql('UPDATE member SET status=0')
        before = counts()
        send('groups', f'{group},2', ok=False)
        send('all', ok=False)
        assert counts() == before
        print('PASS notification lifecycle, ordered unique recipients, isolated mail queue, send and batch update rollback')
        check_smtp(port, ck, target / 'temp' if tls else None)


if __name__ == '__main__':
    main(tls='--tls' in sys.argv)
    check_worker()
