"""Persisted plugin ownership across XS host generations and settings saves."""
from contextlib import closing
import json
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

    with server(site, port):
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

        submit('/admin/plugin/enable', {'name': xid})
        label = 'release config test'
        submit('/admin/plugin/settings', {'name': xid, 'config': {'welcomeMessage': label}})
        assert json.loads(path.read_bytes())['welcomeMessage'] == label
        assert json.loads(request(port, 'GET', '/api/plugin/hello-sdk/ping')[2])['message'] == label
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
        submit('/admin/tool/reload/host', {})
        deadline = time.monotonic() + 15
        log = site / 'mainline-recovery.log'
        while 'generation finalized' not in log.read_text(encoding='utf-8', errors='replace'):
            assert time.monotonic() < deadline, 'old XS generation did not retire'
            time.sleep(.1)
        enabled, state, new = ownership()
        assert enabled and state == 'running' and new > old, (enabled, state, old, new)
        for table in ('menu', 'auth', 'authGroup'):
            assert sql(f'SELECT count(*) FROM {table} WHERE plugin_xid=? AND isDelete=0', (xid,)) == [(1,)], table
        assert not sql("SELECT 1 FROM plugin_resource WHERE xid=? AND generation=? AND status='active'", (xid, old))
        cookie = login()
        assert request(port, 'GET', '/api/plugin/hello-sdk/admin-echo', cookie=cookie)[0] == 200
        assert json.loads(request(port, 'GET', '/api/plugin/hello-sdk/ping')[2])['message'] == label
    print('PASS catalog path rebinding, settings persistence and live plugin ownership after XS host reload')


if __name__ == '__main__':
    main()
