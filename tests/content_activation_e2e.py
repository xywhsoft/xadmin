"""Activation approval and version isolation against an actual xs restart."""

from contextlib import closing
from datetime import datetime
import json
import sqlite3
import time

from mainline_recovery_e2e import server, spare_port
from smoke import PASSWORD, USER, client_hash, fixture, request

XRT_UNIX_EPOCH_MS = 62135596800000


def main():
    port = spare_port()
    site = fixture(port)
    xid = 'qa.activation'
    candidate = site / 'plugin' / xid
    main_db = site / 'data/db/main.db'
    private_db = site / 'data/db/plugin' / xid / 'plugin.db'
    sdk_asset = f'/plugin-static/{xid}/content-packs/content.static/native/workbench.js'
    admin = f'/admin/api/plugin/{xid}'
    public = f'/api/plugin/{xid}'
    fields = [{'name': 'title', 'type': 'text'}]
    cookie = None

    def sql(dbfile, statement, params=()):
        with closing(sqlite3.connect(dbfile)) as db, db:
            return db.execute(statement, params).fetchall()

    def login():
        _, headers, body = request(port, 'POST', '/admin/login',
                                   {'username': USER, 'password': client_hash(USER, PASSWORD)})
        assert json.loads(body)['result']
        return headers['Set-Cookie'].split(';')[0]

    def post(path, body, ok=True):
        status, _, raw = request(port, 'POST', path, body, cookie)
        assert status == 200, (path, status, raw[:1000])
        reply = json.loads(raw)
        assert reply['result'] is ok, (path, reply)
        return reply

    def build(extra=(), capabilities=()):
        post('/admin/content/save', {'xid': xid, 'title': 'Activation check',
                                     'fields': fields + list(extra), 'capabilities': list(capabilities)})
        post('/admin/content/generate', {'xid': xid})

    def revision():
        return sql(main_db, 'SELECT applied_revision FROM content_model WHERE xid=?', (xid,))[0][0]

    def column(name):
        return any(row[1] == name for row in sql(private_db, 'PRAGMA table_info(content_item)'))

    def detail(item):
        status, _, raw = request(port, 'GET', f'{public}/detail?id={item}')
        assert status == 200, raw
        return json.loads(raw)['data']

    with server(site, port):
        cookie = login()
        for rules in ({'unknown': 1, 'pattern': '('}, {'min': 10, 'max': 5},
                      {'minLength': 5, 'maxLength': 2}, {'maxItems': 10}):
            model = {'xid': xid, 'title': 'Contradictory rules',
                     'fields': [dict(fields[0], validation=rules)]}
            assert post('/admin/content/advisor', model)['data']['status'] == 'error'
            post('/admin/content/save', model, ok=False)
        build(capabilities=[{'key': 'content.static', 'config': {'autoGenerate': False}}])
        grants = sql(main_db, 'SELECT authList FROM role WHERE id=1')
        for event in ("INSERT ON plugin_content_activation WHEN new.pending>0",
                      "UPDATE OF active_generation ON plugin_runtime WHEN new.status='running'",
                      "UPDATE OF applied_revision ON content_model WHEN new.applied_revision>0",
                      "UPDATE ON plugin_content_activation WHEN new.pending=0 AND new.approved>0"):
            sql(main_db, f"CREATE TRIGGER reject_first BEFORE {event} AND new.xid='{xid}' "
                         "BEGIN SELECT RAISE(IGNORE); END")
            post('/admin/plugin/enable', {'name': xid}, ok=False)
            sql(main_db, 'DROP TRIGGER reject_first')
            assert revision() == 0 and request(port, 'GET', sdk_asset)[0] == 404
            assert not sql(private_db, 'PRAGMA table_info(content_item)')
            assert not sql(main_db, 'SELECT 1 FROM plugin_content_activation WHERE xid=? AND (approved OR pending)', (xid,))
            assert sql(main_db, 'SELECT authList FROM role WHERE id=1') == grants
            assert not sql(main_db, 'SELECT 1 FROM plugin_resource WHERE xid=?', (xid,))
            for table in ('auth', 'authGroup', 'menu', 'uris'):
                assert not sql(main_db, f'SELECT 1 FROM {table} WHERE plugin_xid=?', (xid,)), table

        post('/admin/plugin/enable', {'name': xid})
        item = post(admin + '/save', {'data': {'title': 'First release'}})['id']
        old_asset = request(port, 'GET', sdk_asset)[2]
        assert b'task/retry' in old_asset
        sql(private_db, "UPDATE content_item SET payload_json='{\"edition\":\"legacy seed\"}' WHERE id=?", (item,))

        # Emulate an applied package from before the approval ledger was introduced.
        sql(main_db, 'DELETE FROM plugin_content_activation WHERE xid=?', (xid,))
        build([{'name': 'edition', 'type': 'text'}])
        preserved, = sql(main_db, 'SELECT approved FROM plugin_content_activation WHERE xid=?', (xid,))[0]
        assert preserved > 0
        kept = site / '.live' / xid / str(preserved) / 'plugin.json'
        assert json.loads(kept.read_bytes())['runtime']['contentRevision'] == 1
        assert not (candidate / 'static/content-packs/content.static/native/workbench.js').exists()
        assert request(port, 'GET', sdk_asset)[::2] == (200, old_asset)
        assert revision() == 1 and not column('f_edition')

        generation = sql(main_db, 'SELECT max(generation) FROM plugin_generation WHERE xid=?', (xid,))[0][0]
        sql(main_db, f"CREATE TRIGGER reject_activation BEFORE UPDATE OF active_generation ON plugin_runtime "
                     f"WHEN new.xid='{xid}' AND new.active_generation={generation + 1} "
                     "BEGIN SELECT RAISE(ABORT,'test approval failure'); END")
        post('/admin/plugin/reload', {'name': xid}, ok=False)
        assert revision() == 1 and not column('f_edition') and 'edition' not in detail(item)['data']
        assert request(port, 'GET', sdk_asset)[::2] == (200, old_asset)
        sql(main_db, 'DROP TRIGGER reject_activation')

    parked = candidate.with_name('.fixture-candidate')
    candidate.rename(parked)
    with server(site, port):
        cookie = login()
        assert revision() == 1 and not column('f_edition')
        assert request(port, 'GET', sdk_asset)[::2] == (200, old_asset)
        parked.rename(candidate)
        # A rejected model update must not prevent restoration of the approved image.
        sql(main_db, f"CREATE TRIGGER reject_revision BEFORE UPDATE OF applied_revision ON content_model "
                     f"WHEN new.xid='{xid}' BEGIN SELECT RAISE(IGNORE); END")
        post('/admin/plugin/reload', {'name': xid}, ok=False)
        sql(main_db, 'DROP TRIGGER reject_revision')
        assert revision() == 1 and not column('f_edition')
        assert request(port, 'GET', sdk_asset)[::2] == (200, old_asset)
        entry = candidate / 'generated/main.c'
        source = entry.read_bytes()
        commit = b'if (!Core_Exec(G_Content.db, "COMMIT")) goto failed;'
        assert source.count(commit) == 1
        entry.write_bytes(source.replace(commit, commit + b'\n\texit(71);'))
        try:
            request(port, 'POST', '/admin/plugin/reload', {'name': xid}, cookie)
        except OSError:
            pass
        else:
            raise AssertionError('the fixture process did not exit during activation')
        assert revision() == 1 and column('f_edition')
        assert sql(main_db, 'SELECT pending>0 FROM plugin_content_activation WHERE xid=?', (xid,)) == [(1,)]
        entry.write_bytes(source)

    with server(site, port):
        cookie = login()
        assert revision() == 1 and not column('f_edition')
        assert request(port, 'GET', sdk_asset)[::2] == (200, old_asset)
        post('/admin/plugin/reload', {'name': xid})
        assert revision() == 2 and column('f_edition')
        assert detail(item)['data']['edition'] == 'legacy seed'
        assert request(port, 'GET', sdk_asset)[0] == 404
        second = post(admin + '/save', {'data': {'title': 'Second record'}})['id']
        draft = post(admin + '/save', {'isDraft': True, 'data': {'title': 'Draft'}})['id']
        draft_created, = sql(private_db, 'SELECT create_time FROM content_item WHERE id=?', (draft,))[0]
        sql(private_db, 'UPDATE content_item SET publish_time=0 WHERE id=?', (second,))

        build([{'name': 'edition', 'type': 'text', 'validation': {'legacyExtension': 1}}])
        assert json.loads((candidate / 'plugin.json').read_bytes())['runtime']['contentEngine'] == 'managed-compat'
        post('/admin/plugin/reload', {'name': xid})
        assert sql(private_db, 'SELECT publish_time=create_time FROM content_item WHERE id=?', (second,)) == [(1,)]
        assert sql(private_db, 'SELECT publish_time FROM content_item WHERE id=?', (draft,)) == [(0,)]
        time.sleep(.01)
        post(admin + '/save', {'id': draft, 'data': {'title': 'Published on compatibility engine'}})
        published, updated = sql(private_db, 'SELECT publish_time,update_time FROM content_item WHERE id=?', (draft,))[0]
        assert published == updated > draft_created, (published, updated, draft_created)
        time.sleep(.01)
        post(admin + '/save', {'id': item, 'data': {'title': 'Compatible update', 'edition': 'edited'}})
        before = sql(private_db, 'SELECT create_time,update_time FROM content_item WHERE id=?', (item,))[0]
        now = XRT_UNIX_EPOCH_MS + time.time_ns() // 1_000_000
        assert XRT_UNIX_EPOCH_MS < before[0] < before[1] <= now < before[1] + 10000
        year = str(datetime.now().year)
        assert detail(item)['updateTimeText'].startswith(year)

        removed = post(admin + '/save', {'data': {'title': 'Deleted record'}})['id']
        post(admin + '/delete', {'id': removed})
        deleted, = sql(private_db, 'SELECT delete_time FROM content_item WHERE id=?', (removed,))[0]
        assert deleted >= now

        # Reproduce a database in which old Unix microseconds and XRT
        # timestamps coexist. Keep its previous migration records.
        item_published, = sql(private_db, 'SELECT publish_time FROM content_item WHERE id=?', (item,))[0]
        updated = XRT_UNIX_EPOCH_MS + time.time_ns() // 1_000_000

        def unix_us(stamp):
            return (stamp - XRT_UNIX_EPOCH_MS) * 1000 + 789

        sql(private_db, 'INSERT OR IGNORE INTO content_time_migration VALUES(1)')
        sql(private_db, 'DELETE FROM content_time_migration WHERE id=3')
        sql(private_db, 'UPDATE content_item SET create_time=?,update_time=?,publish_time=? WHERE id=?',
            (unix_us(before[0]), unix_us(updated), unix_us(item_published), item))
        legacy_local = datetime(2026, 4, 21, 2, 22, 5)
        legacy_seconds = 63943957325
        sql(private_db, 'UPDATE content_item SET create_time=?,delete_time=? WHERE id=?',
            (legacy_seconds, unix_us(deleted), removed))
        build([{'name': 'edition', 'type': 'text'}])
        post('/admin/plugin/reload', {'name': xid})
        assert sql(private_db, 'SELECT create_time,update_time,publish_time,delete_time FROM content_item WHERE id=?',
                   (item,)) == [(before[0], updated, item_published, 0)]
        assert sql(private_db, 'SELECT create_time,delete_time FROM content_item WHERE id=?', (removed,)) == [
            (int(legacy_local.timestamp()) * 1000 + XRT_UNIX_EPOCH_MS, deleted)]
        item_detail = detail(item)
        assert item_detail['updateTime'] == updated and item_detail['updateTimeText'].startswith(year)
        _, _, body = request(port, 'GET', public + '/list')
        assert [row['id'] for row in json.loads(body)['data']] == [item, draft, second]
        assert sql(private_db, 'SELECT publish_time FROM content_item WHERE id=?', (draft,)) == [(published,)]
        assert request(port, 'GET', f'{public}/list?cursor={unix_us(updated)}:{item}')[0] == 400

        manifest = candidate / 'plugin.json'
        manifest_bytes = manifest.read_bytes()
        old_manifest = json.loads(manifest_bytes)
        del old_manifest['runtime']['contentTimeFormat']
        manifest.write_text(json.dumps(old_manifest), encoding='utf-8')
        post('/admin/plugin/reload', {'name': xid}, ok=False)
        assert detail(item)['updateTime'] == updated
        manifest.write_bytes(manifest_bytes)

    with server(site, port):
        assert detail(item)['updateTime'] == updated
        assert sql(private_db, 'SELECT id FROM content_time_migration ORDER BY id') == [(1,), (2,), (3,)]

    print('PASS activation recovery, approved assets, XRT time migration, first publication and model preflight')


if __name__ == '__main__':
    main()
