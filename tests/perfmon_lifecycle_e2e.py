"""Perfmon lifecycle against a fresh loopback site (no deployed DB or options)."""
import argparse
from concurrent.futures import ThreadPoolExecutor, TimeoutError
from contextlib import closing
import json
import os
from pathlib import Path
import shutil
import socket
import sqlite3
import subprocess
import tempfile
import time

from smoke import DEFAULT_EXECUTABLE, ROOT, client_hash, request


def make_site(site, executable, port):
    for name in ('src', 'modules', 'include', 'route_http', 'plugin_sdk', 'data/install',
                 'page', 'template', 'content'):
        shutil.copytree(ROOT / name, site / name)
    for name in ('main.c', 'route.h'):
        shutil.copy2(ROOT / name, site / name)
    for name in ('options', 'forms'):
        shutil.copytree(site / 'data/install' / name, site / 'data' / name)
    for name in ('wwwroot/layui', 'includes', 'librarys', 'data/options/plugin', 'logs', 'temp'):
        (site / name).mkdir(parents=True)
    # A wizard-whitelisted asset identifies this process before any POST.
    (site / 'wwwroot/layui/layui.js').write_bytes(site.name.encode('ascii'))
    shutil.copytree(ROOT / 'plugin/perfmon', site / 'plugin/perfmon')
    # Run the normal retention pass on sample two in this disposable copy.
    collector = site / 'plugin/perfmon/main.c'
    collector.write_bytes(collector.read_bytes().replace(b'iCleanupCounter >= 600', b'iCleanupCounter >= 2'))
    if os.name == 'nt':
        # Check the embedded compiler's declarations against Win64 iphlpapi.h.
        with collector.open('ab') as source:
            source.write(b"""
#include <stddef.h>
_Static_assert(sizeof(MIB_IFROW) == 860 && offsetof(MIB_IFROW, dwOutOctets) == 576, "MIB_IFROW");
_Static_assert(sizeof(void*) != 8 || (offsetof(IP_ADAPTER_INFO_, AddressLength) == 404 &&
               offsetof(IP_ADAPTER_INFO_, Address) == 408 &&
               offsetof(IP_ADAPTER_INFO_, IpAddressList.IpAddress) == 448), "IP_ADAPTER_INFO");
""")
    binary = site / executable.name
    shutil.copy2(executable, binary)
    config = {'services': [{'enabled': True, 'class': 'http', 'name': 'perfmon-test',
                            'ip': '127.0.0.1', 'port': port, 'host_default': {
                                'enabled': True, 'name': 'perfmon-test', 'path': 'wwwroot',
                                'devlang': 'c', 'devfile': 'main.c',
                                'dev_inc': 'includes', 'dev_lib': 'librarys'}}]}
    (site / 'xs.json').write_text(json.dumps(config), encoding='utf-8')
    return binary


def until(check, timeout=5):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = check()
        if value:
            return value
        time.sleep(.05)
    raise AssertionError(f'timed out waiting for {check.__name__}')


