"""Exercise Linux firewall routes on a disposable XS site with fake commands only."""
from pathlib import Path
import sys


def mock(site, command, args):
    live = site / 'live'
    lines = live.read_text().splitlines()
    with (site / 'calls').open('a') as log:
        print(command, *args, file=log)
    if command == 'fake-save':
        assert args in ([], ['-c', '-t', 'filter'])
        if args and (site / 'invalid').exists():
            lines = ['-A INPUT -j ACCEPT']
        elif args:
            lines = ['[12:345] ' + line for line in lines]
        text = '\n'.join(['*filter', ':INPUT ACCEPT [0:0]', *lines, 'COMMIT', ''])
        if not args and (site / 'truncated').exists():
            text = text.split('COMMIT')[0]
        sys.stdout.buffer.write(text.encode())
        return
    assert command == 'fake-restore' and args == ['--noflush', '--wait', '3']
    batch = sys.stdin.buffer.read().decode().splitlines()
    assert batch[0] == '*filter' and batch[-1] == 'COMMIT'
    if (site / 'reject').exists():
        sys.exit(1)
    for line in batch[1:-1]:
        if line.startswith('-D INPUT '):
            lines.remove('-A' + line[2:])
        elif line.startswith('-I INPUT '):
            _, _, pos, spec = line.split(' ', 3)
            inputs = [i for i, r in enumerate(lines) if r.startswith('-A INPUT ')]
            assert 1 <= int(pos) <= len(inputs) + 1
            lines.insert((inputs + [len(lines)])[int(pos)-1], '-A INPUT ' + spec)
        else:
            assert line.startswith('-A INPUT ')
            lines.append(line)
    live.write_text('\n'.join(lines) + '\n')


def substitute(site):
    path = site / 'plugin/firewall/main.c'
    src = path.read_text('utf-8').replace('#ifdef _WIN32', '#if 0').replace('#ifndef _WIN32', '#if 1')
    src = src.replace('"/etc/iptables/rules.v4"', f'"{site.as_posix()}/rules.v4"')
    src = src.replace('"iptables-save"', '"fake-save"').replace('"iptables-restore"', '"fake-restore"')
    start = src.index('config.Program = program;')
    end = src.index('xrtProcessRunOptionsInit', start)
    src = src[:start] + f'''const char* argv[] = {{"-B", "-IS", "{Path(__file__).resolve().as_posix()}",
        "--mock", "{site.as_posix()}", program, NULL, NULL, NULL}};
    if (count > 3) return false;
    for (size_t i = 0; i < count; i++) argv[6+i] = args[i];
    config.Program = "{Path(sys.executable).as_posix()}";
    config.HideWindow = true;
    config.Args = argv;
    config.ArgCount = count + 6;
    ''' + src[end:]
    assert src.count('config.Program =') == src.count('xrtProcessRun(') == 1
    assert '"/etc/' not in src and '"iptables-' not in src
    path.write_text(src, encoding='utf-8')


