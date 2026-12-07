"""Bounded native-device persistence checks with isolated SQLite and xs."""
import argparse
import json
import os
from pathlib import Path
import socket
import sqlite3
import subprocess
import time
from smoke import ROOT, PASSWORD, fixture, request


def run(executable):
    with socket.socket() as socket_:
        socket_.bind(('127.0.0.1', 0))
        port = socket_.getsockname()[1]
    target = fixture(port, register_interval=0)
    config = json.loads((target / 'xs.json').read_text())
    config['services'][0]['host_default']['devfile'] = 'main.c'
    (target / 'xs.json').write_text(json.dumps(config))
    (target / 'data/db/identity.json').write_text(json.dumps({'public_origin': f'http://127.0.0.1:{port}'}))
    database = target / 'data/db/main.db'

    def call(method, path, body=None, status=200, access=None):
        headers = {'Authorization': 'Bearer ' + access} if access else {}
        actual, _, raw = request(port, method, path, body, None, headers)
        assert actual == status, (path, actual, status)
        value = json.loads(raw)
        return value.get('data')

    def sql(statement, parameters=()):
        with sqlite3.connect(database) as connection:
            return connection.execute(statement, parameters).fetchall()

    with (target / 'persistent-session.log').open('ab') as output:
        process = subprocess.Popen([str(executable.resolve()), str(target / 'xs.json')], cwd=ROOT,
            stdout=output, stderr=subprocess.STDOUT,
            creationflags=subprocess.CREATE_NO_WINDOW if os.name == 'nt' else 0)
        try:
            for _ in range(100):
                if process.poll() is not None:
                    raise RuntimeError('isolated identity host exited')
                try:
                    if request(port, 'GET', '/api/v1/auth/providers')[0] == 200:
                        break
                except OSError:
                    pass
                time.sleep(.1)
            else:
                raise RuntimeError('isolated identity host did not start')
            call('POST', '/api/v1/register', {'username': 'device_persistence', 'password': PASSWORD}, status=201)

            def login(persistent=True):
                return call('POST', '/api/v1/login', {
                    'identifier': 'device_persistence', 'password': PASSWORD, 'persistent': persistent})

            tokens = login()
            refresh = tokens['refresh_token']
            session = call('GET', '/api/v1/session', access=tokens['access_token'])
            sid = session['session_id']
            now = int(time.time())
            # Return after a week or 29 days without renewal. The same device
            # credential remains valid and restores a full 30-day idle window.
            for days in (7, 29):
                sql('UPDATE member_session SET created_at=?,last_used=?,expires_at=? WHERE sid=?',
                    (now - days * 86400, now - days * 86400, now + (30-days) * 86400, sid))
                renewed = call('POST', '/api/v1/token/refresh', {'refresh_token': refresh, 'persistent': True})
                assert renewed['refresh_token'] == refresh and renewed['expires_in'] == 900
                expiry, last_used, revoked = sql('SELECT expires_at,last_used,revoked_at FROM member_session WHERE sid=?', (sid,))[0]
                assert expiry >= now + 30 * 86400 - 2 and last_used >= now and revoked == 0
            # Discard a successful response and retry the identical credential.
            call('POST', '/api/v1/token/refresh', {'refresh_token': refresh, 'persistent': True})
            renewed = call('POST', '/api/v1/token/refresh', {'refresh_token': refresh, 'persistent': True})
            assert renewed['refresh_token'] == refresh
            assert sql('SELECT used_at FROM member_refresh WHERE sid=?', (sid,)) == [(0,)]
            assert sql('SELECT count(*) FROM member_refresh WHERE hash=?', (refresh,)) == [(0,)]
            call('POST', '/api/v1/token/refresh', {'refresh_token': refresh, 'persistent': 'true'}, status=400)
            sql('UPDATE member_session SET expires_at=? WHERE sid=?', (now-1, sid))
            call('POST', '/api/v1/token/refresh', {'refresh_token': refresh, 'persistent': True}, status=401)
            tokens = login()
            call('POST', '/api/v1/logout', {}, access=tokens['access_token'])
            call('POST', '/api/v1/token/refresh', {'refresh_token': tokens['refresh_token'], 'persistent': True}, status=401)
            # Ordinary sessions cannot change mode at refresh and still rotate.
            tokens = login(False)
            call('POST', '/api/v1/token/refresh', {'refresh_token': tokens['refresh_token'], 'persistent': True}, status=400)
            rotated = call('POST', '/api/v1/token/refresh', {'refresh_token': tokens['refresh_token']})
            assert rotated['refresh_token'] != tokens['refresh_token']
            call('POST', '/api/v1/token/refresh', {'refresh_token': tokens['refresh_token']}, status=401)
            call('POST', '/api/v1/token/refresh', {'refresh_token': rotated['refresh_token']}, status=401)
            print('PASS 7/29-day idle return, 30-day sliding renewal, lost-reply retry, expiry/revocation and legacy rotation')
        finally:
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=15)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, default=ROOT / ('xs.exe' if os.name == 'nt' else 'xs'))
    run(parser.parse_args().exe)
