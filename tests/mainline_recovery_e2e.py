"""Exercise mainline failure recovery against disposable xs sites."""
from contextlib import closing, contextmanager
from datetime import datetime, timedelta
import gc
import hashlib
import json
import socket
import sqlite3
import subprocess
import time
from urllib.parse import urlencode

from probe_attachment import multipart, post
from smoke import DEFAULT_EXECUTABLE, PASSWORD, ROOT, USER, client_hash, fixture, limited_json, request


def spare_port():
    with socket.socket() as listener:
        listener.bind(('127.0.0.1', 0))
        return listener.getsockname()[1]


@contextmanager
def server(site, port, ready_path='/admin/login', ready_status=200):
    log = site / 'mainline-recovery.log'
    with log.open('ab') as output:
        process = subprocess.Popen([str(DEFAULT_EXECUTABLE), str(site / 'xs.json')],
                                   cwd=ROOT, stdout=output, stderr=subprocess.STDOUT,
                                   creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    try:
        deadline = time.monotonic() + 25
        while time.monotonic() < deadline:
            if process.poll() is not None:
                break
            try:
                if request(port, 'GET', ready_path, timeout=1)[0] == ready_status:
                    break
            except OSError:
                pass
            time.sleep(.1)
        else:
            raise RuntimeError(f'xs did not become ready. Log: {log}')
        if process.poll() is not None:
            raise RuntimeError(f'xs exited. Log: {log}')
        yield log
    finally:
        if process.poll() is None:
            process.terminate()
            process.wait(timeout=10)


def install_recovery(legacy_empty=False):
    port = spare_port()
    site = fixture(port)
    database = site / 'data/db/main.db'
    gc.collect()
    database.unlink()
    if legacy_empty:
        database.touch()
    seed = site / 'data/install/init.sql'
    backup = seed.with_suffix('.sql.saved')
    seed.rename(backup)
    # Only shorten the disposable host's interval. Test initial registration and rearming.
    host = site / 'test-host.c'
    host.write_text('#define XADMIN_SESSION_SWEEP_MS 100\n' + host.read_text(encoding='utf-8'), encoding='utf-8')

    def check_timer():
        with closing(sqlite3.connect(database)) as db:
            member = db.execute('INSERT INTO member DEFAULT VALUES').lastrowid
            for _ in range(2):
                db.execute("INSERT INTO member_session(sid,member_id,cookie_hash,csrf_hash,created_at,last_used,"
                           "expires_at,ip,user_agent) VALUES('expired',?,'expired','',0,0,1,'','')", (member,))
                db.commit()
                deadline = time.monotonic() + 5
                while db.execute("SELECT 1 FROM member_session WHERE sid='expired'").fetchone():
                    assert time.monotonic() < deadline, 'session timer did not remove expired row'
                    time.sleep(.025)

    user = 'review_installer'
    login = {'username': user, 'password': client_hash(user, PASSWORD)}
    with server(site, port, '/'):
        assert request(port, 'POST', '/', login)[0] == 500
        assert database.exists() is legacy_empty
        backup.rename(seed)
        assert json.loads(request(port, 'POST', '/', login)[2])['result']
        assert json.loads(request(port, 'POST', '/admin/login', login)[2])['result']
        check_timer()
    with server(site, port):
        assert json.loads(request(port, 'POST', '/admin/login', login)[2])['result']
        check_timer()
    print('PASS installation retries, restart and session timer rearming' + (' with an old empty database' if legacy_empty else ''))


def check_option_order(port, db, cookie):
    def add_option(expected):
        db.commit()
        status, _, body = request(port, 'POST', '/admin/option/file/menu', {'file': 'example.json'}, cookie)
        assert status == 200 and json.loads(body)['result'], body
        assert db.execute("SELECT parent,sort FROM menu WHERE href='/admin/view/option?file=example.json' "
                          "AND isDelete=0").fetchall() == [(parent, expected)]
        db.execute("UPDATE menu SET isDelete=1 WHERE href='/admin/view/option?file=example.json'")

    parent, start = db.execute("SELECT parent,sort FROM menu WHERE href='/admin/view/option?file=global.json'").fetchone()
    add_option(start+10)
    db.execute("INSERT INTO menu(parent,sort,href) VALUES (?,?,'/admin/view/option?file=custom.json')", (parent, start+10))
    add_option(start+20)
    db.execute("INSERT INTO menu(parent,sort,href) VALUES (?,?,'/fixed')", (parent, start+15))
    tail = db.execute('SELECT max(sort) FROM menu WHERE parent=? AND isDelete=0', (parent,)).fetchone()[0]
    add_option(tail+10)
    db.execute("UPDATE menu SET isDelete=1 WHERE href='/admin/view/option?file=global.json'")
    add_option(tail+10)
    print('PASS option links fit between fixed menu items, append on overflow and fall back to Settings')


def check_form_limit(site, port, cookie):
    # The form includes demoData in both schema and values. Escaping can double it again.
    file = site / 'data/forms/limit.json'
    for value in ('x' * 33000, '\t' * 16500, 'small'):
        file.write_text(json.dumps({'demoData': {'cell': value}}), encoding='utf-8')
        status, headers, raw = request(port, 'GET', '/admin/form?file=limit.json', cookie=cookie)
        reply = json.loads(raw)
        assert headers['Content-Type'].startswith('application/json')
        if value == 'small':
            assert status == 200 and reply['data']['values']['cell'] == value
        else:
            assert status == 500 and not reply['result'] and 'data' not in reply
    print('PASS form response limit, escaped values and recovery')

    # The six-byte preview cuts through a UTF-8 character. Keep only the complete prefix.
    key = 'field_' * 8 + 'ToKeN'
    for text in ('\t' * 33000, 'ready'):
        value = {'text': text, 'cp_url': 'demo中文例', key: '123456789', 'small_pwd': 'tiny'}
        field = {'name': 'preview', 'value': [value, None, {}]}
        source = {'namespace': 'diagnostic', 'classList': [{'options': [field]}]}
        (site / 'data/options/diagnostic.json').write_text(json.dumps(source), encoding='utf-8')
        saved = request(port, 'POST', '/admin/option', {'file': 'example.json', 'data': {'input_text': 'ok'}}, cookie)
        assert json.loads(saved[2])['result']
        status, _, raw = request(port, 'GET', '/admin/trace/option', cookie=cookie)
        reply = json.loads(raw)
        if text == 'ready':
            expected = {'text': text, 'cp_url': 'demo' + '*' * 9, key: '123456***', 'small_pwd': '****'}
            assert status == 200 and reply['data']['diagnostic']['preview'] == [expected, None, {}]
        else:
            assert status == 500 and not reply['result'] and 'data' not in reply
    print('PASS diagnostic JSON limit, complete UTF-8 previews and full field names')


def check_menu_tree(port, db, cookie):
    check_option_order(port, db, cookie)
    root = 2**32 + 12345
    with db:
        db.execute('UPDATE menu SET visible=0')
        db.executemany('INSERT INTO menu(id,parent,title,sort,visible,openType,href) VALUES(?,?,?,?,?,?,?)', [
            (root, 0, 'root', 8, 1, None, ''),
            (root+1, root, 'first', 1, 1, '_iframe', '/first'),
            (root+2, root, 'second', 1, 1, '', None),
            (root+3, root+2, 'deep', 0, 1, '', ''),
            (root+4, 0, 'hidden', 0, 0, '', ''),
            (root+5, root+4, 'orphan', 0, 1, '', ''),
            (root+6, root+7, 'cycle', 0, 1, '', ''),
            (root+7, root+6, 'cycle', 0, 1, '', ''),
            (12346, 0, 'peer', 0, 0, '', ''),
            (12345, None, 'other', 2, 1, '', '')])
    status, _, raw = request(port, 'GET', '/admin/menu', cookie=cookie)
    tree = json.loads(raw)
    assert status == 200 and [row['id'] for row in tree] == ['home', 12345, root], tree
    assert 'children' not in tree[1] and 'openType' not in tree[2] and 'href' not in tree[2]
    first, second = tree[2]['children']
    assert first == dict(id=root+1, title='first', type=1, icon='', openType='_iframe', href='/first')
    assert second['id'] == root+2 and [c['id'] for c in second['children']] == [root+3]
    print('PASS 64-bit menu hierarchy, stable sibling order and hidden or disconnected branches')

    def edit(method, data=None, query='', expected=True):
        status, _, body = request(port, method, '/admin/option/menu' + query, data, cookie)
        reply = json.loads(body)
        assert status == 200 and reply['result'] is expected, reply
        return reply.get('data')

    rows = {row['id']: row for row in edit('GET')}
    assert rows[root]['title'] == 'root' and rows[root+1]['parent'] == root
    assert request(port, 'GET', f'/admin/view/option/menu/edit?id={root+1}', cookie=cookie)[0] == 200
    assert request(port, 'GET', '/admin/menu', cookie=cookie)[2] == raw
    edit('PUT', dict(rows[root], title='updated'))
    assert json.loads(request(port, 'GET', '/admin/menu', cookie=cookie)[2])[2]['title'] == 'updated'
    edit('POST', dict(parent=root, title='added', type=1, visible=1))
    edit('DELETE', query=f'?id={root}', expected=False)
    edit('DELETE', query=f'?id={root+1}x', expected=False)
    edit('DELETE', query=f'?id={root+1}')
    assert request(port, 'GET', f'/admin/view/option/menu/edit?id={root+1}', cookie=cookie)[0] == 404
    before = db.execute('SELECT * FROM menu ORDER BY id').fetchall()
    edit('PUT', dict(rows[root+1], title='deleted'), expected=False)
    edit('DELETE', query=f'?id={root+1}', expected=False)
    for parent in (-1, root+1, root+6, root+999):
        edit('POST', dict(parent=parent, title='orphan'), expected=False)
        edit('PUT', dict(rows[root+2], parent=parent), expected=False)
    invalid = [(key, 'before\0after') for key in ('title', 'icon', 'openType', 'href', 'remark')]
    invalid += [('parent', 'bad'), ('parent', 1.5), ('type', 1-2**32), ('visible', 2**32+1),
                ('sort', 2**31), ('sort', -2**31-1), ('sort', 0.5)]
    for key, value in invalid:
        fields = dict(rows[root+2], **{key: value})
        edit('PUT', fields, expected=False)
        edit('POST', fields, expected=False)
    assert db.execute('SELECT * FROM menu ORDER BY id').fetchall() == before
    for sort in (-2**31, 2**31-1):
        edit('PUT', dict(rows[root+2], sort=sort, icon=None))
        assert db.execute('SELECT sort,icon FROM menu WHERE id=?', (root+2,)).fetchone() == (sort, '')
    edit('POST', dict(parent=12345, title='child of legacy NULL root'))
    edit('PUT', dict(rows[root+5], parent=root+4))  # hidden parent remains valid
    current = {row['id']: row for row in edit('GET')}
    assert current[12345] == rows[12345] and current[12346] == rows[12346]
    assert current[root]['title'] == 'updated' and root+1 not in current
    assert [row['parent'] for row in current.values() if row['title'] == 'added'] == [root]
    # Exercise both raw field and escaped JSON overflow, then reuse the same statements.
    for title in ('x' * 65536, '\t' * 33000):
        with db:
            db.execute('UPDATE menu SET title=? WHERE id=?', (title, root))
        for path in ('/admin/option/menu', '/admin/menu'):
            status, headers, raw = request(port, 'GET', path, cookie=cookie)
            assert status == 500 and headers['Content-Type'].startswith('application/json')
            assert not json.loads(raw)['result'] and 'data' not in json.loads(raw)
    with db:
        db.execute("UPDATE menu SET title='updated',remark=? WHERE id=?", ('a\0b', root))
    assert {row['id']: row for row in edit('GET')}[root] == dict(current[root], remark='a\0b')
    assert json.loads(request(port, 'GET', '/admin/menu', cookie=cookie)[2])[0]['id'] == 'home'
    with db:
        text = ('updated\0end', '\0icon', '_iframe\0end', '/page\0end')
        db.execute('UPDATE menu SET title=?,icon=?,openType=?,href=? WHERE id=?', (*text, root))
    menu = next(r for r in json.loads(request(port, 'GET', '/admin/menu', cookie=cookie)[2]) if r['id'] == root)
    assert (menu['title'], menu['icon'], menu['openType'], menu['href']) == text
    print('PASS bounded menu JSON, complete remarks and cursor reuse after overflow')
    with db:
        db.executemany('INSERT INTO menu(id,parent,title) VALUES(?,?,?)',
                       [(root+i, root+i-1 if i > 20 else root, 'level') for i in range(20, 90)])
    edit('PUT', dict(rows[root], parent=root+89), expected=False)
    assert db.execute('SELECT parent FROM menu WHERE id=?', (root,)).fetchone() == (0,)
    print('PASS 64-bit menu edits, leaf deletion, missing parents and deep cycle rejection')


def route_recovery():
    port = spare_port()
    site = fixture(port)
    with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
        def member_routes():
            return db.execute("""SELECT uri,authID,isBackend,needAuth,needLog,keepActive,updateTime FROM uris
                WHERE uri LIKE '/api/v1/notify/%' OR uri LIKE '/api/v1/attachment/%' ORDER BY uri""").fetchall()

        db.executescript("""
            INSERT INTO uris(uri,isBackend) VALUES(NULL,0),(NULL,1),('/obsolete-auto',1);
            INSERT INTO uris(uri,authID) VALUES('/admin/tool/reload/host',0);
            DELETE FROM uris WHERE uri IN ('/admin/trace/route','/attachment','/features');
            INSERT INTO uris(uri,authID,isBackend,needAuth,needLog) VALUES('/features',7,1,1,1);
            -- Keep these timestamps outside the separate v1 time-unit migration.
            UPDATE uris SET updateTime=1700000000000000 WHERE uri LIKE '/api/v1/attachment/%';
            UPDATE uris SET isBackend=1,needAuth=0 WHERE uri='/api/v1/attachment/upload';
            CREATE TRIGGER reject_route BEFORE INSERT ON uris
              WHEN NEW.uri='/admin/tool/reload/template'
              BEGIN SELECT RAISE(IGNORE); END;
        """)
        before = member_routes()
        with server(site, port, ready_status=503):
            assert db.execute("SELECT count(*) FROM uris WHERE uri='/obsolete-auto'").fetchone() == (1,)
            assert not db.execute("SELECT 1 FROM uris WHERE uri='/admin/tool/reload/server'").fetchone()
            assert member_routes() == before
        db.execute("DROP TRIGGER reject_route")
        db.executescript("""
            CREATE TRIGGER skip_member BEFORE UPDATE ON uris WHEN NEW.uri='/api/v1/attachment/upload'
              BEGIN SELECT RAISE(IGNORE); END;
        """)
        with server(site, port, ready_status=503):
            assert member_routes() == before
        db.execute("DROP TRIGGER skip_member")
        db.execute("CREATE TRIGGER skip_site BEFORE UPDATE ON uris WHEN OLD.uri='/features' "
                   "BEGIN SELECT RAISE(IGNORE); END")
        with server(site, port, ready_status=503):
            assert member_routes() == before
            assert not db.execute("SELECT 1 FROM uris WHERE uri IN ('/attachment','/admin/trace/route')").fetchone()
        db.execute("DROP TRIGGER skip_site")
        with server(site, port):
            assert db.execute("SELECT count(*) FROM uris WHERE uri IS NULL").fetchone() == (2,)
            assert not db.execute("SELECT 1 FROM uris WHERE uri='/obsolete-auto'").fetchone()
            assert db.execute("SELECT authID FROM uris WHERE uri='/admin/tool/reload/server'").fetchone() == (1,)
            assert db.execute("SELECT authID FROM uris WHERE uri='/admin/tool/reload/host'").fetchone() == (0,)
            current = member_routes()
            assert len(current) == 10 and all(row[1:6] == (1, 0, 1, 0, 0) for row in current)
            assert db.execute("SELECT isBackend FROM uris WHERE uri='/attachment'").fetchone() == (0,)
            assert db.execute("SELECT authID,isBackend,needAuth,needLog FROM uris WHERE uri='/features'").fetchone() == (7,0,0,1)
            assert request(port, 'GET', '/features')[0] == 200
            _, h, _ = request(port, 'POST', '/admin/login', {'username':USER, 'password':client_hash(USER, PASSWORD)})
            assert request(port, 'GET', '/admin/trace/route', cookie=h['Set-Cookie'].split(';')[0])[0] == 200
            assert db.execute("SELECT count(*) FROM logs WHERE uri='/admin/trace/route'").fetchone() == (1,)
        db.executescript("""
            UPDATE uris SET isBackend=1,authID=12,needAuth=0,needLog=1 WHERE uri='/attachment';
            CREATE TRIGGER unchanged BEFORE UPDATE OF isBackend,needLog ON uris
              WHEN OLD.uri='/features' OR OLD.uri LIKE '/admin/trace%'
              BEGIN SELECT RAISE(ABORT,'unexpected update'); END;
        """)
        with limited_json(site, 65536), server(site, port):
            assert db.execute("SELECT authID,isBackend,needAuth,needLog FROM uris WHERE uri='/attachment'").fetchone() == (12,0,0,1)
            assert member_routes() == current
            _, headers, _ = request(port, 'POST', '/admin/login',
                                    {'username': USER, 'password': client_hash(USER, PASSWORD)})
            cookie = headers['Set-Cookie'].split(';')[0]
            # A later row can fail in the snapshot or while writing escaped JSON.
            with db:
                db.execute("INSERT INTO role(name,isDelete) VALUES('first',0),('second',0)")
            for text in ('x' * 65536, '\t' * 33000, 'valid'):
                with db:
                    db.execute("UPDATE role SET desc=? WHERE name='second'", (text,))
                status, _, raw = request(port, 'GET', '/admin/auth/role?limit=100', cookie=cookie)
                reply = json.loads(raw)
                if text == 'valid':
                    assert status == 200 and reply['data'][-1]['desc'] == text
                else:
                    assert status == 500 and not reply['result'] and 'data' not in reply
            # Legacy contact text can contain NUL. A missing balance must keep both null amounts.
            with db:
                db.execute("INSERT INTO member(username,balance) VALUES('page_old',-1),('page_new',0)")
            path = '/admin/member/user?search=page%25'
            for text in ('x' * 33000, '\t' * 17000, '中\0文'):
                with db:
                    db.execute("UPDATE member SET nickname=?,phone=?,email=? WHERE username='page_old'", (text,) * 3)
                status, _, raw = request(port, 'GET', path, cookie=cookie)
                if text != '中\0文':
                    assert status == 500 and 'data' not in json.loads(raw)
                    continue
                latest, old = json.loads(raw)['data']
                assert status == 200 and latest['balance_available'] and latest['balance'] == 0
                assert latest['nickname'] == latest['phone'] == latest['email'] == ''
                assert old['nickname'] == old['phone'] == old['email'] == text
                assert not old['balance_available'] and old['balance'] is None and old['balance_micros'] is None
            with db:
                db.execute("UPDATE plugin_runtime SET status=? WHERE xid='hello-sdk'", ('x' * 65536,))
            status, _, raw = request(port, 'GET', '/admin/plugin/list', cookie=cookie)
            assert status == 500 and 'data' not in json.loads(raw)
            with db:
                db.execute("UPDATE plugin_runtime SET status=NULL WHERE xid='hello-sdk'")
            status, _, raw = request(port, 'GET', '/admin/plugin/list', cookie=cookie)
            assert status == 200 and next(r for r in json.loads(raw)['data'] if r['name'] == 'hello-sdk')['status'] == 'discovered'
            check_form_limit(site, port, cookie)
            check_menu_tree(port, db, cookie)
    print('PASS route synchronization rollback, legacy rows and restart')


def time_recovery():
    # v2 converted mail creation times, but left the send time in local calendar seconds.
    for version in (0, 2):
        port = spare_port()
        site = fixture(port)
        now = 1767225600
        legacy = now + 62167219200 + int(datetime.now().astimezone().utcoffset().total_seconds())
        us = now * 1000000
        with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
            db.executescript(f"""
                PRAGMA user_version={version};
                INSERT INTO mail_task(status,createTime,updateTime,sendTime)
                    VALUES('success',{us if version else legacy},{legacy+1},{legacy+2});
                INSERT INTO notify_recipient(createTime,readTime) VALUES({legacy},0);
                INSERT INTO standalone_page(createTime,updateTime) VALUES({legacy},{us+123});
                CREATE TABLE mail_template(id INTEGER PRIMARY KEY,createTime INTEGER,updateTime INTEGER);
                INSERT INTO mail_template(createTime,updateTime) VALUES({legacy},0);
                CREATE TRIGGER stop_conversion BEFORE UPDATE OF createTime ON standalone_page
                    BEGIN SELECT RAISE({"IGNORE" if version else "ABORT,'fixture'"}); END;
            """)
            with server(site, port, ready_status=503):
                assert db.execute('PRAGMA user_version').fetchone() == (version,)
                assert db.execute('SELECT updateTime,sendTime FROM mail_task').fetchone() == (legacy+1, legacy+2)
            db.execute('DROP TRIGGER stop_conversion')
            with server(site, port):
                assert db.execute('PRAGMA user_version').fetchone() == (3,)
                assert db.execute('SELECT createTime,updateTime,sendTime FROM mail_task').fetchone() == (
                    us, us+1000000, us+2000000)
                assert db.execute('SELECT createTime,readTime FROM notify_recipient').fetchone() == (us, 0)
                assert db.execute('SELECT createTime,updateTime FROM mail_template').fetchone() == (us, 0)
                assert db.execute('SELECT createTime,updateTime FROM standalone_page').fetchone() == (us, us+123)
    print('PASS time migration from legacy and v2, rollback, mixed units and unset fields')


def main():
    time_recovery()
    route_recovery()
    install_recovery()
    install_recovery(legacy_empty=True)
    root_digest = hashlib.sha256((ROOT / 'data/db/main.db').read_bytes()).digest()
    port = spare_port()
    site = fixture(port)
    database = site / 'data/db/main.db'
    cookie = None

    def admin(method, path, body=None, result=True):
        status, _, raw = request(port, method, path, body, cookie)
        data = json.loads(raw)
        assert status == 200 and data['result'] is result, (status, data)
        return data

    def login():
        _, headers, raw = request(port, 'POST', '/admin/login', {
            'username': USER, 'password': client_hash(USER, PASSWORD)})
        assert json.loads(raw)['result']
        return headers['Set-Cookie'].split(';')[0]

    def sql(statement, params=()):
        with closing(sqlite3.connect(database)) as db, db:
            return db.execute(statement, params).fetchall()

    model = 'regression.mainline'
    target = site / 'plugin' / model
    public_list = f'/api/plugin/{model}/list'

    def save_model(title, xid=model, result=True):
        return admin('POST', '/admin/content/save', {
            'xid': xid, 'generatedPluginXid': model, 'title': title,
            'fields': [{'name': 'title', 'type': 'input', 'label': 'Title'}]}, result)

    def applied():
        return sql('SELECT applied_revision FROM content_model WHERE xid=?', (model,))[0][0]

    with server(site, port):
        cookie = login()
        # The editor sends local wall-clock text and the legacy checkbox used 1.
        when = (datetime.now() + timedelta(days=1)).strftime('%Y-%m-%d %H:%M:%S')
        task = {'name': 'review-once', 'enabled': 1, 'scheduleType': 'once',
                'onceAtText': when, 'execType': 'shell', 'shellType': 'cmd',
                'timeoutSec': 8, 'codeText': '@echo review'}
        preview = '/admin/sched/preview'
        assert admin('POST', preview, {'scheduleType': 'once', 'onceAtText': when})['data'][0]['text'] == when
        interval = dict(scheduleType='interval', intervalValue=13, intervalUnit='second')
        times = [row['at'] for row in admin('POST', preview, interval)['data']]
        assert len(times) == 5 and all(b - a == 13_000_000 for a, b in zip(times, times[1:]))
        for invalid in (dict(interval, startAtText='bad'), dict(interval, startAtText=123),
                        dict(interval, intervalValue=0), {'scheduleType': 'cron'}):
            admin('POST', preview, invalid, False)
        admin('POST', preview, dict(task, onceAtText=when + '\0bad'), False)
        admin('POST', '/admin/sched/task/save', interval, False)
        once = admin('POST', '/admin/sched/task/save', task)['id']
        padded = f'{once:023d}'
        admin('GET', '/admin/sched/task?id=' + padded + '9000', result=False)
        admin('POST', '/admin/sched/task/copy?id=' + padded + '%39999', result=False)
        admin('DELETE', '/admin/sched/task/delete?id=' + padded + 'x', result=False)
        assert admin('GET', f'/admin/sched/task?id=%20{once:064d}%20')['data']['id'] == once
        detail = admin('GET', f'/admin/sched/task?id={once}')['data']
        assert detail['enabled'] and detail['onceAtText'] == when
        admin('PUT', '/admin/sched/task/save', dict(task, id=once, name='review-edited'))
        for flag in (2, -1, 'true', None, []):
            admin('PUT', '/admin/sched/task/save', dict(task, id=once, enabled=flag), False)
        assert admin('GET', f'/admin/sched/task?id={once}')['data']['enabled']
        dashboard = admin('GET', '/admin/sched/dashboard')['data']
        assert dashboard['total'] == dashboard['stats']['totalTasks']
        assert dashboard['enabled'] == dashboard['stats']['enabledTasks']
        assert any(row['id'] == once and row['nextRunText'] == when for row in dashboard['upcoming'])
        assert not dashboard['recentRuns'] and dashboard['health']['runCount24h'] == 0
        admin('POST', '/admin/sched/task/batch_enable', {'ids': [once], 'enabled': 0})
        assert not admin('GET', f'/admin/sched/task?id={once}')['data']['enabled']
        other = admin('POST', '/admin/sched/task/save', dict(task, enabled=0, name='other'))['id']

        save = '/admin/sched/task/save'
        # No C string prefix may replace the original task or choose a batch action.
        fields = dict(task, customText='data', workDir='.', overlapPolicy='skip', misfirePolicy='skip',
                      cronExpr='0 */5 * * * *', intervalUnit='second')
        for key, value in fields.items():
            if isinstance(value, str):
                for invalid in (value + '\0bad', None, 1):
                    admin('PUT', save, dict(fields, id=other, **{key: invalid}), False)
        admin('PUT', save, dict(task, id=other, intervalValue='60'), False)
        admin('POST', '/admin/sched/task/batch_enable', {'ids': [other], 'op': 'enable\0bad'}, False)
        assert sql('SELECT name,enabled,configRevision FROM sched_task WHERE id=?', (other,)) == [('other', 0, 0)]
        copy = f'/admin/sched/task/copy?id={once}'
        for timing, action in (('BEFORE', 'IGNORE'), ('AFTER', "FAIL,'test'")):
            sql(f"CREATE TRIGGER reject_task {timing} INSERT ON sched_task BEGIN SELECT RAISE({action}); END")
            assert 'id' not in admin('POST', save, task, False)
            assert 'id' not in admin('POST', copy, result=False)
            sql('DROP TRIGGER reject_task')
        sql("CREATE TRIGGER reject_edit AFTER UPDATE ON sched_task WHEN new.name='rejected' "
            "BEGIN SELECT RAISE(FAIL,'test'); END")
        admin('PUT', save, dict(task, id=other, name='rejected'), False)
        sql('DROP TRIGGER reject_edit')
        assert sql('SELECT name FROM sched_task WHERE systemKey IS NULL ORDER BY id') == [('review-edited',), ('other',)]
        sql('UPDATE sched_task SET pendingRun=1 WHERE id=?', (other,))
        edit = dict(task, name='other', id=other)
        del edit['enabled']
        admin('PUT', save, edit)
        assert sql('SELECT enabled,pendingRun,nextRunAt FROM sched_task WHERE id=?', (other,)) == [(0, 0, 0)]
        duplicate = admin('POST', copy)['id']
        assert sql('SELECT name,enabled,nextRunAt,codeText FROM sched_task WHERE id=?', (duplicate,)) == [
            ('review-edited (copy)', 0, 0, task['codeText'])]
        admin('DELETE', f'/admin/sched/task/delete?id={duplicate}')

        for timing, action in (('BEFORE', 'IGNORE'), ('AFTER', "FAIL,'test'")):
            sql(f"CREATE TRIGGER reject_run {timing} INSERT ON sched_run_log BEGIN SELECT RAISE({action}); END")
            admin('POST', f'/admin/sched/task/run?id={other}', result=False)
            admin('POST', '/admin/sched/task/batch_run', {'ids': [other]}, False)
            assert sql('SELECT runningCount,lastStatus FROM sched_task WHERE id=?', (other,)) == [(0, '')]
            assert not sql('SELECT id FROM sched_run_log')
            sql('DROP TRIGGER reject_run')

        sql("CREATE TRIGGER defer_first BEFORE INSERT ON sched_run_log WHEN new.taskName IN ('deferred','blocked') "
            "BEGIN SELECT RAISE(IGNORE); END")
        due = time.time_ns() // 1000 + 300000
        # A full page of failed claims, each both queued and due, must not starve later work.
        sql("""WITH RECURSIVE rows(n) AS (VALUES(1) UNION ALL SELECT n+1 FROM rows WHERE n<40)
               INSERT INTO sched_task(name,scheduleType,execType,overlapPolicy,pendingRun,intervalValue,intervalUnit,nextRunAt)
               SELECT 'blocked','interval','shell','queue_one',1,60,'second',? FROM rows""", (due,))
        for name in ('deferred', 'behind'):
            admin('POST', save, dict(task, name=name, onceAt=due))
        for expected in ([('behind',)], [('behind',), ('deferred',)]):
            for _ in range(60):
                if sql("SELECT taskName FROM sched_run_log WHERE status='success' ORDER BY id") == expected:
                    break
                time.sleep(.1)
            else:
                raise AssertionError('blocked claim stalled due tasks or failed to retry')
            if len(expected) == 1:
                assert sql("SELECT count(*) FROM sched_task WHERE name='blocked' AND pendingRun=1 "
                           "AND runningCount=0 AND nextRunAt=?", (due,)) == [(40,)]
                sql("DELETE FROM sched_task WHERE name='blocked'")
                sql('DROP TRIGGER defer_first')
        sql("DELETE FROM sched_task WHERE name IN ('deferred','behind')")
        sql("DELETE FROM sched_run_log")

        listed = admin('GET', '/admin/sched/tasks?search=review-edited')
        assert listed['count'] == 1 and listed['data'][0]['id'] == once and not listed['data'][0]['managed']
        sql("INSERT INTO sched_run_log(taskId,status) VALUES(?,'success'),(?,'failed'),(?,'success'),(?,'failed')",
            (once, once, once, other))
        for query, total in [('', 4), ('status=failed', 2), (f'taskId={once}', 3),
                             (f'taskId={once}&status=success', 2), ('taskId=-1&status=missing', 0)]:
            result = admin('GET', '/admin/sched/logs?' + query)
            assert result['count'] == len(result['data']) == total
            page = admin('GET', '/admin/sched/logs?page=2&limit=1&' + query)
            assert page['count'] == total and page['data'] == result['data'][1:2]
        for path in ('tasks', 'logs'):
            page = admin('GET', f'/admin/sched/{path}?page=21474838&limit=100')
            assert page['count'] and not page['data']

        # The log page lists and exports by URL, but sends the same selection as JSON to clear.
        logs = '/admin/sched/logs'
        start = '2025-06-07 12:30:41'
        stamp = int(datetime.fromisoformat(start).timestamp()) * 1_000_000
        sql("UPDATE sched_run_log SET startTime=?, stdoutText='job 50%_OK'", (stamp + 999999,))
        sql("INSERT INTO sched_run_log(taskId,status,startTime,stderrText) VALUES(?,'success',?,'50%_ok'),"
            "(?,'success',?,'500OK')", (once, stamp + 1000000, once, stamp))
        filters = dict(taskId=once, status='success', startFrom=start, startTo=start, keyword='50%_ok')
        # A newer ID can have an earlier timestamp. Paginate and export by descending ID.
        window = dict(startFrom=start, startTo=start, status='success')
        expected = [row[0] for row in sql("SELECT id FROM sched_run_log WHERE status='success' "
                                        "AND startTime BETWEEN ? AND ? ORDER BY id DESC", (stamp, stamp+999999))]
        assert len(expected) == 3
        page = admin('GET', logs + '?limit=1&page=2&' + urlencode(window))
        assert page['count'] == 3 and [row['id'] for row in page['data']] == expected[1:2]
        code, _, raw = request(port, 'GET', logs + '/export?' + urlencode(window), cookie=cookie)
        assert code == 200 and [row['id'] for row in json.loads(raw)] == expected
        query = urlencode(filters)
        found = admin('GET', logs + '?' + query)
        assert found['count'] == 2 and len(found['data']) == 2
        code, _, raw = request(port, 'GET', logs + '/export?' + query, cookie=cookie)
        assert code == 200 and [row['id'] for row in json.loads(raw)] == [row['id'] for row in found['data']]
        log_id = found['data'][0]['id']
        assert 'stdoutText' not in found['data'][0]
        code, _, raw = request(port, 'GET', logs + f'/export?logId={log_id}', cookie=cookie)
        assert code == 200 and [(r['id'], r['stdout']) for r in json.loads(raw)] == [(log_id, 'job 50%_OK')]
        before = sql('SELECT id FROM sched_run_log ORDER BY id')
        for invalid in ({'taskId': 'missing'}, {'taskId': None}, {'startTo': 'bad'}, {'taskID': once}, {'logId': -1},
                        {'startFrom': start, 'startTo': '2025-06-07 12:30:40'}, {'keyword': 'x' * 513}):
            admin('POST', logs + '/clear', invalid, False)
        for invalid in ('?taskId=bad', '?taskId=1&taskId=2', '?status=%00'):
            admin('POST', logs + '/clear' + invalid, {}, False)
        for action in ("FAIL,'test'", "IGNORE"):
            sql(f"CREATE TRIGGER reject_log_clear BEFORE DELETE ON sched_run_log WHEN old.id={found['data'][0]['id']} "
                f"BEGIN SELECT RAISE({action}); END")
            admin('POST', logs + '/clear', filters, False)
            assert sql('SELECT id FROM sched_run_log ORDER BY id') == before
            sql('DROP TRIGGER reject_log_clear')
        admin('POST', logs + '/clear', filters)
        assert sql('SELECT id FROM sched_run_log ORDER BY id') == [
            pair for pair in before if pair[0] not in {row['id'] for row in found['data']}]
        admin('POST', logs + f'/clear?taskId={other}', {})
        assert admin('GET', logs)['count'] == 3
        admin('POST', logs + '/clear', {})
        assert admin('GET', logs)['count'] == 0
        code, headers, raw = request(port, 'GET', logs + '/export', cookie=cookie)
        assert code == 200 and raw == b'[]' and 'sched_logs.json' in headers['Content-Disposition']
        out, err = '中文\x00line\n"ok"', 'first\x00' + 'z' * 65536
        sql("INSERT INTO sched_run_log(taskId,taskName,status,exitCode,stdoutText,stderrText,message) "
            "VALUES(?,NULL,'failed',-1,?,?,NULL)", (once, out, err))
        code, _, raw = request(port, 'GET', logs + '/export', cookie=cookie)
        entry, = json.loads(raw)
        assert code == 200 and entry['stdout'] == out and entry['stderr'] == err
        assert entry['exitCode'] == -1 and entry['taskName'] == entry['message'] == ''
        assert 'stdoutEncoding' not in entry and 'stderrEncoding' not in entry
        sql("UPDATE sched_run_log SET stderrText=CAST(x'E7AC' AS TEXT),taskName=?,message=?,status=?,startTime=? "
            "WHERE taskId=?", (out, b'\xff\0A', 'success\0other', time.time_ns() // 1000 - 1000000, once))
        code, _, raw = request(port, 'GET', logs + '/export', cookie=cookie)
        entry, = json.loads(raw)
        assert code == 200 and entry['stdout'] == out and 'stdoutEncoding' not in entry
        assert (entry['stderrEncoding'], entry['stderr']) == ('base64', '56w=')
        dashboard = admin('GET', '/admin/sched/dashboard')['data']
        assert dashboard['lastDayStatus'] == {'success\0other': 1} and dashboard['health']['success24h'] == 0
        page, = admin('GET', logs)['data']
        assert dashboard['recentRuns'] == [page] and 'stdout' not in page and 'stderr' not in page
        for row in (page, entry):
            assert row['taskName'] == out and row['status'] == 'success\0other'
            assert (row['messageEncoding'], row['message']) == ('base64', '/wBB')
        admin('POST', logs + '/clear', {})

        now = int(time.time())
        earlier = now - 23 * 3600
        sql("INSERT INTO sched_run_log(taskId,startTime,status) VALUES(?,?,'success'),(?,?,'timeout'),(?,?,'failed')",
            (once, now * 1000000, once, earlier * 1000000, other, (now - 26 * 3600) * 1000000))
        dashboard = admin('GET', '/admin/sched/dashboard')['data']
        assert dashboard['lastDayStatus'] == {'success': 1, 'timeout': 1}
        assert dashboard['health'] == {'runCount24h': 2, 'success24h': 1, 'failed24h': 0, 'timeout24h': 1}
        today = datetime.now().date()
        if datetime.fromtimestamp(now).date() == today:
            assert dashboard['stats']['todayRuns'] == 1 + (datetime.fromtimestamp(earlier).date() == today)
            assert dashboard['stats']['todayFailed'] == 0
        assert [row['status'] for row in dashboard['recentRuns']] == ['failed', 'timeout', 'success']
        assert all('stdout' not in row and not row['finishTimeText'] for row in dashboard['recentRuns'])
        # Count past custom statuses, merge both representations of an unset name, exclude future runs.
        sql("INSERT INTO sched_run_log(startTime,status) VALUES(?1,'custom'),(?1,'custom'),(?1,NULL),(?1,''),(?2,'failed')",
            (now * 1000000, (now + 3600) * 1000000))
        dashboard = admin('GET', '/admin/sched/dashboard')['data']
        assert dashboard['lastDayStatus'] == {'success': 1, 'timeout': 1, 'custom': 2, '': 2}
        assert dashboard['health']['runCount24h'] == sum(dashboard['lastDayStatus'].values()) == 6
        sql("INSERT INTO sched_run_log(status) VALUES('running')")
        for state, count in [('running', 1), ('success', 1), ('timeout', 1), ('custom', 2)]:
            rows = admin('GET', logs + '?status=' + state)['data']
            assert [row['status'] for row in rows] == [state] * count
        admin('POST', logs + '/clear', {'status': 'custom'})
        assert sql('SELECT status FROM sched_run_log ORDER BY id') == [
            (s,) for s in ('success', 'timeout', 'failed', None, '', 'failed', 'running')]

        def exported(body=None, query=''):
            method, path = ('GET', 'export') if body is None else ('POST', 'export_selected')
            code, _, raw = request(port, method, '/admin/sched/' + path + query, body, cookie)
            assert code == 200
            return [item['name'] for item in json.loads(raw)]

        assert exported() == ['review-edited', 'other']
        assert exported(query=f'?id={once}') == ['review-edited']
        assert exported(query='?search=EW-ed') == ['review-edited']
        assert admin('GET', '/admin/sched/tasks?search=EW-ed')['count'] == 1
        for query in ('id=bad', 'id=0', 'id=1&id=2', 'id=', 'unknown=x', 'search=' + 'a' * 513):
            admin('GET', '/admin/sched/export?' + query, result=False)
        assert exported({'ids': [once, once]}) == ['review-edited']
        for body in ({}, {'ids': []}, {'ids': once}, {'ids': [0, None, False]}):
            assert not exported(body)
        # The browser wraps the exported array and chooses a conflict policy.
        transfer = '/admin/sched/import'
        record = dict(task, name='other', id=once, enabled=0)
        admin('POST', transfer, dict(record, conflictPolicy='overwrite\0bad'), False)
        invalid = admin('POST', transfer, dict(record, codeText='changed\0bad', conflictPolicy='overwrite'), False)
        assert (invalid['count'], invalid['failed']) == (0, 1)
        malformed = [dict(record, enabled='true'), dict(record, customText={}), dict(record, shellType=None)]
        invalid = admin('POST', transfer, dict(tasks=malformed, conflictPolicy='overwrite'), False)
        assert (invalid['count'], invalid['failed']) == (0, len(malformed))
        assert sql('SELECT codeText FROM sched_task WHERE id=?', (other,)) == [(task['codeText'],)]
        assert admin('POST', transfer, [record])['skipped'] == 1
        renamed = admin('POST', transfer, dict(tasks=[record, record], conflictPolicy='rename'))
        assert renamed['count'] == 2 and exported(query='?search=other') == [
            'other', 'other - 导入副本', 'other - 导入副本 2']
        left, right = (dict(record, name='merge-' + key) for key in ('a', 'b'))
        copies = [left, right, dict(left, name='merge-a - 导入副本 2'), left, right,
                  dict(left, codeText=''), right, left]
        renamed = admin('POST', transfer, dict(tasks=copies, conflictPolicy='rename'), False)
        assert (renamed['count'], renamed['failed']) == (7, 1)
        assert exported(query='?search=merge-') == [
            'merge-a', 'merge-b', 'merge-a - 导入副本 2', 'merge-a - 导入副本',
            'merge-b - 导入副本', 'merge-b - 导入副本 2', 'merge-a - 导入副本 3']
        admin('POST', transfer, dict(record, codeText='@echo replaced', conflictPolicy='overwrite'))
        assert sql('SELECT codeText FROM sched_task WHERE id IN (?,?) ORDER BY id', (once, other)) == [
            (task['codeText'],), ('@echo replaced',)]
        for data in ([], {'tasks': None}, dict(record, conflictPolicy='invalid')):
            admin('POST', transfer, data, False)
        mixed = admin('POST', transfer, [{}, record, dict(record, name='ok')], False)
        assert (mixed['count'], mixed['skipped'], mixed['failed']) == (1, 1, 1)
        for action in ("FAIL,'test'", "IGNORE"):
            sql("CREATE TRIGGER reject_import BEFORE INSERT ON sched_task WHEN new.name='reject' "
                f"BEGIN SELECT RAISE({action}); END")
            admin('POST', transfer, [dict(record, name='first'), dict(record, name='reject')], False)
            assert not sql("SELECT id FROM sched_task WHERE name IN ('first','reject')")
            sql('DROP TRIGGER reject_import')
        managed_name = sql('SELECT name FROM sched_task WHERE systemKey IS NOT NULL')[0][0]
        admin('POST', transfer, dict(record, name=managed_name, conflictPolicy='overwrite'), False)
        assert not exported(query='?' + urlencode({'search': managed_name}))

        batch = '/admin/sched/task/batch_'
        pair = [once, other]
        for body in ({'op': 'delete'}, {'op': 'enable', 'enabled': False}, {'enabled': 2}):
            admin('POST', batch + 'enable', dict(body, ids=pair), False)
        for action in ("FAIL,'test'", "IGNORE"):
            sql(f"CREATE TRIGGER reject_task_batch BEFORE UPDATE ON sched_task WHEN old.id={other} "
                f"BEGIN SELECT RAISE({action}); END")
            admin('POST', batch + 'enable', {'ids': pair, 'enabled': True}, False)
            admin('POST', batch + 'delete', {'ids': pair, 'op': 'delete'}, False)
            assert sql('SELECT enabled,isDelete FROM sched_task WHERE id IN (?,?)', pair) == [(0, 0)] * 2
            sql('DROP TRIGGER reject_task_batch')
        admin('POST', batch + 'enable', {'ids': [other], 'op': 'enable'})
        assert sql('SELECT enabled,nextRunAt=onceAt FROM sched_task WHERE id=?', (other,)) == [(1, 1)]
        sql("UPDATE sched_task SET runningCount=1,isRunning=1,pendingRun=1,retryState=1,parallelLimit=2,"
            "workDir='temp',lastFinishAt=? WHERE id=?", (stamp, other))
        running = admin('GET', '/admin/sched/tasks?search=other')['data']
        row = next(r for r in running if r['id'] == other)
        assert row['isRunning'] and row['parallelLimit'] == 2 and row['workDir'] == 'temp'
        assert not row['lastRunText'] and row['lastFinishText'] == start and 'codeText' not in row
        admin('DELETE', f'/admin/sched/task/delete?id={other}', result=False)
        admin('POST', f'/admin/sched/task/enable?id={other}&enabled=0')
        assert sql('SELECT enabled,nextRunAt,pendingRun,retryState,runningCount FROM sched_task WHERE id=?',
                   (other,)) == [(0, 0, 0, 0, 1)]
        managed = sql('SELECT id FROM sched_task WHERE systemKey IS NOT NULL')[0][0]
        admin('POST', batch + 'delete', {'ids': [managed, other, once]})
        assert sql('SELECT isDelete FROM sched_task WHERE id=?', (managed,)) == [(0,)]
        sql('UPDATE sched_task SET runningCount=0,isRunning=0 WHERE id=?', (other,))
        assert not exported(query=f'?id={managed}') and not exported(query=f'?id={once}')
        assert exported({'ids': [other, once]}) == ['other']
        admin('DELETE', f'/admin/sched/task/delete?id={other}')

        queued = admin('POST', '/admin/sched/task/save', dict(
            task, name='review-queued', scheduleType='interval', intervalValue=3600, intervalUnit='second',
            overlapPolicy='queue_one'))['id']
        future = int(time.time() * 1e6) + 3600 * 1000000
        sql("UPDATE sched_task SET pendingRun=1,nextRunAt=? WHERE id=?", (future, queued))
        for _ in range(60):
            if sql("SELECT triggerSource,status FROM sched_run_log WHERE taskId=?", (queued,)) == [('queued', 'success')]:
                break
            time.sleep(.1)
        else:
            raise AssertionError('queued run did not start ahead of its next scheduled time')
        assert sql("SELECT pendingRun,nextRunAt FROM sched_task WHERE id=?", (queued,)) == [(0, future)]
        for timing, action in (('BEFORE', 'IGNORE'), ('AFTER', "FAIL,'test'")):
            sql(f"CREATE TRIGGER reject_finish {timing} UPDATE ON sched_run_log WHEN new.status='success' "
                f"BEGIN SELECT RAISE({action}); END")
            admin('POST', f'/admin/sched/task/run?id={queued}')
            for _ in range(60):
                if sql('SELECT status FROM sched_run_log WHERE taskId=? ORDER BY id DESC LIMIT 1',
                       (queued,)) == [('interrupted',)]:
                    break
                time.sleep(.1)
            else:
                raise AssertionError('rejected output left a running log')
            assert sql('SELECT runningCount,lastStatus,nextRunAt FROM sched_task WHERE id=?',
                       (queued,)) == [(0, 'success', future)]
            sql('DROP TRIGGER reject_finish')
        assert admin('GET', logs + f'?taskId={queued}&status=interrupted')['count'] == 2
        admin('DELETE', f'/admin/sched/task/delete?id={queued}')

        parallel = admin('POST', '/admin/sched/task/save', dict(
            task, name='review-parallel', scheduleType='interval', intervalValue=1, intervalUnit='second',
            overlapPolicy='parallel', parallelLimit=2,
            codeText='@powershell -NoProfile -Command "Start-Sleep -Seconds 3"'))['id']
        for _ in range(60):
            if sql('SELECT runningCount FROM sched_task WHERE id=?', (parallel,))[0][0] == 2:
                break
            time.sleep(.1)
        else:
            raise AssertionError('automatic runs never overlapped')
        admin('POST', f'/admin/sched/task/enable?id={parallel}&enabled=0')
        timeout = admin('POST', '/admin/sched/task/save', dict(
            task, name='review-timeout', timeoutSec=1,
            codeText='@powershell -NoProfile -Command "Start-Sleep -Seconds 10"'))['id']
        admin('POST', f'/admin/sched/task/run?id={timeout}')
        for _ in range(45):
            if sql('SELECT lastStatus FROM sched_task WHERE id=?', (timeout,))[0][0] == 'timeout':
                break
            time.sleep(.1)
        else:
            raise AssertionError('scheduler did not enforce the configured timeout')
        print('PASS scheduler form contract, batch/single actions, automatic overlap and timeout')

        save_model('First revision')
        save_model('Conflicting model', 'regression.other', result=False)
        admin('POST', '/admin/content/generate', {'xid': model})
        assert applied() == 0 and request(port, 'GET', public_list)[0] == 404
        admin('POST', '/admin/plugin/enable', {'name': model})
        assert applied() == 1 and request(port, 'GET', public_list)[0] == 200

        save_model('Second revision')
        manifest = target / 'plugin.json'
        original_manifest = manifest.read_bytes()
        entry = target / 'generated/main.c'
        model_source = entry.parent / 'model.inc'
        source = model_source.read_bytes()
        temporary_entry = entry.with_suffix('.old')
        entry.rename(temporary_entry)
        entry.mkdir()  # Block one staged file while allowing the manifest write.
        admin('POST', '/admin/content/generate', {'xid': model}, result=False)
        assert manifest.read_bytes() == original_manifest and applied() == 1
        entry.rmdir()
        temporary_entry.rename(entry)
        admin('POST', '/admin/content/generate', {'xid': model})
        assert applied() == 1
        next_source = entry.read_bytes()
        entry.write_bytes(b'#error deliberate compile failure\n')
        admin('POST', '/admin/plugin/reload', {'name': model}, result=False)
        assert applied() == 1 and request(port, 'GET', public_list)[0] == 200
        start = b'static int Content_OnStart(XAdminPluginHandle handle)'
        assert start in next_source
        marker = b'static int FailedCandidateOriginalStart(XAdminPluginHandle handle)'
        broken = next_source.replace(start, marker, 1)
        broken = broken.replace(marker, start + b' { (void)handle; return -1; }\n' + marker, 1)
        entry.write_bytes(broken)
        admin('POST', '/admin/plugin/reload', {'name': model}, result=False)
        assert applied() == 1 and request(port, 'GET', public_list)[0] == 200
        entry.write_bytes(next_source)
        admin('POST', '/admin/plugin/reload', {'name': model})
        assert applied() == 2 and request(port, 'GET', public_list)[0] == 200
        assert source != model_source.read_bytes()
        print('PASS unique CMS target, atomic generation and compile/start reload recovery')

        sql("CREATE TRIGGER reject_upload BEFORE INSERT ON attachment BEGIN SELECT RAISE(ABORT,'test'); END")
        uploads = site / 'data/uploads'
        before = {path for path in uploads.rglob('*') if path.is_file()}
        content_type, payload = multipart({'modelName': 'regression'}, 'file', 'test.zip', b'disposable')
        assert json.loads(post(port, '/admin/attachment/upload', cookie, content_type, payload)[1])['result'] is False
        assert {path for path in uploads.rglob('*') if path.is_file()} == before
        print('PASS failed attachment insert leaves no file')

    now = time.time_ns() // 1000
    sql("UPDATE sched_task SET enabled=1,nextRunAt=0,isRunning=1,runningCount=1,"
        "misfirePolicy='run_once',scheduleType='once',codeText='@echo resumed' WHERE id=?", (parallel,))
    sql("INSERT INTO sched_run_log(taskId,taskName,startTime,status) VALUES(?,'interrupted',?,'running')",
        (parallel, now))
    missed = sql("INSERT INTO sched_task(name,scheduleType,execType,shellType,codeText,onceAt,nextRunAt) "
                 "VALUES('missed','once','shell','cmd','@echo skipped',2,2) RETURNING id")[0][0]
    sql(f"CREATE TRIGGER block_skip BEFORE UPDATE ON sched_task WHEN old.id={missed} AND new.enabled=0 "
        "AND old.runningCount=0 BEGIN SELECT RAISE(IGNORE); END")
    pending = sql("INSERT INTO content_generation(model_id,target_revision,plugin_xid,status,create_time) "
                  "SELECT id,3,?,'pending',? FROM content_model WHERE xid=? RETURNING id", (model, now, model))[0][0]
    previous = target.parent / '.content-previous' / model
    previous.parent.mkdir(exist_ok=True)
    target.rename(previous)
    with server(site, port):
        assert request(port, 'GET', public_list)[0] == 200 and applied() == 2
        assert sql('SELECT status FROM content_generation WHERE id=?', (pending,)) == [('failed',)]
        due = time.time_ns() // 1000 + 300000
        fresh = sql("INSERT INTO sched_task(name,scheduleType,execType,shellType,codeText,onceAt,nextRunAt) "
                    "VALUES('fresh','once','shell','cmd','@echo fresh',?,?) RETURNING id", (due, due))[0][0]
        for _ in range(60):
            if sql('SELECT lastStatus FROM sched_task WHERE id=?', (fresh,)) == [('success',)]:
                break
            time.sleep(.1)
        else:
            raise AssertionError('recovery blocked a newly due task')
        assert sql('SELECT nextRunAt FROM sched_task WHERE id=?', (parallel,)) == [(1,)]
        assert not sql('SELECT id FROM sched_run_log WHERE taskId=?', (missed,))
        sql('DROP TRIGGER block_skip')
        for _ in range(60):
            if sql('SELECT lastStatus FROM sched_task WHERE id=?', (parallel,))[0][0] == 'success':
                break
            time.sleep(.1)
        else:
            raise AssertionError('interrupted task did not resume')
        assert sql('SELECT enabled,nextRunAt FROM sched_task WHERE id=?', (missed,)) == [(0, 0)]
        assert not sql('SELECT id FROM sched_run_log WHERE taskId=?', (missed,))
        assert sql("SELECT status FROM sched_run_log WHERE taskName='interrupted'") == [('interrupted',)]
    assert hashlib.sha256((ROOT / 'data/db/main.db').read_bytes()).digest() == root_digest
    print('PASS interrupted package publication and scheduler task recover on restart')


if __name__ == '__main__':
    main()