def exercise(site, port, process):
    def ready():
        assert process.poll() is None, process.returncode
        try:
            status, _, raw = request(port, 'GET', '/layui/layui.js')
            return status == 200 and raw == site.name.encode('ascii')
        except OSError:
            return False

    until(ready, 15)
    login = {'username': 'perfmon_fixture', 'password': client_hash('perfmon_fixture', 'Synthetic-only')}
    status, _, raw = request(port, 'POST', '/', login)
    assert status == 200 and json.loads(raw)['result'], (status, raw)
    status, headers, raw = request(port, 'POST', '/admin/login', login)
    assert status == 200 and json.loads(raw)['result'], (status, raw)
    cookie = headers['Set-Cookie'].split(';')[0]
    private_db = site / 'data/db/plugin/perfmon/plugin.db'
    current_path = '/admin/api/plugin/perfmon/current'

    def post(action, expected=True, **fields):
        status, _, raw = request(port, 'POST', f'/admin/plugin/{action}', {'name': 'perfmon', **fields}, cookie)
        assert status == 200 and json.loads(raw)['result'] is expected, (action, status, raw)

    def interval(seconds):
        post('settings', config={'collectInterval': seconds, 'historyRetentionDays': 30})

    def sample():
        status, _, raw = request(port, 'GET', current_path, cookie=cookie)
        assert status == 200, (status, raw)
        return json.loads(raw)['data']['timestamp']

    def rows():
        with closing(sqlite3.connect(private_db.as_uri() + '?mode=ro', uri=True, timeout=1)) as db:
            return db.execute('SELECT count(*) FROM performance').fetchone()[0]

    def installed():
        with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
            return db.execute("SELECT installed FROM plugin_runtime WHERE xid='perfmon'").fetchone()[0]

    # Schema failure enters OnStop/OnUnload without a worker; the next enable
    # must still initialize and start normally.
    private_db.mkdir(parents=True)
    post('enable', False)
    assert request(port, 'GET', current_path, cookie=cookie)[0] == 404
    assert installed() == 0
    private_db.rmdir()
    # SQLite can report success while a trigger skips the host's install marker.
    with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
        db.execute("""CREATE TRIGGER skip_install BEFORE UPDATE OF installed ON plugin_runtime
                      WHEN NEW.xid='perfmon' AND NEW.installed=1 BEGIN SELECT RAISE(IGNORE); END""")
        post('enable', False)
        assert installed() == 0 and request(port, 'GET', current_path, cookie=cookie)[0] == 404
        db.execute('DROP TRIGGER skip_install')
    interval(60)
    post('enable')
    assert installed() == 1
    until(rows)
    assert sample() > 0
    status, _, raw = request(port, 'GET', '/admin/api/plugin/perfmon/disk', cookie=cookie)
    disks = json.loads(raw)
    assert status == 200 and disks['result'] and isinstance(disks['data'], list)
    if os.name == 'nt':
        assert any(d['mount'] == site.drive for d in disks['data'])
    for disk in disks['data']:
        assert disk['mount'] and 0 <= disk['used'] <= disk['total'] and disk['available'] >= 0

    history = '/admin/api/plugin/perfmon/history'
    now = time.time_ns() // 1000
    stamps = [now - minutes * 60_000_000 for minutes in (30, 120, 720, 2880, 29*1440, 31*1440)]
    with closing(sqlite3.connect(private_db)) as db, db:
        db.executemany('INSERT INTO performance(cpu,memory,memory_total,memory_used,network_tx,network_rx,'
                       'disk_read,disk_write,timestamp) VALUES(1,2,3,4,5,6,7,8,?)', [(t,) for t in stamps])
    for period, expected in (('', 1), ('unknown', 1), ('1h', 1), ('6h', 2), ('24h', 3), ('7d', 4), ('30d', 5)):
        path = history + ('?period=' + period if period else '')
        status, _, raw = request(port, 'GET', path, cookie=cookie)
        assert status == 200 and json.loads(raw)['result']
        times = [r['timestamp'] for r in json.loads(raw)['data'] if r['timestamp'] in stamps]
        assert times == stamps[:expected], (period, times)
    with closing(sqlite3.connect(private_db)) as db:
        start = time.time_ns() // 1000
        db.executemany('INSERT INTO performance(cpu,memory,memory_total,memory_used,network_tx,network_rx,'
                       'disk_read,disk_write,timestamp) VALUES(1.25,2.5,3,4,5,6,7,8,?)',
                       [(start - i,) for i in range(721)])
        db.commit()
        status, _, raw = request(port, 'GET', history + '?period=30d', cookie=cookie)
        assert status == 200 and json.loads(raw) == dict(result=True, data=[
            dict(cpu=1.25, memory=2.5, network_tx=5, network_rx=6, disk_read=7, disk_write=8, timestamp=start-i)
            for i in range(720)])
        db.execute('DELETE FROM performance WHERE timestamp BETWEEN ? AND ?', (start - 720, start))
        db.commit()

    # A waiting private history read must not serialize other requests or
    # let the host unload the active callback.
    with closing(sqlite3.connect(private_db)) as writer, ThreadPoolExecutor(2) as pool:
        writer.execute('BEGIN EXCLUSIVE')
        try:
            pending = pool.submit(request, port, 'GET', history, cookie=cookie)
            time.sleep(.15)
            assert not pending.done()
            assert pool.submit(sample).result(timeout=1.5) > 0
            post('disable', False)
            assert not pending.done()
        finally:
            writer.rollback()
        status, _, raw = pending.result(timeout=4)
        assert status == 200 and json.loads(raw)['result']
    print('PASS independent current sample and pinned plugin during a blocked history query')

    # An unavailable table and a failure after readable rows must both reject the whole history.
    with closing(sqlite3.connect(private_db)) as db:
        db.execute('ALTER TABLE performance RENAME TO samples')
        try:
            for error in ('prepare', 'step'):
                if error == 'step':
                    db.execute(f'CREATE VIEW performance AS SELECT CASE WHEN timestamp={stamps[1]} '
                               'THEN abs(-9223372036854775808) ELSE cpu END AS cpu, memory, network_tx, '
                               'network_rx, disk_read, disk_write, timestamp FROM samples')
                status, _, raw = request(port, 'GET', history + '?period=30d', cookie=cookie)
                result = json.loads(raw)
                assert status == 200 and result['result'] is False and 'data' not in result, (error, result)
        finally:
            db.execute('DROP VIEW IF EXISTS performance')
            db.execute('ALTER TABLE samples RENAME TO performance')
    assert json.loads(request(port, 'GET', history, cookie=cookie)[2])['data']

    # Now shorten a live 60-second wait. Block the write to exercise a stop
    # during a sample as well as a stop during the idle wait below.
    previous = sample()
    with closing(sqlite3.connect(private_db)) as writer, ThreadPoolExecutor(1) as pool:
        writer.execute('BEGIN IMMEDIATE')
        try:
            interval(1)
            until(lambda: sample() > previous)
            stop = pool.submit(post, 'disable')
            try:
                stop.result(timeout=.25)
            except TimeoutError:
                pass
            else:
                raise AssertionError('disable returned while the collector write was blocked')
        finally:
            writer.rollback()
        stop.result(timeout=4)
    assert request(port, 'GET', current_path, cookie=cookie)[0] == 404
    with closing(sqlite3.connect(private_db)) as db:
        assert [t for t, in db.execute('SELECT timestamp FROM performance ORDER BY timestamp DESC')
                if t in stamps] == stamps[:-1]
    print('PASS history windows and 30-day retention use Unix microseconds')
    count = rows()
    time.sleep(1.2)
    assert rows() == count, 'collector wrote after disable'
    print('PASS schema failure/retry, live interval change, and disable during a blocked write')

    interval(60)
    post('enable')
    until(lambda: rows() == count + 1)
    # An already installed plugin must not need another install write.
    with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
        db.execute("CREATE TRIGGER no_reinstall BEFORE UPDATE OF installed ON plugin_runtime BEGIN SELECT RAISE(IGNORE); END")
        post('reload')  # must wake the idle worker rather than wait 60 seconds
        db.execute('DROP TRIGGER no_reinstall')
    until(lambda: rows() == count + 2)

    # Reject host activation after perfmon's OnStart has successfully created
    # its worker. The host must stop the candidate and restart the previous image.
    with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
        generation = db.execute("SELECT active_generation FROM plugin_runtime WHERE xid='perfmon'").fetchone()[0]
        db.execute(f"""CREATE TRIGGER reject_perfmon_activation BEFORE UPDATE OF active_generation ON plugin_runtime
                       WHEN new.xid='perfmon' AND new.active_generation={generation + 1}
                       BEGIN SELECT RAISE(ABORT,'fixture activation failure'); END""")
        post('reload', False)
        db.execute('DROP TRIGGER reject_perfmon_activation')
        restored = db.execute("SELECT status,active_generation FROM plugin_runtime WHERE xid='perfmon'").fetchone()
        assert restored[0] == 'running' and restored[1] > generation + 1, restored
    before = sample()
    interval(1)
    until(lambda: sample() > before)
    post('disable')
    assert request(port, 'GET', current_path, cookie=cookie)[0] == 404
    print('PASS idle reload, failed activation rollback, and resumed sampling')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, default=DEFAULT_EXECUTABLE)
    args = parser.parse_args()
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]
    with tempfile.TemporaryDirectory(prefix='xadmin-perfmon-') as directory:
        site = Path(directory)
        binary = make_site(site, args.exe.resolve(), port)
        env = os.environ.copy()
        for key in ('XADMIN_IDENTITY_CONFIG', 'XADMIN_MFA_KEY_FILE'):
            env.pop(key, None)
        env['XS_CRASH_DUMP_DIR'] = str(site)
        log = site / 'xs.log'
        with log.open('wb') as output:
            process = subprocess.Popen([str(binary), 'xs.json'], cwd=site, env=env,
                                       stdout=output, stderr=subprocess.STDOUT,
                                       creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
            try:
                exercise(site, port, process)
            except Exception:
                print(log.read_text(encoding='utf-8', errors='replace')[-6000:])
                raise
            finally:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait(timeout=10)


if __name__ == '__main__':
    main()
