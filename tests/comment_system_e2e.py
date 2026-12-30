"""The standalone comment provider, including migration from a pre-context private DB."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from datetime import datetime
import json
import sqlite3
from urllib.parse import urlencode

from mainline_recovery_e2e import server, spare_port
from smoke import USER, PASSWORD, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port)
    db = site / 'data/db/plugin/comment-system/plugin.db'
    db.parent.mkdir(parents=True, exist_ok=True)
    with closing(sqlite3.connect(db)) as con:
        con.executescript("""
            CREATE TABLE comment_item(id INTEGER PRIMARY KEY AUTOINCREMENT,author TEXT NOT NULL,
              body TEXT NOT NULL,status INTEGER NOT NULL,create_time INTEGER NOT NULL,
              update_time INTEGER NOT NULL DEFAULT 0,delete_time INTEGER NOT NULL DEFAULT 0);
            INSERT INTO comment_item(author,body,status,create_time) VALUES('Old','Legacy',1,1700000000000000);
            CREATE INDEX idx_comment_public ON comment_item(delete_time,status,create_time DESC);
            CREATE INDEX idx_comment_admin ON comment_item(delete_time,update_time DESC);
            CREATE INDEX custom_author ON comment_item(author);
            CREATE TRIGGER reject_post BEFORE INSERT ON comment_item WHEN NEW.body='blocked'
                BEGIN SELECT RAISE(IGNORE); END;
        """)
    plugin = {'name': 'comment-system'}
    public = '/api/plugin/comment-system/'
    admin = '/admin' + public
    context = dict(contentPlugin='cms.article', contentId=7)
    bound = '?' + urlencode(context)
    token = {}
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login',
                                {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def call(path, data=None, ok=True):
            is_admin = path.startswith('/admin/')
            status, _, raw = request(port, 'POST' if data is not None else 'GET', path, data,
                                     cookie if is_admin else None, token if path.startswith(admin) else None)
            assert status == 200 and json.loads(raw)['result'] is ok, (path, status, raw[:300])
            return json.loads(raw)

        call('/admin/plugin/enable', plugin)
        with closing(sqlite3.connect(db)) as con:
            assert con.execute('PRAGMA user_version').fetchone() == (1,)
            assert con.execute("SELECT 1 FROM sqlite_master WHERE name='custom_author'").fetchone()
            for scope in ('', " AND content_plugin='cms.article' AND content_item_id=7"):
                for visibility in ('', ' AND status>0'):
                    for order in ('create_time,id', 'create_time DESC,id DESC'):
                        plan = con.execute('EXPLAIN QUERY PLAN SELECT * FROM comment_item WHERE delete_time=0'
                                           + scope + visibility + ' ORDER BY ' + order + ' LIMIT 50').fetchall()
                        assert 'TEMP B-TREE' not in str(plan) and 'idx_comment_' in str(plan), plan
        assert b'cpPost' in request(port, 'GET', '/plugin/comment-system')[2]
        assert b'X-CSRF-Token' in request(port, 'GET', '/admin/view/plugin/comment-system', cookie=cookie)[2]
        assert request(port, 'GET', admin + 'list')[0] in (302, 404)
        old, = call(public + 'list')['data']
        assert old['body'] == 'Legacy' and not old['contentPlugin'] and not old['contentItemId']
        assert old['createTimeText'] == datetime.fromtimestamp(1700000000).strftime('%Y-%m-%d %H:%M:%S'), old
        assert not old['updateTimeText']
        # Imported rows can contain embedded zeros. A malformed last row must discard the entire reply.
        with closing(sqlite3.connect(db)) as con:
            fields = ('A\0B', 'Comment\0tail', 'site\0plugin')
            with con:
                con.execute('INSERT INTO comment_item(author,body,content_plugin,status,create_time) '
                            'VALUES(?,?,?,1,1700000000000001)', fields)
            for prefix in (public, admin):
                newer, older = call(prefix + 'list')['data']
                assert (newer['author'], newer['body'], newer['contentPlugin']) == fields
                assert newer['createTimeText'] == older['createTimeText'] and not newer['updateTimeText']
            with con:
                con.execute("UPDATE comment_item SET body=CAST(x'ff' AS TEXT) WHERE id=1")
            status, _, raw = request(port, 'GET', public + 'list')
            assert status == 500 and json.loads(raw) == {'result': False}, raw[:100]
            with con:
                con.execute("UPDATE comment_item SET body='Legacy' WHERE id=1")
                con.execute('DELETE FROM comment_item WHERE id=?', (newer['id'],))
            assert call(public + 'list')['data'] == [old]
        meta = call(public + 'meta' + bound)['data']
        assert meta['contextBound'] and meta['moderationEnabled'] and 'csrf_token' not in meta
        assert call(public + 'meta?contentId=7')['data']['contextPartial']
        call(public + 'list?contentId=7', ok=False)
        call(public + 'post', {'contentPlugin': 'cms.article', 'body': 'partial'}, False)
        call(public + 'post', {'body': 'blocked'}, False)
        call(public + 'post', {'body': 'closed', 'mountOptions': {'allowPublicPost': False}}, False)
        call(public + 'post', {'body': 'bad\0body'}, False)
        first = call(public + 'post', dict(context, body='待审', mountOptions={'moderationMode': 'auto-publish'}))
        assert first['id'] > 1 and first['status'] == 0 and not call(public + 'list' + bound)['data']
        row, = call(admin + 'list' + bound)['data']
        assert row['id'] == first['id'] and row['author'] == 'Guest' and row['body'] == '待审'
        target = dict(context, id=row['id'])
        assert request(port, 'POST', admin + 'approve', target, cookie)[0] == 403
        token['X-CSRF-Token'] = call(admin + 'meta')['data']['csrf_token']
        call(admin + 'approve', dict(target, contentId=8), False)
        call(admin + 'approve', target)
        call('/admin/plugin/settings', dict(plugin, config=dict(moderationEnabled=False, defaultAuthor='Reader')))
        call('/admin/plugin/reload', plugin)
        assert call(public + 'post', dict(context, body='Reviewed', mountOptions={'moderationMode': 'require-review'}))['status'] == 0
        assert call(public + 'post', dict(context, body='Published'))['status'] == 1
        with closing(sqlite3.connect(db)) as con, con:
            con.execute('UPDATE comment_item SET create_time=1700000000000000 WHERE content_item_id=7')
        options = {'pageSize': '1', 'sortOrder': 'oldest', 'threadTitle': 'Discussion'}
        path = public + 'list' + bound + '&' + urlencode(dict(mountSlotKey='slot', mountOptions=json.dumps(options)))
        one = call(path)
        assert one['pageSize'] == 1 and one['mountSlotKey'] == 'slot' and one['mountOptions']['threadTitle'] == 'Discussion'
        assert [r['id'] for r in one['data']] == [row['id']]
        assert call(path + '&page=2')['data'][0]['author'] == 'Reader'
        with ThreadPoolExecutor(max_workers=4) as pool:
            for result in pool.map(call, [public + 'list' + bound] * 16):
                assert [r['body'] for r in result['data']] == ['Published', '待审']
        call(admin + 'delete', dict(target, contentPlugin='other'), False)
        call(admin + 'delete', target)
        call(admin + 'delete', target, False)
        assert [r['body'] for r in call(public + 'list' + bound)['data']] == ['Published']
        call('/admin/plugin/disable', plugin)
        assert request(port, 'GET', public + 'list')[0] == 404
        with closing(sqlite3.connect(db)) as con:
            con.execute('PRAGMA user_version=2')
        call('/admin/plugin/enable', plugin, False)
        with closing(sqlite3.connect(db)) as con:
            assert con.execute('PRAGMA user_version').fetchone() == (2,)
    print('PASS comment-system migration, moderation, parallel context reads, settings and reload')


if __name__ == '__main__':
    main()
