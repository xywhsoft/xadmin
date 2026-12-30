# -*- coding: utf-8 -*-
"""sched 家族功能探针：CRUD/启停/复制/示例/预览/批量、shell 与 C 双执行器真跑、
运行日志、导入导出、调度线程自动触发（短间隔任务）。"""
import json
import os
import shutil
import sqlite3
import time
from contextlib import closing

import smoke
from mainline_recovery_e2e import server, spare_port


def login(port):
    _, headers, body = smoke.request(port, 'POST', '/admin/login', {'username': smoke.USER,
        'password': smoke.client_hash(smoke.USER, smoke.PASSWORD)})
    assert json.loads(body)['result'], body
    return headers['Set-Cookie'].split(';')[0]


def check_recovery(site, port):
    with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
        db.executescript("""
            INSERT INTO sched_task(name,scheduleType,execType,enabled,runningCount,isRunning,lastStatus)
                VALUES('restart','once','shell',0,1,1,'running');
            INSERT INTO sched_run_log(taskId,taskName,status) SELECT id,name,'running' FROM sched_task WHERE name='restart';
            CREATE TABLE idx_sched_task_system(x);
        """)
        state = """SELECT runningCount,lastStatus,status FROM sched_task t JOIN sched_run_log l
                   ON t.id=l.taskId WHERE t.name='restart'"""
        for failure in ('index', 'task', 'run_log'):
            if failure != 'index':
                db.execute(f"CREATE TRIGGER skip BEFORE UPDATE ON sched_{failure} BEGIN SELECT RAISE(IGNORE); END")
            with server(site, port, ready_status=503):
                assert db.execute(state).fetchall() == [(1, 'running', 'running')]
                assert not db.execute("SELECT name FROM pragma_table_info('sched_task') "
                                      "WHERE name IN ('configRevision','systemKey')").fetchall()
                assert not db.execute("SELECT name FROM sqlite_master WHERE type='index' AND name LIKE 'idx_sched_%'").fetchall()
            db.execute('DROP TABLE idx_sched_task_system' if failure == 'index' else 'DROP TRIGGER skip')
        # Inject a failed script allocation only in the disposable recovery host.
        source = site / 'modules/sched.h'
        original = source.read_bytes()
        copy = b'return s ? xrtStrDup(s) : NULL;'
        assert original.count(copy) == 1
        try:
            # Shorten the worker lock wait only in this fixture.
            timeout = b'sqlite3_busy_timeout(db, 5000);'
            assert original.count(timeout) == 1
            fixture = original.replace(timeout, b'sqlite3_busy_timeout(db, 60);')
            source.write_bytes(fixture.replace(copy, b'if (s && !strcmp(s, "echo lost")) return NULL; ' + copy))
            with smoke.limited_json(site, 2048), server(site, port):
                assert db.execute(state).fetchall() == [(0, 'interrupted', 'interrupted')]
                print('PASS scheduler schema and interrupted run recovery roll back together')
                task = db.execute("UPDATE sched_task SET codeText='echo lost' WHERE name='restart' RETURNING id").fetchone()[0]
                db.commit()
                cookie = login(port)
                body = smoke.request(port, 'POST', f'/admin/sched/task/run?id={task}', cookie=cookie)[2]
                assert not json.loads(body)['result'] and b'load task configuration' in body, body
                assert db.execute(state).fetchall() == [(0, 'interrupted', 'interrupted')]
                detail = f'/admin/sched/task?id={task}'
                for text in (b'\xff', b'\t' * 1100):
                    with db:
                        db.execute('UPDATE sched_task SET customText=CAST(? AS TEXT) WHERE id=?', (text, task))
                    for url in (detail, f'/admin/sched/export?id={task}'):
                        code, headers, body = smoke.request(port, 'GET', url, cookie=cookie)
                        assert code == 500 and 'Content-Disposition' not in headers and not json.loads(body)['result']
                # A stored NUL must not silently shorten either the detail or the exported configuration.
                with db:
                    db.execute('UPDATE sched_task SET customText=?,onceAt=? WHERE id=?', ('a\0b', 2**54 + 7, task))
                code, _, body = smoke.request(port, 'GET', detail, cookie=cookie)
                config = json.loads(body)['data']
                assert code == 200 and config['customText'] == 'a\0b' and config['onceAt'] == 2**54 + 7
                tasks = '/admin/sched/tasks?search=restart'
                for message in ('x' * 2048, '\t' * 900, '完成\0tail'):
                    with db:
                        db.execute('UPDATE sched_task SET lastMessage=?,lastRunAt=onceAt,lastFinishAt=-1 WHERE id=?',
                                   (message, task))
                    code, _, raw = smoke.request(port, 'GET', tasks, cookie=cookie)
                    if len(message) > 100:
                        assert code == 500 and 'data' not in json.loads(raw)
                    else:
                        row, = json.loads(raw)['data']
                        assert code == 200 and row['lastMessage'] == message and row['lastRunAt'] == config['onceAt']
                        assert row['lastRunText'] == row['onceAtText'] == config['onceAtText']
                        assert row['lastFinishText'] == '' and 'startAtText' not in row
                        assert row['managed'] is False and row['isRunning'] is False
                selected = '/admin/sched/export_selected'
                code, headers, body = smoke.request(port, 'POST', selected, {'ids': [task, task]}, cookie)
                assert code == 200 and 'sched_tasks.json' in headers['Content-Disposition']
                assert json.loads(body) == [{k: v for k, v in config.items() if k not in ('id', 'enabled', 'onceAtText')}]
                # Replacing the escaped NUL with plain ASCII saves five bytes.
                exact = 2048 - len(body) + 8
                for extra in (0, 1):
                    with db:
                        db.execute('UPDATE sched_task SET customText=? WHERE id=?', ('x' * (exact + extra), task))
                    code, headers, edge = smoke.request(port, 'GET', f'/admin/sched/export?id={task}', cookie=cookie)
                    if extra:
                        assert code == 500 and 'Content-Disposition' not in headers and not json.loads(edge)['result']
                    else:
                        assert code == 200 and len(edge) == 2048 and json.loads(edge)[0]['customText'] == 'x' * exact
                with db:
                    db.execute("UPDATE sched_task SET customText='',onceAt=0 WHERE id=?", (task,))
                code, _, body = smoke.request(port, 'GET', detail, cookie=cookie)
                assert code == 200 and json.loads(body)['data']['codeText'] == 'echo lost'
                # Fail while reading the older row or while escaping it. Never publish a prefix.
                export = '/admin/sched/logs/export'
                with db:
                    db.execute("INSERT INTO sched_run_log(taskId,status) VALUES(0,'success')")
                for text in ('x' * 1100, '\t' * 600):
                    with db:
                        db.execute('UPDATE sched_run_log SET stdoutText=?,stderrText=? WHERE taskId=?', (text, text, task))
                    code, headers, body = smoke.request(port, 'GET', export, cookie=cookie)
                    assert code == 500 and 'Content-Disposition' not in headers and not json.loads(body)['result']
                code, _, body = smoke.request(port, 'GET', export + '?status=success', cookie=cookie)
                assert code == 200 and [row['taskId'] for row in json.loads(body)] == [0]
                print('PASS oversized exports release the cursor and return no partial attachment')
                # Display seconds use floor division, including the microsecond before the Unix epoch.
                with db:
                    db.executemany("INSERT INTO logs(uri,createTime) VALUES('/time-edge',?)",
                                   [(us,) for us in (-1000001, -1000000, -1, 0, 999999, 1000000)])
                code, _, raw = smoke.request(port, 'GET', '/admin/logs?search=/time-edge', cookie=cookie)
                times = [row['createTime'] for row in json.loads(raw)['data']]
                assert code == 200 and len(times) == 6 and times[1] == times[2] and times[3] == times[4]
                assert len(set(times)) == 4
                # Each audit body fits by itself. The second would exceed the page budget.
                with db:
                    db.executemany("INSERT INTO logs(uri,body) VALUES('/large-log',?)", [('x' * 1100,), ('y' * 1100,)])
                logs = '/admin/logs?search=/large-log&limit='
                code, _, body = smoke.request(port, 'GET', logs + '2', cookie=cookie)
                assert code == 500 and not json.loads(body)['result'] and 'data' not in json.loads(body)
                code, _, body = smoke.request(port, 'GET', logs + '1', cookie=cookie)
                page = json.loads(body)
                assert code == 200 and page['count'] == 2 and page['data'][0]['body'] == 'y' * 1100
                # A wildcard page still follows descending id when timestamps tie.
                for number, expected in ((2, ['x' * 1100]), (3, [])):
                    code, _, raw = smoke.request(port, 'GET', f'/admin/logs?search=%25LARGE%25&limit=1&page={number}', cookie=cookie)
                    rows = json.loads(raw)
                    assert code == 200 and rows['count'] == 2 and [r['body'] for r in rows['data']] == expected
                # Include the envelope and allow an exact fit at the transport limit.
                for extra in (0, 1):
                    with db:
                        db.execute("UPDATE logs SET body=? WHERE uri='/large-log'", ('y' * (1100 + 2048 - len(body) + extra),))
                    code, _, edge = smoke.request(port, 'GET', logs + '1', cookie=cookie)
                    if extra:
                        assert code == 500 and not json.loads(edge)['result']
                    else:
                        assert code == 200 and len(edge) == 2048
                # JSON escaping alone can push a short raw page past the output limit.
                with db:
                    db.execute("UPDATE logs SET body=? WHERE uri='/large-log'", ('\t' * 600,))
                code, _, body = smoke.request(port, 'GET', logs + '2', cookie=cookie)
                assert code == 500 and not json.loads(body)['result']
                code, _, body = smoke.request(port, 'GET', logs + '1', cookie=cookie)
                assert code == 200 and json.loads(body)['data'][0]['body'] == '\t' * 600
                # The raw pair fits, but each 800-byte binary field needs 1068 bytes in Base64.
                with db:
                    db.execute("UPDATE logs SET body=? WHERE uri='/large-log'", (b'\xff' * 800,))
                    db.execute("UPDATE sched_run_log SET stdoutText=?,stderrText='' WHERE taskId=?",
                               (b'\xff' * 800, task))
                    db.execute("UPDATE sched_run_log SET message=?", (b'\xff' * 800,))
                for url in (logs + '2', export, '/admin/sched/logs', '/admin/sched/dashboard'):
                    code, headers, body = smoke.request(port, 'GET', url, cookie=cookie)
                    assert code == 500 and 'Content-Disposition' not in headers and not json.loads(body)['result']
                # Parameter and body share the same encoded size budget even on a single row.
                for param in (b'\x80' * 800, b'\x80'):
                    with db:
                        db.execute("UPDATE logs SET param=? WHERE uri='/large-log'", (param,))
                    code, _, body = smoke.request(port, 'GET', logs + '1', cookie=cookie)
                    if len(param) > 1:
                        assert code == 500 and 'data' not in json.loads(body)
                    else:
                        audit, = json.loads(body)['data']
                        assert code == 200 and audit['param'] == 'gA==' and len(audit['body']) == 1068
                code, _, body = smoke.request(port, 'GET', export + '?status=success', cookie=cookie)
                binary, = json.loads(body)
                assert code == 200 and binary['messageEncoding'] == 'base64' and len(binary['message']) == 1068
                code, _, raw = smoke.request(port, 'GET', '/admin/sched/logs?status=success', cookie=cookie)
                run, = json.loads(raw)['data']
                assert code == 200 and run['message'] == binary['message'] and run['messageEncoding'] == 'base64'
                assert run['startTimeText'] == run['finishTimeText'] == ''
                with db:
                    db.execute('UPDATE sched_run_log SET stdoutText=?,stderrText=?,message=? WHERE taskId=0',
                               (b'\xff', b'\x80\x81', '中\0文'))
                code, _, body = smoke.request(port, 'GET', export + '?status=success', cookie=cookie)
                mixed, = json.loads(body)
                assert code == 200 and mixed['stdoutEncoding'] == mixed['stderrEncoding'] == 'base64'
                assert (mixed['stdout'], mixed['stderr'], mixed['message']) == ('/w==', 'gIE=', '中\0文')
                assert 'messageEncoding' not in mixed
                print('PASS oversized audit pages discard partial results and release the cursor')
                for lock in ('writer', 'reader'):
                    check_worker(site, port, cookie, lock)
        finally:
            source.write_bytes(original)
        print('PASS scheduler refuses to run a partial task snapshot')


