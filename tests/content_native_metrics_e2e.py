"""Upgrade real like/view data, then exercise both native packages together."""

from contextlib import closing
import json
import sqlite3
from urllib.parse import urlencode

from mainline_recovery_e2e import server, spare_port
from smoke import CONTENT_COMPAT_PACK, PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.native_metrics'
    folder = site / 'plugin' / xid
    database = site / 'data/db/plugin' / xid / 'plugin.db'
    admin = f'/admin/api/plugin/{xid}'
    public = f'/api/plugin/{xid}'
    model = {'xid': xid, 'title': 'Metrics', 'fields': [{'name': 'title', 'type': 'text'}],
             'capabilities': [{'key': 'content.like', 'config': {'dedup': 'cookie', 'maxAdminListRows': 8}},
                              {'key': 'content.view-stat', 'config': {'maxRankRows': 3, 'maxAdminListRows': 8}},
                              {'key': 'content.access'}, {'key': 'content.comment'}, {'key': CONTENT_COMPAT_PACK}]}

    try:
        with server(site, port):
            _, headers, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
            cookie = headers['Set-Cookie'].split(';')[0]

            def api(method, path, data=None, *, who=cookie, ok=True):
                status, _, raw = request(port, method, path, data, who)
                result = json.loads(raw)
                assert status == 200 and result['result'] is ok, (path, status, result)
                return result

            def build(engine):
                api('POST', '/admin/content/save', model)
                api('POST', '/admin/content/generate', {'xid': xid})
                manifest = json.loads((folder / 'plugin.json').read_bytes())
                assert manifest['runtime']['contentEngine'] == engine
                return manifest

            def create(title, draft=False):
                return api('POST', admin + '/save', {'isDraft': draft, 'data': {'title': title}})['id']

            def like(id_, actor='visitor_old', operation='create', *, who=None, ok=True, **extra):
                return api('POST', public + '/like/' + operation, {'contentId': id_, 'cookieKey': actor, **extra}, who=who, ok=ok)

            def record(id_, visitor='visitor_old', *, who=None, ok=True):
                return api('POST', public + '/view/record', {'contentId': id_, 'visitorKey': visitor}, who=who, ok=ok)

            def stats(id_, kind, **other):
                return api('GET', public + '/' + kind + '/status?' + urlencode({'contentId': id_, **other}), who=None)

            def listed(kind, id_, who=cookie):
                return api('GET', admin + '/' + kind + '?contentId=' + str(id_), who=who)['data']

            build('managed-compat')
            api('POST', '/admin/plugin/enable', {'name': xid})
            article, private, second, draft = create('Public'), create('Private'), create('Second'), create('Draft', draft=True)
            like(article)
            previous = listed('like/list', article)[0]['id']
            assert record(article)['unique']
            assert not record(article)['unique']
            for n in range(4):
                assert record(private, f'visitor_{n}')['unique']
            # In compatibility mode a skipped or rejected daily write must roll back the whole visit.
            for rejection in ("IGNORE", "ABORT,'test'"):
                with closing(sqlite3.connect(database)) as db, db:
                    db.execute(f'CREATE TRIGGER skip_daily BEFORE INSERT ON view_daily_stat '
                               f'WHEN new.content_id={second} BEGIN SELECT RAISE({rejection}); END')
                record(second, ok=False)
                with closing(sqlite3.connect(database)) as db, db:
                    db.execute('DROP TRIGGER skip_daily')
                    for table in ('view_log', 'view_counter', 'view_daily_stat'):
                        assert not db.execute(f'SELECT 1 FROM {table} WHERE content_id=?', (second,)).fetchone()
            with closing(sqlite3.connect(database)) as db, db:
                db.execute('UPDATE view_counter SET view_count=2147483647 WHERE content_id=?', (private,))
            assert record(private, 'counter_boundary')['unique']
            assert stats(private, 'view')['viewCount'] == 2147483648
            assert api('GET', public + '/view/rank?limit=1', who=None)['data'][0]['viewCount'] == 2147483648
            # Regeneration alone must not replace the active instance settings.
            rank = public + '/view/rank?limit=100'
            model['capabilities'][1]['config']['maxRankRows'] = 2
            build('managed-compat')
            assert api('GET', rank, who=None)['limit'] == 3
            api('POST', '/admin/plugin/reload', {'name': xid})
            assert api('GET', rank, who=None)['limit'] == 2
            model['capabilities'][1]['config']['maxRankRows'] = 3
            api('POST', admin + '/access/rule/save', {'contentId': private, 'accessMode': 'private', 'status': 1})
            visible = api('GET', public + '/view/rank?limit=1', who=None)['data']
            assert [row['contentId'] for row in visible] == [article]
            with closing(sqlite3.connect(database)) as db, db:
                db.execute('UPDATE like_counter SET like_count=999 WHERE content_id=?', (article,))
                buckets = {int(row[0]) for row in db.execute('SELECT stat_date FROM view_daily_stat WHERE content_id=?', (article,))}
                days = {row[0] // 86400000 * 1000 for row in db.execute(
                    'SELECT create_time FROM view_log WHERE content_id=?', (article,))}
                assert buckets and buckets == days
                bucket = min(buckets)
                extra = next(day for day in range(bucket // 1000 * 1000, bucket // 1000 * 1000 + 1000) if day not in buckets)
                db.execute('INSERT INTO view_daily_stat(content_id,stat_date,view_count,unique_view_count) VALUES(?,?,3,2)', (article, str(extra)))

            with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
                grants = [row[0] for row in db.execute('SELECT id FROM auth WHERE plugin_xid=? AND name IN (?,?) AND isDelete=0',
                         (xid, xid + '.like.view', xid + '.view_stat.view'))]
                assert len(grants) == 2
                db.execute("UPDATE role SET authList=? WHERE name='smoke-denied'", (json.dumps(grants),))
            _, moderation, _ = request(port, 'POST', '/admin/login',
                {'username': USER + '_denied', 'password': client_hash(USER + '_denied', PASSWORD)})
            moderator = moderation['Set-Cookie'].split(';')[0]

            model['capabilities'].pop()
            manifest = build('native-core')
            assert 'generated/packs/content.like/native/like.c' in manifest['build']['sources']
            assert 'generated/packs/content.view-stat/native/view_public.c' in manifest['build']['sources']
            api('POST', '/admin/plugin/reload', {'name': xid})
            assert listed('like/list', article, moderator)[0]['id'] == previous
            assert len(listed('view/log/list', article, moderator)) == 2
            with closing(sqlite3.connect(database)) as db:
                assert not db.execute('PRAGMA index_info(idx_view_daily_date)').fetchall()
                assert db.execute('PRAGMA index_info(idx_view_daily_order)').fetchall()
            assert request(port, 'GET', admin + '/list', cookie=moderator)[0] == 403

            detail = api('GET', public + f'/detail?id={article}', who=None)['data']
            assert (detail['likeCount'], detail['viewCount'], detail['uniqueViewCount'], detail['commentCount']) == (1, 2, 1, 0)
            listing = {row['id']: row for row in api('GET', public + '/list', who=None)['data']}
            assert listing[article]['likeCount'] == 1 and listing[article]['viewCount'] == 2 and private not in listing
            html = request(port, 'GET', f'/plugin/{xid}/detail?id={article}')[2]
            for component in (b'id="content-like"', b'id="content-view-stat"', b'id="comments"'):
                assert component in html
            assert f'managed_public_visitor_{xid}'.encode() in html
            assert request(port, 'GET', f'/admin/view/plugin/{xid}/pack/content_like', cookie=cookie)[0] == 200
            assert request(port, 'GET', f'/admin/view/plugin/{xid}/pack/content_view_stat', cookie=cookie)[0] == 200
            assert stats(article, 'like', cookieKey='visitor_old')['liked']
            assert api('GET', public + '/view/rank?limit=1', who=None)['data'][0]['contentId'] == article
            assert len(api('GET', public + '/view/rank?limit=100', who=None)['data']) == 1
            assert api('GET', public + '/view/rank?limit=100', who=None)['limit'] == 3

            daily = [row for row in listed('view/daily/list', article) if row['contentId'] == article]
            assert len(daily) == 1 and '-' in daily[0]['statDate'] and daily[0]['viewCount'] == 5 and daily[0]['uniqueViewCount'] == 3
            assert not record(article)['unique']
            with closing(sqlite3.connect(database)) as db, db:
                db.execute("UPDATE view_log SET create_time=100 WHERE content_id=? AND visitor_key='visitor_old'", (article,))
                db.execute("CREATE TRIGGER reject_view_task BEFORE INSERT ON content_background_task WHEN new.task_type='view.clean' "
                           'BEGIN SELECT raise(IGNORE); END')
            api('POST', admin + '/view/task/clean', {'keepDays': 1, 'limit': 1}, ok=False)
            assert len(listed('view/log/list', article)) == 3
            with closing(sqlite3.connect(database)) as db, db:
                db.execute('DROP TRIGGER reject_view_task')
            result = api('POST', admin + '/view/task/clean', {'keepDays': 1, 'limit': 1})
            assert result['processed'] == 1 and len(listed('view/log/list', article)) == 2
            assert api('GET', admin + f'/task/detail?id={result["taskId"]}')['rows'][0]['taskType'] == 'view.clean'
            assert not record(article)['unique']
            with closing(sqlite3.connect(database)) as db, db:
                db.execute('INSERT INTO view_daily_stat(content_id,stat_date,view_count,unique_view_count) VALUES(?,?,1,0)', (article, str(extra)))
            assert api('POST', admin + '/view/task/aggregate', {})['processed'] == 1
            assert api('POST', admin + '/view/task/aggregate', {})['processed'] == 0
            like(article)
            assert listed('like/list', article)[0]['id'] == previous and stats(article, 'like')['likeCount'] == 1
            assert like(article, operation='cancel')['changed']
            assert not like(article, operation='cancel')['changed']
            api('POST', admin + '/like/status', {'id': previous, 'status': 1})
            assert stats(article, 'like', cookieKey='visitor_old')['liked']
            assert api('GET', admin + '/like/stats')['data']['totalLikes'] == 1

            with closing(sqlite3.connect(database)) as db, db:
                db.execute(f'CREATE TRIGGER reject_like_counter BEFORE INSERT ON like_counter WHEN new.content_id={second} '
                           'BEGIN SELECT raise(IGNORE); END')
                db.execute(f'CREATE TRIGGER reject_daily BEFORE INSERT ON view_daily_stat WHEN new.content_id={second} '
                           'BEGIN SELECT raise(IGNORE); END')
            like(second, ok=False)
            record(second, ok=False)
            with closing(sqlite3.connect(database)) as db, db:
                for table in ('like_record', 'view_log', 'view_visitor', 'view_counter'):
                    assert not db.execute(f'SELECT 1 FROM {table} WHERE content_id=?', (second,)).fetchone()
                db.execute('DROP TRIGGER reject_like_counter')
                db.execute('DROP TRIGGER reject_daily')
            for id_ in (private, draft, 999999):
                record(id_, ok=False)
                like(id_, ok=False)
                api('GET', public + f'/view/detail?contentId={id_}', who=None, ok=False)
            assert request(port, 'GET', admin + '/view/stats')[0] == 302
            assert api('POST', public + '/like/create', b' ' * 9000, who=None, ok=False)['message'].endswith('too large')
            assert 'invalid' in like(article, 'x' * 129, ok=False)['message']

            model['capabilities'][0]['config'].update({'dedup': 'member', 'allowGuest': False})
            model['capabilities'][1]['config']['uniqueWindowSeconds'] = 30
            build('native-core')
            api('POST', '/admin/plugin/reload', {'name': xid})
            assert not record(article)['unique']
            with closing(sqlite3.connect(database)) as db, db:
                db.execute("UPDATE view_visitor SET last_view_time=last_view_time-31000 WHERE content_id=? AND visitor_key='visitor_old'", (article,))
            assert record(article)['unique']
            assert not record(article)['unique']
            like(second, actorId='123', ok=False)
            member = 'native_metrics_member'
            status, _, data = request(port, 'POST', '/api/v1/register', {'username': member, 'password': PASSWORD})
            assert status == 201
            member_id = str(json.loads(data)['data']['id'])
            status, member_headers, _ = request(port, 'POST', '/api/v1/login', {'identifier': member, 'password': PASSWORD})
            assert status == 200
            member_cookie = member_headers['Set-Cookie'].split(';')[0]
            like(second, who=member_cookie, actorId='123')
            like(second, who=member_cookie, actorId='456')
            records = listed('like/list', second)
            assert len(records) == 1 and records[0]['actorKey'] == records[0]['actorId'] == member_id

            model['capabilities'][1]['config'].update({'enableViewLog': False, 'rankEnabled': False})
            model['capabilities'][0]['config'].update({'dedup': 'ip', 'allowGuest': True})
            build('native-core')
            api('POST', '/admin/plugin/reload', {'name': xid})
            assert not record(second)['unique']
            assert listed('view/log/list', second) == [] and stats(second, 'view')['viewCount'] == 1
            api('GET', public + '/view/rank', who=None, ok=False)
            like(second, ip='192.0.2.1')
            like(second, ip='192.0.2.2')
            records = listed('like/list', second)
            assert len(records) == 2 and all(row['ip'] == '127.0.0.1' for row in records)

            model['capabilities'][1]['config'].update({'enableViewLog': True, 'rankEnabled': True, 'uniqueWindowSeconds': 30})
            model['capabilities'].append({'key': CONTENT_COMPAT_PACK})
            build('managed-compat')
            api('POST', '/admin/plugin/reload', {'name': xid})
            assert record(second, 'visitor_during_compat')['unique']
            with closing(sqlite3.connect(database)) as db, db:
                db.execute('UPDATE view_log SET create_time=create_time-1000 WHERE content_id=?', (second,))
            assert not record(second, 'visitor_during_compat')['unique']
            model['capabilities'][1]['config']['uniqueWindowSeconds'] = 0
            model['capabilities'].pop()
            build('native-core')
            api('POST', '/admin/plugin/reload', {'name': xid})
            assert not record(second, 'visitor_during_compat')['unique']
            with closing(sqlite3.connect(database)) as db:
                assert not db.execute('PRAGMA index_info(idx_view_daily_date)').fetchall()
            assert stats(second, 'view')['viewCount'] == 4
            assert all('-' in row['statDate'] for row in listed('view/daily/list', second))

            for name, route in (('content.like', 'like/status'), ('content.view-stat', 'view/status')):
                standalone = 'qa.' + name[8:].replace('-', '_')
                api('POST', '/admin/content/save', {'xid': standalone, 'title': name, 'fields': [{'name': 'title', 'type': 'text'}],
                                                    'capabilities': [{'key': name}]})
                api('POST', '/admin/content/generate', {'xid': standalone})
                entry = json.loads((site / 'plugin' / standalone / 'plugin.json').read_bytes())
                assert entry['runtime']['contentEngine'] == 'native-core'
                api('POST', '/admin/plugin/enable', {'name': standalone})
                id_ = api('POST', f'/admin/api/plugin/{standalone}/save', {'data': {'title': 'Standalone'}})['id']
                api('GET', f'/api/plugin/{standalone}/{route}?contentId={id_}', who=None)
    except Exception:
        log = site / 'mainline-recovery.log'
        if log.exists():
            print(log.read_text(encoding='utf-8', errors='replace')[-7200:])
        raise

    print('native like/view upgrade, typed counters, visibility, dedup, task and transaction rollback passed')


if __name__ == '__main__':
    main()
