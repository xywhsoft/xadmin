"""Test dynamic route group preflight, replacement and ownership in xs."""

from contextlib import closing
import json
from pathlib import Path
import sqlite3

from mainline_recovery_e2e import server, spare_port
from smoke import PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port)
    package = site / 'content/capability-pack/qa.route_group'
    package.mkdir()
    (package / 'pack.json').write_text(json.dumps({
        'formatVersion': 1, 'packId': 'qa.route_group', 'name': 'route_group', 'title': 'Route group',
        'version': '1.0.0',
        'native': {'version': 1, 'headers': ['probe.h'], 'sources': ['probe.c'], 'start': 'GroupTest_Start',
                   'routes': [{'scope': 'admin', 'path': '/change', 'handler': 'GroupTest_Change'}]},
    }), encoding='utf-8')
    (package / 'probe.h').write_text(
        'bool GroupTest_Start(sqlite3*, XAdminPluginHandle, const char*);\n'
        'void GroupTest_Change(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);\n',
        encoding='utf-8')
    (package / 'probe.c').write_bytes(Path(__file__).with_name('plugin_dynamic_group_probe.c').read_bytes())
    xid = 'qa.group_probe'

    try:
        with server(site, port):
            _, headers, _ = request(port, 'POST', '/admin/login',
                                    {'username': USER, 'password': client_hash(USER, PASSWORD)})
            cookie = headers['Set-Cookie'].split(';')[0]

            def admin(path, body, *, ok=True):
                status, _, raw = request(port, 'POST', path, body, cookie)
                assert status == 200 and json.loads(raw)['result'] is ok, (path, status, raw[:300])

            def build(name):
                admin('/admin/content/save', {'xid': name, 'title': name,
                    'fields': [{'name': 'title', 'type': 'text'}], 'capabilities': [{'key': 'qa.route_group'}]})
                admin('/admin/content/generate', {'xid': name})

            def hit(path, body=None):
                status, _, raw = request(port, 'GET', '/group-test/' + path)
                if body is None:
                    assert status == 404, (path, status, raw[:300])
                else:
                    assert status == 200 and raw == body.encode(), (path, status, raw[:300])

            def change(op, ok=True):
                status, _, raw = request(port, 'GET', f'/admin/api/plugin/{xid}/change?op={op}', cookie=cookie)
                assert status == 200 and json.loads(raw)['result'] is ok, (op, status, raw)

            build(xid)
            admin('/admin/plugin/enable', {'name': xid})
            hit('old/a', 'old')
            hit('exact/static', 'exact')
            for op in ('bad-pattern', 'collision', 'discard'):
                change(op)
                hit('old/a', 'old')
                hit('new/a')
                hit('leak/a')
                hit('keep/a', 'stable')
            def ledger(db):
                return db.execute("SELECT id,status FROM plugin_resource WHERE xid=? AND resource_type='route' "
                                  "ORDER BY id", (xid,)).fetchall()

            with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
                original = ledger(db)
                change('private-failure')
                assert ledger(db) == original
                hit('old/a', 'old')
                hit('new/a')
                for event in ("UPDATE ON plugin_resource WHEN OLD.resource_ref='/group-test/old/{item}'",
                              "INSERT ON plugin_resource WHEN NEW.resource_ref='/group-test/exact/{item}'"):
                    db.execute(f"CREATE TRIGGER reject_swap BEFORE {event} BEGIN SELECT RAISE(IGNORE); END")
                    change('swap-and-reject-stale', ok=False)
                    db.execute('DROP TRIGGER reject_swap')
                    assert ledger(db) == original
                    hit('old/a', 'old')
                    hit('exact/dynamic', 'old')
                    hit('new/a')
                    hit('keep/a', 'stable')
            change('swap-and-reject-stale')
            hit('old/a')
            hit('new/a', 'new')
            hit('keep/a', 'stable')
            hit('exact/static', 'exact')
            hit('exact/dynamic', 'new')
            with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
                state = dict(db.execute("SELECT resource_ref,status FROM plugin_resource WHERE xid=? AND "
                    "resource_type='route' AND resource_ref IN ('/group-test/old/{item}','/group-test/new/{item}')", (xid,)))
                assert state == {'/group-test/old/{item}': 'removed', '/group-test/new/{item}': 'active'}
            change('priority')
            hit('priority/example', 'new')
            hit('new/a')
            change('clear')
            hit('priority/example')
            hit('keep/a', 'stable')
            hit('exact/static', 'exact')

            # Replacing the preceding group moved the individually registered dynamic route.
            hit('single/a', 'stable')
            change('swap-and-reject-stale')
            with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
                original = ledger(db)
                for timing, effect in [('BEFORE', 'IGNORE'), ('AFTER', "FAIL, 'denied'")]:
                    db.execute(f"CREATE TRIGGER reject_remove {timing} UPDATE ON plugin_resource "
                               f"WHEN OLD.resource_type='route' BEGIN SELECT RAISE({effect}); END")
                    change('drop-single', ok=False)
                    change('drop-static', ok=False)
                    db.execute('DROP TRIGGER reject_remove')
                    assert ledger(db) == original
                    hit('single/a', 'stable')
                    hit('exact/static', 'exact')
            change('drop-single')
            hit('single/a')
            change('drop-static')
            hit('exact/static', 'new')
            change('restore')
            change('drop-single', ok=False)
            change('drop-static', ok=False)
            hit('single/a', 'new')
            hit('exact/static', 'exact')
            hit('new/a', 'new')

            build('qa.group_contender')
            admin('/admin/plugin/enable', {'name': 'qa.group_contender'}, ok=False)
            hit('keep/a', 'stable')
            admin('/admin/plugin/disable', {'name': xid})
            hit('keep/a')
            admin('/admin/plugin/enable', {'name': xid})
            hit('old/a', 'old')
            hit('keep/a', 'stable')
    except Exception:
        log = site / 'mainline-recovery.log'
        if log.exists():
            print(log.read_text(encoding='utf-8', errors='replace')[-8500:])
        raise

    print('dynamic route group preflight, publication, priority, ownership, and unload passed')


if __name__ == '__main__':
    main()