def check_worker(site, port, cookie, mode):
    def wait_for(predicate):
        deadline = time.monotonic() + 20
        while not predicate():
            assert time.monotonic() < deadline, 'timed out waiting for scheduler or host reload'
            time.sleep(.05)

    # Release an actual worker during a lock conflict or after a host reload.
    hold = site / 'hold'
    started = site / 'started'
    started.unlink(missing_ok=True)
    code = """int TaskProc(TaskInfo* info) {
        xrtFileWriteAtomic("started", (xbytesview){(cbytes)"1",1});
        for (int i=0; i<800 && xrtFileExists("hold"); i++) xrtSleep(50);
        return 0;
    }"""
    task = dict(name='test-' + mode, enabled=True, execType='c', codeText=code, timeoutSec=50,
                workDir=str(site), scheduleType='once', misfirePolicy='run_once', onceAt=time.time_ns()//1000+400000)
    with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
        def state():
            return db.execute("SELECT runningCount, status FROM sched_task t JOIN sched_run_log l "
                              "ON t.id=l.taskId WHERE t.name=?", (task['name'],)).fetchall()

        hold.touch()
        try:
            body = smoke.request(port, 'POST', '/admin/sched/task/save', task, cookie)[2]
            assert json.loads(body)['result'], body
            wait_for(started.exists)
            if mode == 'reload':
                body = smoke.request(port, 'POST', '/admin/tool/reload/host', {}, cookie)[2]
                assert json.loads(body)['result'], body
                wait_for(lambda: smoke.request(port, 'GET', '/admin', cookie=cookie)[0] in (302, 404))
            else:
                db.execute('BEGIN IMMEDIATE' if mode == 'writer' else 'BEGIN')
            assert state() == [(1, 'running')], state()
            if mode != 'reload':
                hold.unlink()
                wait_for(lambda: not list((site / 'data/sched/cache').glob('task_*_runner.json')))
                time.sleep(.35)
        finally:
            db.rollback()
            hold.unlink(missing_ok=True)
        wait_for(lambda: state() != [(1, 'running')])
        assert state() == [(0, 'success')], db.execute(
            "SELECT status,exitCode,message,stderrText FROM sched_run_log WHERE taskName=?", (task['name'],)).fetchall()
        print('PASS scheduler records a single completion across', mode)


def main():
    PORT = spare_port()
    target = smoke.fixture(PORT)
    check_recovery(target, PORT)
    shell = 'cmd' if os.name == 'nt' else 'sh'
    r = smoke.request
    with server(target, PORT):
        ck = login(PORT)

        # 视图页
        for p in ('/admin/view/sched', '/admin/view/sched/edit', '/admin/view/sched/dashboard', '/admin/view/sched/log'):
            assert r(PORT, 'GET', p, cookie=ck)[0] == 200, p

        # ---- CRUD：创建 shell 任务 ----
        s, _, b = r(PORT, 'POST', '/admin/sched/task/save', {
            'name': 'probe-shell', 'execType': 'shell', 'shellType': shell,
            'scheduleType': 'once', 'onceAt': int(time.time() * 1000000) + 3600 * 1000000,
            'timeoutSec': 10, 'codeText': 'echo probe-shell-output\n'}, cookie=ck)
        ret = json.loads(b)
        assert ret['result'], b
        shell_id = ret['id']

        limits = dict(name='probe-limits', execType='shell', shellType=shell, codeText='echo limits',
                      scheduleType='interval', intervalValue=60, overlapPolicy='parallel', enabled=False)
        for field, value in [('parallelLimit', 2**32), ('timeoutSec', 2**32 + 2), ('retryCount', 1 - 2**32),
                             ('retryDelaySec', 2**32 + 5), ('parallelLimit', 1.5), ('parallelLimit', '1')]:
            _, _, b = r(PORT, 'POST', '/admin/sched/task/save', dict(limits, **{field: value}), ck)
            assert not json.loads(b)['result'], (field, value, b)
        _, _, b = r(PORT, 'PUT', '/admin/sched/task/save', dict(limits, id=shell_id, parallelLimit=2**32), ck)
        assert not json.loads(b)['result'], b
        _, _, b = r(PORT, 'POST', '/admin/sched/import', [
            dict(limits, name='bad-limit', parallelLimit=2**32), dict(limits, parallelLimit=2**31 - 1)], ck)
        imported = json.loads(b)
        assert (imported['count'], imported['failed']) == (1, 1), b
        with closing(sqlite3.connect(target / 'data/db/main.db')) as db:
            rows = db.execute("SELECT name,parallelLimit FROM sched_task WHERE name IN ('probe-limits','bad-limit')")
            assert rows.fetchall() == [('probe-limits', 2**31 - 1)]
            task_id = db.execute("SELECT id FROM sched_task WHERE name='probe-limits'").fetchone()[0]
            toggle = f'/admin/sched/task/enable?id={task_id}&enabled='
            batch = '/admin/sched/task/batch_enable'
            def switch(path, body=None):
                result = json.loads(r(PORT, 'POST', path, body, ck)[2])
                assert result['result'], result

            # Idempotent switches must not rewrite a live deadline or a pending retry.
            due = time.time_ns() // 1000 + 3600 * 1000000
            db.execute('UPDATE sched_task SET enabled=1,nextRunAt=?,updateTime=1 WHERE id=?', (due, task_id))
            db.commit()
            switch(batch, {'ids': [task_id, task_id], 'enabled': 1})
            switch(toggle + '1')
            assert db.execute('SELECT nextRunAt,updateTime FROM sched_task WHERE id=?', (task_id,)).fetchone() == (due, 1)
            db.execute('UPDATE sched_task SET retryState=1 WHERE id=?', (task_id,))
            db.commit()
            switch(toggle + '1')
            assert db.execute('SELECT nextRunAt,retryState FROM sched_task WHERE id=?', (task_id,)).fetchone() == (due, 1)
            switch(toggle + '0')
            db.execute('UPDATE sched_task SET updateTime=1 WHERE id=?', (task_id,))
            db.commit()
            switch(batch, {'ids': [task_id], 'op': 'disable'})
            assert db.execute('SELECT updateTime,nextRunAt,retryState FROM sched_task WHERE id=?', (task_id,)).fetchone() == (1, 0, 0)
            print('PASS repeated scheduler toggles preserve deadlines and retry state without rewriting tasks')

        # 校验失败分支（缺代码）
        s, _, b = r(PORT, 'POST', '/admin/sched/task/save', {
            'name': 'bad', 'execType': 'shell', 'scheduleType': 'once',
            'onceAt': 1, 'codeText': ''}, cookie=ck)
        assert not json.loads(b)['result'], b

        # 详情 / 预览
        s, _, b = r(PORT, 'GET', '/admin/sched/task?id=%d' % shell_id, cookie=ck)
        assert json.loads(b)['result'] and json.loads(b)['data']['name'] == 'probe-shell', b
        s, _, b = r(PORT, 'POST', '/admin/sched/preview', {
            'scheduleType': 'cron', 'cronExpr': '0 */5 * * * *',
            'execType': 'shell', 'codeText': 'x', 'name': 'p'}, cookie=ck)
        preview = json.loads(b)
        assert preview['result'] and len(preview['data']) == 5, b
        # A partial number, unknown weekday or empty list item must not select a different run time.
        for expr in ('oops 0 9 * * *', '0 30m 9 * * *', '0 */5/2 * * * *', '0 0 9 * * MON',
                     '0 0 9 * * ?', '0 0 9 * * 1,,5', '0 0 9 * * 1-3-5', '0 0 9 * * 1,',
                     '0 0 9 * * * next', '0 0 9 * * * 2030-2040z', '0 0 9 * * * */3x'):
            for path in ('preview', 'task/save'):
                _, _, b = r(PORT, 'POST', '/admin/sched/' + path,
                            dict(limits, scheduleType='cron', cronExpr=expr), ck)
                assert not json.loads(b)['result'], (expr, b)
        for years in ('2000-2099/4', '2001'):
            _, _, b = r(PORT, 'POST', '/admin/sched/preview',
                        dict(scheduleType='cron', cronExpr='0 0 12 29 2 * ' + years), ck)
            result = json.loads(b)
            assert result['result'] and len(result['data']) == (0 if years == '2001' else 5), b
            assert all(row['text'][5:10] == '02-29' for row in result['data']), b
        # A stepped star still restricts dates. Sunday is zero in cron and six in localtime.
        for days, weekdays in [('*/3', '*'), ('*', '*/2'), ('*/3', '*/2')]:
            s, _, b = r(PORT, 'POST', '/admin/sched/preview', {
                'scheduleType': 'cron', 'cronExpr': f'0 0 12 {days} * {weekdays}'}, cookie=ck)
            dates = [time.localtime(row['at'] // 1000000) for row in json.loads(b)['data']]
            assert len(dates) == 5, b
            assert days == '*' or all(d.tm_mday % 3 == 1 for d in dates), b
            assert weekdays == '*' or all(d.tm_wday in (6, 1, 3, 5) for d in dates), b
        # Keep Sunday as the last day when stepping from Friday.
        for days, allowed in [('5-7', {4, 5, 6}), ('5-7/2', {4, 6}), ('7-7', {6}), ('7-1', {6, 0}), ('0-7', None)]:
            s, _, b = r(PORT, 'POST', '/admin/sched/preview', {
                'scheduleType': 'cron', 'cronExpr': f'0 0 12 * * {days}'}, cookie=ck)
            dates = [time.localtime(row['at'] // 1000000).tm_wday for row in json.loads(b)['data']]
            assert len(dates) == 5 and (set(dates) == allowed if allowed else len(set(dates)) == 5), b
        # 预览间隔
        s, _, b = r(PORT, 'POST', '/admin/sched/preview', {
            'scheduleType': 'interval', 'intervalValue': 30, 'intervalUnit': 'second',
            'execType': 'shell', 'codeText': 'x', 'name': 'p'}, cookie=ck)
        preview = json.loads(b)
        ats = [x['at'] for x in preview['data']]
        assert all(abs(ats[i+1] - ats[i] - 30000000) <= 2 for i in range(4)), ats

        # 更新
        s, _, b = r(PORT, 'PUT', '/admin/sched/task/save', {
            'id': shell_id, 'name': 'probe-shell-2', 'execType': 'shell', 'shellType': shell,
            'scheduleType': 'once', 'onceAt': int(time.time() * 1000000) + 7200 * 1000000,
            'timeoutSec': 10, 'codeText': 'echo updated\n'}, cookie=ck)
        assert json.loads(b)['result'], b
        s, _, b = r(PORT, 'GET', '/admin/sched/tasks?page=1&limit=10&search=probe-shell-2', cookie=ck)
        assert json.loads(b)['count'] == 1, b

        def run_task(task_id, status='success', exit_code=0):
            _, _, body = r(PORT, 'POST', f'/admin/sched/task/run?id={task_id}', cookie=ck)
            assert json.loads(body)['result'], body
            for _ in range(60):
                time.sleep(.25)
                _, _, body = r(PORT, 'GET', f'/admin/sched/logs/export?taskId={task_id}', cookie=ck)
                rows = json.loads(body)
                if rows and rows[0]['status'] != 'running':
                    row = rows[0]
                    assert row['triggerSource'] == 'manual'
                    assert (row['status'], row['exitCode']) == (status, exit_code), (
                        row['status'], row['exitCode'], row['durationMs'], row['message'], row['stderr'][-200:])
                    return row
            raise AssertionError(f'Task {task_id} did not finish')

        assert 'updated' in run_task(shell_id)['stdout']
        _, _, b = r(PORT, 'POST', '/admin/sched/task/save', {
            'name': 'probe-exit', 'execType': 'shell', 'shellType': shell, 'scheduleType': 'once',
            'onceAt': time.time_ns() // 1000 + 3600000000, 'timeoutSec': 10,
            'codeText': 'exit /b 17' if os.name == 'nt' else 'exit 17'}, cookie=ck)
        run_task(json.loads(b)['id'], 'failed', 17)
        if os.name == 'posix' and shutil.which('bash'):
            _, _, b = r(PORT, 'POST', '/admin/sched/task/save', {
                'name': 'probe-bash', 'execType': 'shell', 'shellType': 'bash', 'scheduleType': 'once',
                'onceAt': time.time_ns() // 1000 + 3600000000, 'timeoutSec': 10,
                'codeText': '[[ -n "$BASH_VERSION" ]] && echo bash-ok'}, cookie=ck)
            assert 'bash-ok' in run_task(json.loads(b)['id'])['stdout']

        # ---- C 任务真跑（生成 runner → 独立 XS 子进程） ----
        cached = target / 'data/sched/cache/value_util.h'
        stale = b'#error obsolete cached SDK\n'
        cached.write_bytes(stale)
        work = target / 'task workspace'
        work.mkdir()
        (work / 'sched-input').touch()
        s, _, b = r(PORT, 'POST', '/admin/sched/task/save', {
            'name': 'probe-c', 'execType': 'c', 'scheduleType': 'once', 'customText': '{"value":42}',
            'workDir': str(work), 'shellType': 'sh', 'overlapPolicy': 'skip',
            'onceAt': int(time.time() * 1000000) + 3600 * 1000000, 'timeoutSec': 10,
            'codeText': 'int TaskProc(TaskInfo* info) {\n'
                        '    if (ValueInt(info->custom_data, "value") != 42) return 1;\n'
                        '    if (!info->schedule_type || strcmp(info->schedule_type,"once") ||\n'
                        '        !info->exec_type || strcmp(info->exec_type,"c") ||\n'
                        '        !info->shell_type || strcmp(info->shell_type,"sh") ||\n'
                        '        !info->overlap_policy || strcmp(info->overlap_policy,"skip")) return 2;\n'
                        '    if (!info->work_dir || !xrtDirExists(info->work_dir) || !xrtFileExists("sched-input")) return 3;\n'
                        '    if (!xrtDirExists(info->app_path) || !xrtDirExists(info->sched_path) || !xrtDirExists(info->cache_path)) return 4;\n'
                        '    if (!xrtFileExists(info->runner_file) || !xrtFileExists(info->runner_config_file) ||\n'
                        '        !xrtFileExists(info->runner_param_file)) return 5;\n'
                        '    char block[4096]; memset(block, 65, sizeof(block));\n'
                        '    for (int i = 0; i < 32; ++i) {\n'
                        '        block[0]=65; fwrite(block, 1, sizeof(block), stdout);\n'
                        '        block[0]=66; fwrite(block, 1, sizeof(block), stderr);\n'
                        '    }\n'
                        '    snprintf(info->output, SCHED_OUTPUT_CAP, "c-task-%lld", (long long)info->task_id);\n'
                        '    return 0;\n'
                        '}\n'}, cookie=ck)
        ret = json.loads(b)
        assert ret['result'], b
        c_id = ret['id']
        row = run_task(c_id)
        assert row['stdout'].endswith('A' * (128 * 1024) + f'c-task-{c_id}')
        assert row['stderr'] == ('B' + 'A' * 4095) * 32
        print('PASS C task drained both pipes in', row['durationMs'], 'ms')
        assert cached.read_bytes() == stale
        assert not list(cached.parent.glob(f'task_{c_id}_*'))

        # ---- 复制 / 示例 / 批量 ----
        s, _, b = r(PORT, 'POST', '/admin/sched/task/copy?id=%d' % shell_id, cookie=ck)
        assert json.loads(b)['result'], b
        copy_id = json.loads(b)['id']
        s, _, b = r(PORT, 'POST', '/admin/sched/task/example?kind=c', cookie=ck)
        assert json.loads(b)['result'], b
        assert 'hello from C task' in run_task(json.loads(b)['id'])['stdout']
        _, _, b = r(PORT, 'POST', '/admin/sched/task/example?kind=shell', cookie=ck)
        example = json.loads(b)['id']
        assert 'sched example task ran' in run_task(example)['stdout']
        _, _, b = r(PORT, 'GET', f'/admin/sched/task?id={example}', cookie=ck)
        assert json.loads(b)['data']['shellType'] == shell
        s, _, b = r(PORT, 'POST', '/admin/sched/task/batch_enable', {'ids': [shell_id, c_id], 'op': 'enable'}, cookie=ck)
        assert json.loads(b)['result'], b
        s, _, b = r(PORT, 'POST', '/admin/sched/task/batch_delete', {'ids': [copy_id], 'op': 'delete'}, cookie=ck)
        assert json.loads(b)['result'], b

        # Stop before exporting the task so the imported copy cannot start during teardown.
        s, _, b = r(PORT, 'POST', '/admin/sched/task/save', {
            'name': 'probe-auto', 'execType': 'shell', 'shellType': shell,
            'scheduleType': 'interval', 'intervalValue': 3, 'intervalUnit': 'second',
            'timeoutSec': 10, 'codeText': 'echo auto\n'}, cookie=ck)
        auto_id = json.loads(b)['id']
        s, _, b = r(PORT, 'POST', '/admin/sched/task/enable?id=%d&enabled=1' % auto_id, cookie=ck)
        assert json.loads(b)['result'], b
        stopped = False
        for _ in range(40):
            time.sleep(.5)
            _, _, b = r(PORT, 'GET', f'/admin/sched/logs?page=1&limit=10&taskId={auto_id}', cookie=ck)
            runs = json.loads(b)['data']
            if len(runs) >= 2 and not stopped:
                _, _, b = r(PORT, 'POST', f'/admin/sched/task/enable?id={auto_id}&enabled=0', cookie=ck)
                assert json.loads(b)['result'], b
                stopped = True
            elif stopped and not any(x['status'] == 'running' for x in runs):
                break
        assert len(runs) >= 2 and all(x['status'] == 'success' for x in runs), [x['status'] for x in runs]
        assert all(x['triggerSource'] == 'scheduler' for x in runs), runs[0]

        # ---- 仪表盘 / 导出 / 导入 / 日志清空 ----
        s, _, b = r(PORT, 'GET', '/admin/sched/dashboard', cookie=ck)
        dash = json.loads(b)
        assert dash['result'] and dash['data']['total'] >= 3, b
        s, _, b = r(PORT, 'GET', '/admin/sched/export', cookie=ck)
        exported = json.loads(b)
        assert isinstance(exported, list) and any(t['name'] == 'probe-auto' for t in exported), b[:200]
        # 导入（改名后）
        payload = [dict(t) for t in exported if t['name'] == 'probe-auto']
        payload[0]['name'] = 'probe-imported'
        s, _, b = r(PORT, 'POST', '/admin/sched/import', payload, cookie=ck)
        assert json.loads(b)['result'], b
        # 重复导入同名 → skip
        s, _, b = r(PORT, 'POST', '/admin/sched/import', payload, cookie=ck)
        assert '跳过 1' in json.loads(b)['message'], b
        s, _, b = r(PORT, 'POST', '/admin/sched/logs/clear', {}, cookie=ck)
        assert json.loads(b)['result'], b
        s, _, b = r(PORT, 'GET', '/admin/sched/logs?page=1&limit=10', cookie=ck)
        assert json.loads(b)['count'] == 0, b

        check_worker(target, PORT, ck, 'reload')
        print('SCHED PROBE PASS')

if __name__ == '__main__':
    main()
