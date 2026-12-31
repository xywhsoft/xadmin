"""Generate, upgrade and exercise the bundled native comment package."""

from contextlib import closing
import json
import sqlite3
import time
from urllib.parse import urlencode

from mainline_recovery_e2e import server, spare_port
from smoke import CONTENT_COMPAT_PACK, PASSWORD, ROOT, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.native_comment'
    folder = site / 'plugin' / xid
    database = site / 'data/db/plugin' / xid / 'plugin.db'
    admin = f'/admin/api/plugin/{xid}'
    public = f'/api/plugin/{xid}'
    comments = public + '/comment'
    moderate = admin + '/comment'
    page = f'/plugin/{xid}/detail'
    model = {'xid': xid, 'title': 'Native comment migration',
             'fields': [{'name': 'title', 'type': 'text'}, {'name': 'score', 'type': 'integer', 'filterable': True}],
             'capabilities': [{'key': 'content.comment', 'config': {'maxReplyDepth': 2, 'maxAdminListRows': 10,
                                                                  'blockedBodyPhrases': 'bad-test-phrase'}},
                              {'key': 'content.access'}, {'key': 'content.audit-log'}, {'key': CONTENT_COMPAT_PACK}]}

    try:
        with server(site, port):
            _, headers, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
            cookie = headers['Set-Cookie'].split(';')[0]

            def api(method, path, body=None, *, who=cookie, ok=True, headers=None):
                status, _, raw = request(port, method, path, body, who, headers)
                result = json.loads(raw)
                assert status == 200 and result['result'] is ok, (path, status, result)
                return result

            def build(engine):
                api('POST', '/admin/content/save', model)
                api('POST', '/admin/content/generate', {'xid': xid})
                manifest = json.loads((folder / 'plugin.json').read_bytes())
                assert manifest['runtime']['contentEngine'] == engine, manifest
                return manifest

            def add(title, draft=False):
                return api('POST', admin + '/save', {'isDraft': draft, 'data': {'title': title, 'score': 8}})['id']

            def post(content, text, *, parent=0, ok=True, who=None, headers=None, **data):
                return api('POST', comments + '/create', {'contentId': content, 'body': text, 'parentId': parent,
                           'authorName': 'Elena', **data}, who=who, ok=ok, headers=headers)

            def read(content, **options):
                return api('GET', comments + f'/list?contentId={content}', who=None, **options)

            def counts(content):
                result = api('GET', comments + f'/count?contentId={content}', who=None)
                return result['commentCount'], result['visibleCount']

            def change(id_, status):
                return api('POST', moderate + '/status', {'id': id_, 'status': status})

            build('managed-compat')
            api('POST', '/admin/plugin/enable', {'name': xid})
            with closing(sqlite3.connect(database)) as db:
                indexes = {row[1] for row in db.execute('PRAGMA index_list(comment_item)')}
                assert {'idx_comment_ip_recent', 'idx_comment_content_recent'} <= indexes
            article, second, draft = add('Review article'), add('Second article'), add('Draft article', draft=True)
            now_ms = time.time_ns() // 1_000_000
            for start in (now_ms, now_ms + 62135596800000):
                assert 'too quickly' in post(article, 'Fast response', startedAt=start, ok=False)['message']
            assert post(article, 'Legacy approved <b>text</b>', startedAt=now_ms - 3000)['status'] == 0
            legacy_root = api('GET', moderate + '/moderation-queue')['data'][0]['id']
            change(legacy_root, 1)
            post(article, 'Legacy pending reply', parent=legacy_root)
            legacy_reply = api('GET', moderate + '/moderation-queue')['data'][0]['id']
            with closing(sqlite3.connect(database)) as db, db:
                db.execute("UPDATE comment_item SET create_time=create_time-3000 WHERE id=?", (legacy_reply,))
            assert 'duplicate' in post(article, 'Legacy pending reply', parent=legacy_root, ok=False)['message']
            assert counts(article) == (2, 1)
            now = 62135596800000 + time.time_ns() // 1000000
            for days in (8, 1):
                with closing(sqlite3.connect(database)) as db, db:
                    db.execute('UPDATE comment_item SET create_time=? WHERE id=?', (now - days * 86400000, legacy_reply))
                stats = api('GET', moderate + '/moderation-stats')['data']
                assert stats['recentDays'] == 7 and stats['recentPendingCount'] == int(days < 7)
                row = api('GET', moderate + '/moderation-queue')['data'][0]
                assert days * 86400 <= row['ageSeconds'] < days * 86400 + 60
            with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
                grant = db.execute('SELECT id FROM auth WHERE plugin_xid=? AND name=? AND isDelete=0',
                                   (xid, xid + '.comment.view')).fetchone()[0]
                db.execute("UPDATE role SET authList=? WHERE name='smoke-denied'", (json.dumps([grant]),))
            _, moderator_headers, _ = request(port, 'POST', '/admin/login',
                {'username': USER + '_denied', 'password': client_hash(USER + '_denied', PASSWORD)})
            moderator_cookie = moderator_headers['Set-Cookie'].split(';')[0]
            assert api('GET', moderate + '/moderation-queue', who=moderator_cookie)['data'][0]['id'] == legacy_reply
            with closing(sqlite3.connect(database)) as db, db:
                db.execute('UPDATE comment_thread SET comment_count=7,visible_count=4 WHERE content_id=?', (article,))

            model['capabilities'].pop()
            manifest = build('native-core')
            prefix = 'generated/packs/content.comment/native/'
            for name in ('comment.h', 'detail.html.tpl', 'moderation.html.tpl', 'comment_data.sql',
                         'comment_history.sql', 'comment_moderation.sql'):
                assert (folder / (prefix + name)).read_bytes() == (ROOT / 'content/capability-pack/content.comment/native' / name).read_bytes()
            assert prefix + 'comment_public.c' in manifest['build']['sources']
            entry = (folder / 'generated/main.c').read_text(encoding='utf-8')
            assert '#include "packs/content.comment/native/comment.h"' in entry
            api('POST', '/admin/plugin/reload', {'name': xid})

            rendered = request(port, 'GET', page + f'?id={article}')[2]
            assert b'&lt;b&gt;text&lt;/b&gt;' in rendered and b'Legacy pending reply' not in rendered and b'comment-form' in rendered
            assert counts(article) == (2, 1)
            listing = api('GET', public + '/list?f_score=8', who=None)['data']
            items = {item['id']: item for item in listing}
            assert items[article]['commentCount'] == 2 and items[article]['visibleCommentCount'] == 1
            assert items[second]['visibleCommentCount'] == 0
            assert api('GET', public + f'/detail?id={article}', who=None)['data']['commentCount'] == 2
            assert api('GET', admin + f'/get?id={article}')['data']['visibleCommentCount'] == 1
            assert read(article)['tree'][0]['children'] == []

            pending = api('GET', moderate + f'/moderation-queue?contentId={article}&authorName=Elena&body=pending')['data']
            assert len(pending) == 1 and pending[0]['id'] == legacy_reply and pending[0]['riskFlags'] == 'normal'
            assert api('GET', moderate + '/moderation-queue', who=moderator_cookie)['data'][0]['id'] == legacy_reply
            assert request(port, 'GET', admin + '/list', cookie=moderator_cookie)[0] == 403
            stats = api('GET', moderate + '/moderation-stats')['data']
            assert (stats['pendingCount'], stats['approvedCount'], stats['riskScanned']) == (1, 1, 1)
            assert stats['recentPendingCount'] == 1 and stats['riskStats'][0]['bucket'] == 'normal'
            batch = api('POST', moderate + '/status-batch', {'ids': [legacy_reply, 999999], 'status': 1})
            assert (batch['total'], batch['updated'], batch['failed'], batch['rows'][0]['updated']) == (2, 1, 1, True)
            assert counts(article) == (2, 2) and read(article)['tree'][0]['children'][0]['id'] == legacy_reply
            assert api('GET', moderate + f'/audit-log/list?commentId={legacy_reply}&action=approve.batch')['data'][0]['action'] == 'approve.batch'
            assert api('GET', moderate + f'/notification/list?commentId={legacy_reply}&event=comment.approved.batch')['data'][0]['status'] == 0
            assert request(port, 'GET', f'/admin/view/plugin/{xid}/pack/content_comment', cookie=cookie)[0] == 200
            assert request(port, 'GET', moderate + '/moderation-queue')[0] == 302

            assert 'depth' in post(article, 'Too deep', parent=legacy_reply, ok=False)['message']
            assert 'parent' in post(second, 'Cross article reply', parent=legacy_root, ok=False)['message']
            assert 'blocked' in post(article, 'Test BAD-TEST-PHRASE', ok=False)['message']
            assert 'too quickly' in post(article, 'Fast response', startedAt=time.time_ns() // 1_000_000, ok=False)['message']
            post(draft, 'Draft moderation', ok=False)
            read(draft, ok=False)
            read(f'{article:031d}9', ok=False)

            created = post(article, 'New guest comment')
            cid, token = created['id'], created['hideToken']
            assert created['status'] == 0 and len(token) == 32
            change(cid, 1)
            with closing(sqlite3.connect(database)) as db, db:
                saved = db.execute('SELECT hide_token_hash FROM comment_item WHERE id=?', (cid,)).fetchone()[0]
                counter_time = db.execute('SELECT update_time FROM comment_thread WHERE content_id=?', (article,)).fetchone()[0]
                assert len(saved) == 64 and saved != token
            assert counts(article) == (3, 3)
            with closing(sqlite3.connect(database)) as db, db:
                assert db.execute('SELECT update_time FROM comment_thread WHERE content_id=?', (article,)).fetchone()[0] == counter_time
            duplicate = post(article, 'New guest comment', ok=False)
            assert 'duplicate' in duplicate['message']
            api('POST', comments + '/hide', {'id': cid}, who=None, ok=False)
            api('POST', comments + '/hide', {'id': cid, 'hideToken': token}, who=None)
            assert counts(article) == (3, 2)

            # Failure after writing the item rolls back its new thread and counters.
            with closing(sqlite3.connect(database)) as db, db:
                db.execute('CREATE TRIGGER reject_native_comment BEFORE INSERT ON comment_notification '
                           "WHEN new.body='rollback this comment' BEGIN SELECT raise(IGNORE); END")
            post(second, 'rollback this comment', ok=False)
            with closing(sqlite3.connect(database)) as db, db:
                assert not db.execute('SELECT 1 FROM comment_thread WHERE content_id=?', (second,)).fetchone()
                assert not db.execute('SELECT 1 FROM comment_item WHERE content_id=?', (second,)).fetchone()
                db.execute('DROP TRIGGER reject_native_comment')
            api('POST', moderate + '/delete', {'id': cid})
            assert counts(article) == (2, 2)

            # Count hidden IDs once, even after the same comment is deleted.
            with closing(sqlite3.connect(database)) as db, db:
                db.execute("INSERT INTO comment_audit_log(comment_id,action) VALUES(?,'hide')", (cid,))
            stats = api('GET', moderate + '/moderation-stats')['data']
            assert (stats['pendingCount'], stats['approvedCount'], stats['rejectedCount']) == (0, 2, 0)
            assert (stats['totalCount'], stats['hiddenCount'], stats['deletedCount']) == (3, 1, 1)

            member = 'native_comment_member'
            assert request(port, 'POST', '/api/v1/register', {'username': member, 'password': PASSWORD})[0] == 201
            status, member_headers, _ = request(port, 'POST', '/api/v1/login', {'identifier': member, 'password': PASSWORD})
            assert status == 200
            member_cookie = member_headers['Set-Cookie'].split(';')[0]
            own = post(second, 'Member-owned submission', who=member_cookie)
            assert 'hideToken' not in own
            api('POST', comments + '/hide', {'id': own['id']}, who=None, ok=False)
            api('POST', comments + '/hide', {'id': own['id']}, who=member_cookie)

            api('POST', admin + '/access/rule/save', {'contentId': article, 'accessMode': 'private', 'status': 1})
            for route in ('count', 'list'):
                api('GET', comments + f'/{route}?contentId={article}', who=None, ok=False)
            post(article, 'Invisible target', ok=False)
            assert request(port, 'GET', page + f'?id={article}')[0] == 403
            assert api('GET', admin + f'/get?id={article}')['data']['commentCount'] == 2

            custom = folder / 'custom/detail.html'
            custom.parent.mkdir(exist_ok=True)
            custom.write_text('<h1>{{$content.title}}</h1>', encoding='utf-8')
            model['capabilities'][0]['config']['moderation'] = 'auto'
            build('native-core')
            api('POST', '/admin/plugin/reload', {'name': xid})
            assert 'Comment_DetailData(' not in (folder / 'generated/detail.inc').read_text(encoding='utf-8')
            assert request(port, 'GET', page + f'?id={second}')[2] == b'<h1>Second article</h1>'
            approved = post(second, 'Automatically approved')
            assert approved['status'] == 1 and counts(second) == (2, 1)
            assert [item['id'] for item in read(second)['data']] == [approved['id']]
            api('POST', admin + '/delete', {'id': second})
            read(second, ok=False)
            # Keep full filters even when a suffix extends past the initial query buffer.
            with closing(sqlite3.connect(database)) as db:
                filters = {'authorName': 'a' * 127 + '中文', 'body': 'b' * 159 + '正文', 'ip': 'i' * 80}
                with db:
                    db.execute('INSERT INTO comment_item(author_name,body,ip) VALUES(?,?,?)', tuple(filters.values()))
                queue = moderate + '/moderation-queue?' + urlencode(filters)
                result = api('GET', queue)
                assert len(result['data']) == 1 and all(result[k + 'Filter'] == v for k, v in filters.items())
                assert not api('GET', queue + 'x')['data']
                # Equal timestamps must still return newest IDs first, with and without a filter.
                tie = 't' * 64
                for table, route, key in [('comment_audit_log', 'audit-log', 'action'),
                                          ('comment_notification', 'notification', 'event')]:
                    with db:
                        db.executemany(f'INSERT INTO {table}(comment_id,{key},create_time) VALUES(?,?,?)',
                                       [(i, tie, 10**14) for i in (11, 12, 11)])
                    path = moderate + '/' + route + '/list?limit=2'
                    for query, expected in [('', [11, 12]), ('&' + key + '=' + tie, [11, 12]), ('&commentId=11', [11, 11])]:
                        rows = api('GET', path + query)['data']
                        assert [row['commentId'] for row in rows] == expected and rows[0]['id'] > rows[1]['id']
                    assert not api('GET', path + '&' + key + '=' + tie + 'x')['data']
            # A deep imported chain can exceed the tree limit after the flat list was prepared.
            imported = add('Imported replies')
            start = 2**33
            with closing(sqlite3.connect(database)) as db, db:
                db.executemany('INSERT INTO comment_item(id,content_id,parent_id,status) VALUES(?,?,?,1)',
                               [(start+i, imported, start+i-1 if i else 0) for i in range(128)])
            status, _, raw = request(port, 'GET', comments + f'/list?contentId={imported}')
            assert status == 500 and json.loads(raw) == dict(result=False, message='could not read comments')
            recovered = read(f'{imported}&limit=2')
            assert recovered['tree'][0]['children'][0]['id'] == start+1
            assert all('children' not in item for item in recovered['data'])
            # An imported reply can sort before its parent, or lose that parent at the page boundary.
            with closing(sqlite3.connect(database)) as db, db:
                db.execute('UPDATE comment_item SET create_time=-1 WHERE id=?', (start+1,))
            assert read(f'{imported}&limit=1')['tree'] == []
            mixed = read(f'{imported}&limit=2')
            assert mixed['data'][0]['id'] == start+1 and mixed['tree'][0]['children'][0]['id'] == start+1

            # Imported SQLite text may contain NUL. Display and score the same complete bytes.
            name, text = 'Guest\0中文', '\0https://example.test/ BAD-test-PHRASE'
            with closing(sqlite3.connect(database)) as db, db:
                db.execute('UPDATE comment_item SET author_name=?,body=? WHERE id=?', (name, text, start))
                db.execute('INSERT INTO comment_item(content_id,author_name,body) VALUES(?,?,?)', (imported, name, text))
                db.execute('INSERT INTO comment_notification(comment_id,body) VALUES(?,?)', (start, text))
            mixed = read(f'{imported}&limit=2')
            assert mixed['data'][1]['authorName'] == name and mixed['tree'][0]['body'] == text
            row = api('GET', moderate + f'/moderation-queue?contentId={imported}')['data'][0]
            assert (row['body'], row['bodyLength'], row['linkCount'], row['riskScore']) == (text, len(text.encode()), 1, 70)
            assert api('GET', moderate + '/moderation-stats')['data']['riskStats'][3]['count'] >= 1
            assert api('GET', moderate + f'/notification/list?commentId={start}')['data'][0]['body'] == text
    except Exception:
        log = site / 'mainline-recovery.log'
        if log.exists():
            print(log.read_text(encoding='utf-8', errors='replace')[-6800:])
        raise

    print('native comment upgrade, typed counters, SSR, moderation, access and transaction rollback passed')


if __name__ == '__main__':
    main()