def exercise(site, port):
    from concurrent.futures import ThreadPoolExecutor
    from contextlib import closing
    import json
    import sqlite3
    import time
    from smoke import USER, PASSWORD, client_hash, request
    _, headers, _ = request(port, 'POST', '/admin/login',
                            {'username': USER, 'password': client_hash(USER, PASSWORD)})
    cookie = headers['Set-Cookie'].split(';')[0]
    auth = {'Origin': f'http://127.0.0.1:{port}'}

    def call(route, data=None, ok=True):
        path = route if route.startswith('/') else '/admin/api/plugin/firewall/' + route
        status, _, body = request(port, 'POST' if data is not None else 'GET', path, data, cookie, auth, timeout=30)
        assert status == 200 and json.loads(body)['result'] is ok, (route, status, body[:350])
        return json.loads(body)

    live, saved, calls = (site / name for name in ('live', 'rules.v4', 'calls'))
    db = site / 'data/db/plugin/firewall/plugin.db'
    foreign = ('-A OUTPUT -m comment --comment xadmin_fw_1 -j ACCEPT\n'
               '-A INPUT -m comment --comment xadmin_fw_1_old -j DROP\n'
               '-A INPUT -m string --string "text -m comment --comment xadmin_fw_1 extra" -j DROP\n')
    live.write_text(foreign)
    call('/admin/plugin/enable', {'name': 'firewall'})
    assert live.read_text() == foreign
    status, _, page = request(port, 'GET', '/admin/view/plugin/firewall', cookie=cookie)
    assert status == 200 and b'/layui/layui.js' in page and b'X-CSRF-Token' in page
    assert request(port, 'POST', '/admin/api/plugin/firewall/save', {'rules': []}, cookie)[0] == 403
    auth['X-CSRF-Token'] = call('list')['csrf_token']
    assert request(port, 'POST', '/admin/api/plugin/firewall/save', {'rules': []}, cookie,
                   dict(auth, Origin='https://other.invalid'))[0] == 403
    rule = dict(protocol='tcp', port='80:90', source_ip='192.0.2.0/24', action='ACCEPT', enabled=1)

    commands = ['fake-save -c -t filter', 'fake-restore --noflush --wait 3', 'fake-save']

    def save(n):
        calls.write_text('')
        start = time.monotonic()
        call('save', {'rules': [rule] * n})
        elapsed = time.monotonic() - start
        assert calls.read_text().splitlines() == commands
        live_text = live.read_text()
        assert live_text.startswith(foreign) and live_text in saved.read_text()
        assert live_text.count('\n') == foreign.count('\n') + n
        print(f'{n} rules, 3 fake commands, {elapsed:.3f}s')

    save(10)
    data = call('list')
    assert [r['id'] for r in data['rules']] == list(range(1, 11)), data
    assert data['liveStatsAvailable'] and len(data['liveStats']) == 10, data
    assert data['liveStats'][0] == dict(id=1, packets='12', bytes='345', protocol='tcp',
                                       port='80:90', source_ip='192.0.2.0/24', action='ACCEPT')
    live.write_text(live.read_text().replace('xadmin_fw_1 -j ACCEPT\n-A INPUT -p', '"xadmin_fw_1" -j ACCEPT\n-A INPUT -p'))
    (site / 'truncated').touch()
    original = live.read_bytes(), saved.read_bytes()
    call('delete', {'id': 1}, False)
    assert original == (live.read_bytes(), saved.read_bytes())
    (site / 'truncated').unlink()
    call('delete', {'id': 1})
    assert [r['id'] for r in call('list')['liveStats']] == list(range(2, 11))
    call('toggle', {'id': '2', 'enabled': False})
    assert [r['id'] for r in call('list')['liveStats']] == list(range(3, 11))
    call('toggle', {'id': 2, 'enabled': '1'})
    call('add', {'protocol': 'icmp', 'action': 'REJECT'})
    call('delete?id=11', b'')
    before = call('list')
    old_live, old_saved = live.read_bytes(), saved.read_bytes()
    calls.write_text('')
    call('toggle', {'id': 2, 'enabled': 2}, False)
    call('delete', {'id': 99}, False)
    for bad in [dict(port='0'), dict(port='90:80'), dict(source_ip='1.2.3.256'),
                dict(protocol='all'), dict(action='BAD'), dict(port='80\n')]:
        call('save', {'rules': [rule, rule | bad]}, False)
    with closing(sqlite3.connect(db)) as con:
        con.execute("CREATE TRIGGER skip BEFORE INSERT ON firewall_rules WHEN NEW.comment='blocked' "
                    "BEGIN SELECT RAISE(IGNORE); END")
    call('save', {'rules': [rule, dict(rule, comment='blocked')]}, False)
    assert not calls.read_text()
    (site / 'invalid').touch()
    assert not call('list')['liveStatsAvailable']
    call('save', {'rules': []}, False)
    (site / 'invalid').unlink()
    (site / 'reject').touch()
    call('save', {'rules': []}, False)
    (site / 'reject').unlink()
    saved.rename(site / 'backup')
    saved.mkdir()
    call('save', {'rules': [rule]}, False)
    saved.rmdir()
    (site / 'backup').rename(saved)
    assert call('list') == before and saved.read_bytes() == old_saved and live.read_bytes() == old_live
    save(1)
    save(1000)
    call('/admin/plugin/reload', {'name': 'firewall'})
    data = call('list')
    assert len(data['rules']) == len(data['liveStats']) == 1000, (
        data['liveStatsAvailable'], len(data['rules']), len(data['liveStats']),
        len(live.read_text().splitlines()), calls.read_text(), live.read_text()[-260:])
    call('save', {'rules': []})
    assert live.read_text() == foreign and not call('list')['rules']
    calls.write_text('')
    with ThreadPoolExecutor(max_workers=2) as pool:
        list(pool.map(lambda port: call('add', dict(rule, port=port)), ['80', '443']))
    assert calls.read_text().splitlines() == commands * 2
    data = call('list')
    for key in ('rules', 'liveStats'):
        assert sorted(row['port'] for row in data[key]) == ['443', '80']
    call('/admin/plugin/settings', {'name': 'firewall', 'config': {'autoApplyOnStart': False}})
    calls.write_text('')
    call('/admin/plugin/reload', {'name': 'firewall'})
    assert not calls.read_text()
    call('/admin/plugin/disable', {'name': 'firewall'})
    print('PASS firewall lifecycle, input, rollback, ownership and concurrent writes')


if __name__ == '__main__':
    if sys.argv[1:2] == ['--mock']:
        mock(Path(sys.argv[2]), sys.argv[3], sys.argv[4:])
    else:
        from mainline_recovery_e2e import server, spare_port
        from smoke import fixture
        port = spare_port()
        site = fixture(port)
        substitute(site)
        try:
            with server(site, port):
                exercise(site, port)
        except BaseException:
            print((site / 'mainline-recovery.log').read_text('utf-8', errors='replace')[-1600:])
            raise
