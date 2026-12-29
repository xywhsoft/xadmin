"""Persisted plugin ownership across XS host generations and settings saves."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import json
import os
from pathlib import Path
import sqlite3
import time

from mainline_recovery_e2e import server, spare_port
from smoke import PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port)
    xid = 'hello-sdk'
    path = site / 'data/options' / 'plugin' / (xid + '.json')
    assert not path.exists()

    # Hold an isolated callback in the disposable plugin until the test releases it.
    hold, entered = site / 'hold', site / 'entered'
    source = site / 'plugin' / xid / 'main.c'
    poll = f"""static void HelloSdk_Poll(int64 now)
{{
    if (!xrtFileExists("{hold.as_posix()}")) return;
    xrtFileWriteAtomic("{entered.as_posix()}", (xbytesview){{(cbytes)"1", 1}});
    for (int i = 0; i < 800 && xrtFileExists("{hold.as_posix()}"); i++) xrtSleep(10);
    xrtFileDelete("{entered.as_posix()}");
}}
"""
    code = source.read_text(encoding='utf-8').replace('static int HelloSdk_OnStart(', poll + 'static int HelloSdk_OnStart(')
    # Only the disposable application has this header, even if XS has a sibling include/ tree.
    (site / 'include/xadmin/site_only.h').write_text('/* per-site header */\n', encoding='utf-8')
    code = '#include "xadmin/site_only.h"\n' + code
    # Use actual SDK tokens on the disposable plugin's unregister route.
    code = code.replace('static XAdminPluginHandle G_Handle;', 'static XAdminPluginHandle G_Handle;\n'
                        'static XAdminAuthToken grant;\nstatic XAdminAuthGroupToken category;\n'
                        'static XAdminMenuToken menuToken;\nstatic XAdminUriAuthToken uriToken;')
    code = code.replace('&iGroupId, NULL)', '&iGroupId, &category)').replace('&iAuthId, NULL)', '&iAuthId, &grant)')
    code = code.replace('if (XAdmin_RegisterMenu(handle, &menu, NULL, NULL)', """
        int narrow = -7;
        XAdminMenuToken rejected = 0;
        if (XAdmin_RegisterMenu(handle, &menu, &narrow, &rejected) != -1 || narrow != -7 || rejected) return -1;
        if (XAdmin_RegisterMenu(handle, &menu, NULL, &menuToken)""")
    code = code.replace('&uriAuth, NULL, NULL)', '&uriAuth, NULL, &uriToken)', 1)
    fallback = '/admin/api/plugin/hello-sdk/fallback'
    code = code.replace('memset(&menu, 0, sizeof(menu));', f"""
        route.path = "{fallback}";
        route.proc = HelloSdk_RequestAdminEcho;
        route.admin_only = route.need_auth = true;
        route.auth_id = 0;
        if (XAdmin_RegisterRoute(handle, &route, NULL) != 0) return -1;
        memset(&menu, 0, sizeof(menu));""")
    code = code.replace('XAdmin_UnregisterRoute(G_TempRouteToken) == 0',
                        'XAdmin_UnregisterAuth(category) != 0 && XAdmin_UnregisterAuth(grant) == 0 && '
                        'XAdmin_UnregisterAuthGroup(category) == 0 && XAdmin_UnregisterMenu(uriToken) != 0 && '
                        'XAdmin_UnregisterMenu(menuToken) == 0 && XAdmin_UnregisterUriAuth(uriToken) == 0')
    source.write_text(code.replace('G_Handle = handle;', 'G_Handle = handle;\n'
                                   '    if (XAdmin_RegisterIsolatedPeriodicTask(handle, 1, HelloSdk_Poll)) return -1;'),
                      encoding='utf-8')

    # Pause a file lookup before it can publish the opened handle, only in this host.
    block, opened = site / 'static-hold', site / 'static-opened'
    host = site / 'modules/plugin_host.h'
    code = host.read_text(encoding='utf-8')
    lock = code.index('xrtMutexLock(G_RequestLock);', code.index('static bool Plugin_TryServeStatic('))
    pause = f"""
        if (xrtFileExists("{block.as_posix()}")) {{
            xrtFileWriteAtomic("{opened.as_posix()}", (xbytesview){{(cbytes)"1", 1}});
            for (int i=0; i<1000 && xrtFileExists("{block.as_posix()}"); ++i) xrtSleep(10);
        }}
"""
    host.write_text(code[:lock] + pause + code[lock:], encoding='utf-8')

    def wait_for(check, message):
        deadline = time.monotonic() + 5
        while not check():
            assert time.monotonic() < deadline, message
            time.sleep(.025)

    def login():
        status, headers, body = request(port, 'POST', '/admin/login',
                                       {'username': USER, 'password': client_hash(USER, PASSWORD)})
        assert status == 200 and json.loads(body)['result']
        return headers['Set-Cookie'].split(';')[0]

    def sql(statement, args=()):
        with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
            return db.execute(statement, args).fetchall()

    def ownership():
        return sql('SELECT enabled,status,active_generation FROM plugin_runtime WHERE xid=?', (xid,))[0]

    # A known but unscanned package still needs its persisted paths rebound.
    legacy = 'legacy-layout-demo'
    sql('INSERT INTO plugin_package(package_id,xid,install_path) VALUES (?,?,?)',
        (legacy, legacy, str(site / 'old-install' / legacy)))
    sql('INSERT INTO plugin_runtime(package_id,xid,data_path,private_db_path,enabled,installed) '
        'VALUES (?,?,?,?,0,1)',
        (legacy, legacy, str(site / 'plugin_data' / legacy), str(site / 'db/plugin' / legacy / 'plugin.db')))

    # Skip one runtime insert without an SQL error. Its package must roll back independently.
    retry = 'catalog-retry'.ljust(63, 'x')
    manifest = site / 'plugin' / xid / 'plugin.json'
    candidate = site / 'plugin' / retry
    candidate.mkdir()
    package = dict(json.loads(manifest.read_bytes()), xid=retry, name=retry, description='前\0后', author=None)
    (candidate / 'plugin.json').write_text(json.dumps(package), encoding='utf-8')
    sql(f"CREATE TRIGGER skip_runtime BEFORE INSERT ON plugin_runtime WHEN NEW.xid='{retry}' "
        "BEGIN SELECT RAISE(IGNORE); END")

    with server(site, port):
        for table in ('plugin_runtime', 'plugin_package'):
            assert not sql(f'SELECT 1 FROM {table} WHERE xid=?', (retry,))
        sql('DROP TRIGGER skip_runtime')
        data_path, private_db, enabled, installed = sql(
            'SELECT data_path,private_db_path,enabled,installed FROM plugin_runtime WHERE xid=?', (legacy,))[0]
        assert Path(data_path) == site / 'data/plugin_data' / legacy
        assert Path(private_db) == site / 'data/db/plugin' / legacy / 'plugin.db'
        assert (enabled, installed) == (0, 1)
        assert Path(sql('SELECT install_path FROM plugin_package WHERE xid=?', (legacy,))[0][0]) == site / 'plugin' / legacy
        cookie = login()

        def submit(uri, data, success=True):
            status, _, raw = request(port, 'POST', uri, data, cookie)
            assert status == 200 and json.loads(raw)['result'] is success, (status, raw)

        def during_lookup(action):
            asset = site / 'plugin' / xid / 'static' / 'switch.css'
            url = f'/plugin-static/{xid}/{asset.name}'
            opened.unlink(missing_ok=True)
            with ThreadPoolExecutor(max_workers=1) as pool:
                block.touch()
                try:
                    response = pool.submit(request, port, 'GET', url, timeout=15)
                    wait_for(opened.exists, 'static handler did not reach lookup barrier')
                    if action == 'reload':
                        asset.write_bytes(b'new generation')
                    submit('/admin/plugin/' + action, {'name': xid})
                    assert not response.done()
                finally:
                    block.unlink()
                return response.result()

        def listing():
            result = json.loads(request(port, 'GET', '/admin/plugin/list', cookie=cookie)[2])
            rows = {row['name']: row for row in result['data']}
            assert result['code'] == 0 and len(rows) == result['count'] and legacy not in rows
            return rows

        original = listing()
        assert retry not in original
        bad = xid + '\0suffix'
        submit('/admin/plugin/settings', {'name': bad, 'config': {'welcomeMessage': 'wrong plugin'}}, False)
        submit('/admin/plugin/enable', {'name': bad}, False)
        submit('/admin/plugin/enable?name=invalid%00suffix', {'name': xid}, False)
        assert not path.exists() and listing()[xid] == original[xid]
        status = 'pending-\0' + 'x' * 36
        sql('UPDATE plugin_runtime SET status=?,active_generation=3000000000 WHERE xid=?', (status, xid))
        assert listing()[xid] == dict(original[xid], status=status, generation=3000000000)
        stale = xid + '\0unscanned'
        sql('UPDATE plugin_runtime SET xid=? WHERE xid=?', (stale, xid))
        missing = listing()
        assert list(missing) == list(original) and missing[xid] == original[xid]
        sql('UPDATE plugin_runtime SET xid=?,status=?,active_generation=0 WHERE xid=?',
            (xid, original[xid]['status'], stale))

        def check_dispatch(name):
            hold.touch()
            try:
                wait_for(entered.exists, 'periodic callback did not start')
                submit('/admin/plugin/disable', {'name': xid}, False)
                submit('/admin/sched/task/save', {'name': name, 'enabled': True, 'scheduleType': 'once',
                       'onceAt': time.time_ns() // 1000 + 250000, 'execType': 'shell',
                       'shellType': 'cmd' if os.name == 'nt' else 'sh', 'codeText': 'echo ok'})
                wait_for(lambda: sql('SELECT status FROM sched_run_log WHERE taskName=?', (name,)) == [('success',)],
                         'isolated callback stalled the scheduler')
                assert entered.exists(), 'callback timed out before the task ran'
            finally:
                hold.unlink()
            wait_for(lambda: not entered.exists(), 'callback did not finish')

        # Failure at any permission registration step must leave no new role grant or permission.
        original_grants = sql('SELECT authList FROM role WHERE id=1')[0][0] + ' \n'
        sql('UPDATE role SET authList=? WHERE id=1', (original_grants,))
        for event in ("INSERT ON authGroup", "INSERT ON auth", "UPDATE OF authList ON role",
                      "INSERT ON plugin_resource WHEN NEW.resource_type='admin_auth'"):
            sql(f"CREATE TRIGGER skip_grant BEFORE {event} BEGIN SELECT RAISE(IGNORE); END")
            submit('/admin/plugin/enable', {'name': xid}, False)
            sql('DROP TRIGGER skip_grant')
            assert sql('SELECT authList FROM role WHERE id=1') == [(original_grants,)], event
            assert not sql('SELECT id FROM auth WHERE plugin_xid=?', (xid,)), event
            assert not sql("SELECT 1 FROM plugin_resource WHERE xid=? AND status='active'", (xid,)), event

        sql("INSERT INTO menu(id,title,isDelete) VALUES(4294967296,'large',1)")
        for event in ("INSERT ON uris WHEN NEW.uri='/api/plugin/hello-sdk/ping'",
                      "INSERT ON plugin_resource WHEN NEW.resource_type='member_uri_auth'",
                      "INSERT ON plugin_resource WHEN NEW.resource_ref='/api/plugin/hello-sdk/dyn/{name}'",
                      f"INSERT ON uris WHEN NEW.uri='{fallback}'",
                      f"INSERT ON plugin_resource WHEN NEW.resource_type='route' AND NEW.resource_ref='{fallback}'",
                      "INSERT ON menu", "INSERT ON plugin_resource WHEN NEW.resource_type='menu'"):
            sql(f"CREATE TRIGGER skip_resource BEFORE {event} BEGIN SELECT RAISE(IGNORE); END")
            submit('/admin/plugin/enable', {'name': xid}, False)
            sql('DROP TRIGGER skip_resource')
            assert not sql('SELECT id FROM menu WHERE plugin_xid=?', (xid,)), event
            assert not sql("SELECT id FROM uris WHERE plugin_xid=? AND isPersistent=1", (xid,)), event
            assert request(port, 'GET', '/api/plugin/hello-sdk/dyn/item')[0] == 404
            assert request(port, 'GET', fallback, cookie=cookie)[0] == 404
            if fallback in event:
                assert not sql('SELECT 1 FROM uris WHERE uri=?', (fallback,)), event
            assert not sql("SELECT 1 FROM plugin_resource WHERE xid=? AND status='active'", (xid,)), event
            assert request(port, 'GET', '/api/plugin/hello-sdk/ping')[0] == 404

        submit('/admin/plugin/enable', {'name': xid})
        menu = "SELECT id FROM menu WHERE plugin_xid=? AND isDelete=0"
        assert sql(menu, (xid,)) == [(2**32 + 1,)]
        assert sql("SELECT resource_ref FROM plugin_resource WHERE xid=? AND resource_type='menu' AND status='active'",
                   (xid,)) == [(str(2**32 + 1),)]
        # Drop the old miss after reload, and later drop an open file after disable.
        assert during_lookup('reload')[::2] == (200, b'new generation')
        assert request(port, 'GET', fallback, cookie=cookie)[0] == 200
        assert sql('SELECT authID FROM uris WHERE uri=?', (fallback,)) == [(1,)]
        sql('UPDATE uris SET authID=76543, isPersistent=1 WHERE uri=?', (fallback,))
        permission = sql('SELECT id FROM auth WHERE plugin_xid=?', (xid,))[0][0]
        expected = json.loads(original_grants) + [permission]
        assert json.loads(sql('SELECT authList FROM role WHERE id=1')[0][0]) == expected
        check_dispatch('runtime-registration')
        label = 'release config test'
        submit('/admin/plugin/settings', {'name': xid, 'config': {'welcomeMessage': label}})
        assert json.loads(path.read_bytes())['welcomeMessage'] == label
        assert json.loads(request(port, 'GET', '/api/plugin/hello-sdk/ping')[2])['message'] == label
        # A rejected stop must keep this generation usable and leave the whole ledger intact.
        def resources():
            return (ownership(), sql("SELECT id,state FROM plugin_generation WHERE xid=? ORDER BY id", (xid,)),
                    sql("SELECT id,status FROM plugin_resource WHERE xid=? ORDER BY id", (xid,)),
                    sql("SELECT isDelete FROM menu WHERE plugin_xid=?", (xid,)),
                    sql("SELECT uri FROM uris WHERE plugin_xid=? ORDER BY uri", (xid,)))

        running = resources()
        for event in ("plugin_runtime WHEN NEW.enabled=0", "plugin_generation WHEN NEW.state='stopped'",
                      "menu WHEN NEW.isDelete=1", "plugin_resource WHEN OLD.resource_type='route'"):
            sql(f"CREATE TRIGGER reject_stop BEFORE UPDATE ON {event} BEGIN SELECT RAISE(IGNORE); END")
            submit('/admin/plugin/disable', {'name': xid}, False)
            if event.startswith('plugin_resource'):
                submit('/admin/plugin/reload', {'name': xid}, False)
            sql('DROP TRIGGER reject_stop')
            assert resources() == running, event
            assert request(port, 'GET', '/api/plugin/hello-sdk/admin-echo', cookie=cookie)[0] == 200

        # A directory at the destination causes a normal atomic-write failure.
        saved_path = path.with_suffix('.test-backup')
        path.rename(saved_path)
        path.mkdir()
        try:
            submit('/admin/plugin/settings', {'name': xid, 'config': {'welcomeMessage': 'not persisted'}}, False)
            assert json.loads(request(port, 'GET', '/api/plugin/hello-sdk/ping')[2])['message'] == label
        finally:
            path.rmdir()
            saved_path.rename(path)

        enabled, state, old = ownership()
        assert enabled and state == 'running' and old > 0
        title = "Editor's demo"
        manifest.write_text(json.dumps(dict(json.loads(manifest.read_bytes()), title=title)), encoding='utf-8')
        submit('/admin/tool/reload/host', {})
        deadline = time.monotonic() + 15
        log = site / 'mainline-recovery.log'
        while 'generation finalized' not in log.read_text(encoding='utf-8', errors='replace'):
            assert time.monotonic() < deadline, 'old XS generation did not retire'
            time.sleep(.1)
        enabled, state, new = ownership()
        assert enabled and state == 'running' and new > old, (enabled, state, old, new)
        assert sql(menu, (xid,)) == [(2**32 + 1,)]
        for table in ('menu', 'auth', 'authGroup'):
            assert sql(f'SELECT count(*) FROM {table} WHERE plugin_xid=? AND isDelete=0', (xid,)) == [(1,)], table
        assert not sql("SELECT 1 FROM plugin_resource WHERE xid=? AND generation=? AND status='active'", (xid, old))
        cookie = login()
        assert request(port, 'GET', fallback, cookie=cookie)[0] == 403
        refreshed = listing()
        assert refreshed[retry]['status'] == 'discovered'
        assert refreshed[retry]['desc'] == package['description'] and refreshed[retry]['author'] == ''
        for endpoint in ('get', 'settings'):
            for suffix in ('', 'extra', '%61'):
                name = retry if suffix == 'extra' else retry.replace('x', '%78')
                url = '/admin/plugin/' + endpoint + '?name=' + name + suffix
                status, _, raw = request(port, 'GET', url, cookie=cookie)
                assert status == 200 and json.loads(raw)['result'] is (not suffix)
                if endpoint == 'get' and not suffix:
                    assert json.loads(raw)['data']['desc'] == package['description']
        assert sql('SELECT manifest_json FROM plugin_package WHERE xid=?', (xid,)) == [(manifest.read_text(encoding='utf-8'),)]
        row = refreshed[xid]
        assert row['title'] == title
        assert row['loaded'] and row['enabled'] and row['generation'] == new
        assert json.loads(sql('SELECT authList FROM role WHERE id=1')[0][0]) == expected
        check_dispatch('startup-registration')

        # Failure on the second write must not reserve a registry slot or block retry.
        generate = '/api/plugin/hello-sdk/generate'
        sql("CREATE TRIGGER reject_generated AFTER INSERT ON plugin_runtime WHEN NEW.xid='hello-gen' "
            "BEGIN SELECT RAISE(FAIL, 'runtime unavailable'); END")
        submit(generate, {}, False)
        assert 'hello-gen' not in listing()
        for table in ('plugin_package', 'plugin_runtime'):
            assert not sql(f"SELECT 1 FROM {table} WHERE xid='hello-gen'")
        sql('DROP TRIGGER reject_generated')
        submit(generate, {})
        assert listing()['hello-gen']['loaded']
        assert request(port, 'GET', '/api/plugin/hello-gen/ping')[2] == b'gen-ok'
        kind, payload = sql("SELECT source_type,manifest_json FROM plugin_package WHERE xid='hello-gen'")[0]
        assert kind == 'generated' and json.loads(payload)['xid'] == 'hello-gen'

        assert request(port, 'GET', '/api/plugin/hello-sdk/admin-echo', cookie=cookie)[0] == 200
        assert json.loads(request(port, 'GET', '/api/plugin/hello-sdk/ping')[2])['message'] == label

        # Colliding member IDs must survive admin unregister, including a failed ledger write and retry.
        for table, other in (('auth', 'memberAuth'), ('authGroup', 'memberAuthGroup')):
            sql(f"INSERT INTO {other}(id,name,isDelete) SELECT id,'unrelated',0 FROM {table} WHERE plugin_xid=?", (xid,))

        def unregister():
            return json.loads(request(port, 'GET', '/api/plugin/hello-sdk/unregister')[2])['result']

        sql("CREATE TRIGGER skip_remove BEFORE UPDATE ON plugin_resource WHEN OLD.resource_type='admin_auth' "
            "BEGIN SELECT RAISE(IGNORE); END")
        assert not unregister()
        assert sql('SELECT isDelete FROM auth WHERE id=?', (permission,)) == [(0,)]
        sql('DROP TRIGGER skip_remove')
        assert unregister() and not unregister()
        for table, other in (('auth', 'memberAuth'), ('authGroup', 'memberAuthGroup')):
            assert sql(f'SELECT isDelete FROM {table} WHERE plugin_xid=?', (xid,)) == [(1,)]
            assert sql(f"SELECT isDelete FROM {other} WHERE name='unrelated'") == [(0,)]
        assert sql("SELECT isDelete FROM menu WHERE plugin_xid=?", (xid,)) == [(1,)]
        assert set(sql("SELECT uri FROM uris WHERE plugin_xid=?", (xid,))) == {
            ('/api/plugin/hello-sdk/admin-echo',), (fallback,)}
        assert not sql("SELECT 1 FROM plugin_resource WHERE xid=? AND resource_type IN "
                       "('admin_auth','admin_auth_group','menu','member_uri_auth') AND status='active'", (xid,))
        assert during_lookup('disable')[0] == 404
        assert ownership() == (0, 'disabled', 0)
        assert not sql("SELECT 1 FROM plugin_resource WHERE xid=? AND status='active'", (xid,))
        assert request(port, 'GET', '/api/plugin/hello-sdk/ping')[0] == 404

        if os.name == 'nt':
            # The Windows release ships the Linux-only plugin's explanatory page.
            page = '/admin/view/plugin/firewall'
            submit('/admin/plugin/enable', {'name': 'firewall'})
            assert b'only available on Linux' in request(port, 'GET', page, cookie=cookie)[2]
            submit('/admin/plugin/reload', {'name': 'firewall'})
            for api in ('list', 'add', 'delete', 'toggle', 'save'):
                path = '/admin/api/plugin/firewall/' + api
                status, _, body = request(port, 'GET' if api == 'list' else 'POST', path, None if api == 'list' else {}, cookie)
                assert status == 200 and not json.loads(body)['result'] and b'only available on Linux' in body
            submit('/admin/plugin/disable', {'name': 'firewall'})
            assert request(port, 'GET', page, cookie=cookie)[0] == 404
            print('PASS Windows firewall plugin lifecycle and platform responses')
    print('PASS periodic dispatch, registration and stop rollback, settings persistence and ownership after host reload')


if __name__ == '__main__':
    main()
