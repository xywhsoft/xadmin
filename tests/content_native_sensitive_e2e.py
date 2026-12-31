"""Generate and upgrade the native dictionary with real content and comment writes."""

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
    xid = 'qa.sensitive'
    database = site / 'data/db/plugin' / xid / 'plugin.db'
    folder = site / 'plugin' / xid / 'generated'
    admin, public = f'/admin/api/plugin/{xid}', f'/api/plugin/{xid}'
    config = {'strategy': 'block', 'fields': ['title', 'summary', 'body'], 'matchMode': 'substring',
              'maxWordLength': 32, 'maxHitsPerScan': 2, 'maxRequestBytes': 4096, 'maxCheckBytes': 256,
              'maxImportRows': 5, 'maxCleanupRows': 2, 'maxLogListRows': 50, 'statsRecentDays': 3}
    model = {'xid': xid, 'title': 'Native sensitive dictionary',
             'fields': [{'name': 'title', 'type': 'text'}, {'name': 'summary', 'type': 'text'},
                        {'name': 'status', 'type': 'number', 'storage': {'type': 'integer'}}],
             'policies': {'statusFlow': 'draft-review-published'},
             'capabilities': [{'key': 'content.comment', 'config': {'moderation': 'auto'}},
                              {'key': 'content.audit-log'}, {'key': 'content.sensitive', 'config': config},
                              {'key': CONTENT_COMPAT_PACK}]}

    with server(site, port):
        _, headers, raw = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
        assert json.loads(raw)['result']
        cookie = headers['Set-Cookie'].split(';')[0]

        def api(method, path, data=None, *, who=cookie, ok=True):
            status, _, raw = request(port, method, path, data, who)
            result = json.loads(raw)
            assert status == 200 and result['result'] is ok, (path, status, result)
            return result

        def build(engine):
            api('POST', '/admin/content/save', model)
            api('POST', '/admin/content/generate', {'xid': xid})
            manifest = json.loads((folder.parent / 'plugin.json').read_bytes())
            assert manifest['runtime']['contentEngine'] == engine, manifest
            return manifest

        def regenerate(strategy, mode):
            config.update(strategy=strategy, matchMode=mode)
            build('native-core')
            api('POST', '/admin/plugin/reload', {'name': xid})

        def word(text, *, id=0, scope='all', group='default', level=1, status=1, replacement='', ok=True):
            return api('POST', admin + '/sensitive/word/save', {
                'id': id, 'word': text, 'scope': scope, 'groupKey': group, 'level': level,
                'status': status, 'replacement': replacement,
            }, ok=ok).get('id')

        def check(title='', summary='', *, nested=True, ok=True):
            data = {'title': title, 'summary': summary}
            return api('POST', public + '/sensitive/check', {'data': data} if nested else data, who=None, ok=ok)

        def save(title, *, id=0, summary='', status=2, draft=False, ok=True):
            return api('POST', admin + '/save', {'id': id, 'isDraft': draft, 'data': {
                'title': title, 'summary': summary, 'status': status,
            }}, ok=ok)

        def comment(content, text, *, ok=True):
            return api('POST', public + '/comment/create', {'contentId': content, 'body': text, 'authorName': 'Guest'}, who=None, ok=ok)

        def select(statement, params=()):
            with closing(sqlite3.connect(database)) as db:
                return db.execute(statement, params).fetchall()

        def logs(**filters):
            return api('GET', admin + '/sensitive/log/list?' + urlencode(filters))

        def dictionary(**filters):
            return api('GET', admin + '/pack/list?' + urlencode({'pack': 'content.sensitive', **filters}))

        cleanup_path = admin + '/sensitive/log/cleanup'

        def reject_invalid_cleanup():
            before = select('SELECT * FROM sensitive_hit_log ORDER BY id')
            for body in (b'{', {'limit': -1}, {'beforeTime': 10**17}, {'beforeTime': False},
                         {'keepDays': '30'}, {'keepDays': 2**32 + 1}):
                api('POST', cleanup_path, body, ok=False)
            assert before == select('SELECT * FROM sensitive_hit_log ORDER BY id')

        build('managed-compat')
        api('POST', '/admin/plugin/enable', {'name': xid})
        old_id = word('legacy-key', group='archive', level=4)
        old_check = check('An item containing legacy-key')
        assert old_check['hits'][0]['wordId'] == old_id and old_check['hitCount'] == 1
        now = 62135596800000 + time.time_ns() // 1000000
        with closing(sqlite3.connect(database)) as db, db:
            db.executemany("INSERT INTO sensitive_hit_log(word,create_time) VALUES(?,?)",
                           [('recent', now - 86400000), ('expired', 1)])
        reject_invalid_cleanup()
        assert api('GET', admin + '/sensitive/stats')['data']['recentHitCount'] == 2
        with closing(sqlite3.connect(database)) as db:
            db.execute("CREATE TRIGGER reject_cleanup BEFORE INSERT ON content_audit_log BEGIN SELECT RAISE(ABORT,'stop'); END")
            api('POST', cleanup_path, {'keepDays': 30}, ok=False)
            assert select("SELECT word FROM sensitive_hit_log WHERE word='expired'")
            db.execute('DROP TRIGGER reject_cleanup')
        assert api('POST', cleanup_path, {'keepDays': 30})['deleted'] == 1
        assert select("SELECT word FROM sensitive_hit_log WHERE word IN ('recent','expired')") == [('recent',)]
        old_logs = select('SELECT * FROM sensitive_hit_log ORDER BY id')
        model['capabilities'].pop()
        manifest = build('native-core')
        bundle = folder / 'packs/content.sensitive/native'
        for name in ('sensitive.h', 'sensitive_internal.h', 'sensitive_match.c', 'sensitive_store.c',
                     'sensitive_policy.c', 'sensitive_admin.c', 'log_index.sql'):
            assert (bundle / name).exists(), name
            if name.endswith('.c'):
                assert f'generated/packs/content.sensitive/native/{name}' in manifest['build']['sources']
        entry = (folder / 'main.c').read_text('utf-8')
        assert '#include "packs/content.sensitive/native/sensitive.h"' in entry and 'SELECT id,word,level' not in entry
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert select('SELECT * FROM sensitive_hit_log ORDER BY id') == old_logs
        assert dictionary(groupKey='archive', status=1)['data'][0]['id'] == old_id
        assert check('legacy-key', nested=False)['hits'][0]['wordId'] == old_id
        assert request(port, 'GET', admin + '/sensitive/stats')[0] == 302
        view = f'/admin/view/plugin/{xid}/pack/content_sensitive'
        assert b'data-sensitive-panel' in request(port, 'GET', view, cookie=cookie)[2]
        url = f'/plugin-static/{xid}/content-packs/content.sensitive/native/workbench.js'
        assert b'word/import' in request(port, 'GET', url)[2]

        a = word('hers', group='test', level=2)
        b = word('ers', group='test', level=10)
        word('she', group='test', level=5)
        word('invisible-to-check', scope='comment', level=100)
        result = check('ushers invisible-to-check', 'ers')
        assert [(hit['wordId'], hit['field']) for hit in result['hits']] == [(b, 'title'), (b, 'summary')], result
        result = check('hers')
        assert [hit['wordId'] for hit in result['hits']] == [b, a], result
        word('ers', id=b, level=10, status=0)
        assert [hit['wordId'] for hit in check('hers')['hits']] == [a]
        api('POST', admin + '/sensitive/word/delete', {'id': a})
        assert check('hers')['passed']
        assert dictionary(limit=1)['pageSize'] == 1 and dictionary(page=2, limit=1)['page'] == 2
        assert 'too large' in check('X' * 400, ok=False)['message']
        word('X' * 33, ok=False)

        pending = admin + '/sensitive/word/import'
        imported = ['from-list', {'word': 'legacy-key', 'scope': 'all', 'status': 1},
                    {'word': 'check-only', 'scope': 'check', 'status': 1, 'level': 5, 'group_key': 'checks'},
                    'from-list', '']
        before = dictionary()['count']
        preview = api('POST', pending, {'items': imported})
        assert [row['result'] for row in preview['data']] == ['preview', 'skipped', 'preview', 'skipped', 'skipped'], preview
        assert dictionary()['count'] == before and check('check-only')['passed']
        confirmed = api('POST', pending, {'items': imported, 'confirm': True})
        assert confirmed['confirmed'] and confirmed['insertedCount'] == 2 and confirmed['skippedCount'] == 3
        assert check('check-only')['hitCount'] == 1
        assert save('check-only article')['status'] == 2
        api('POST', pending, {'items': imported + ['too many']}, ok=False)

        with closing(sqlite3.connect(database)) as db, db:
            db.execute("CREATE TRIGGER reject_word BEFORE INSERT ON sensitive_word WHEN new.word='reject-word' "
                       "BEGIN SELECT RAISE(ABORT,'test'); END")
        api('POST', pending, {'items': [{'word': 'never-exposed', 'scope': 'all', 'status': 1}, 'reject-word'],
                              'confirm': True}, ok=False)
        assert check('never-exposed')['passed'] and not select("SELECT id FROM sensitive_word WHERE word='never-exposed'")
        with closing(sqlite3.connect(database)) as db, db:
            db.execute('DROP TRIGGER reject_word')
        # A SQL-only comment projection now shares the WAL reader pool. The
        # old read snapshot stays stable while the new matcher becomes visible.
        with closing(sqlite3.connect(database)) as reader:
            assert reader.execute('PRAGMA journal_mode').fetchone()[0] == 'wal'
            reader.execute('BEGIN')
            before_words = reader.execute('SELECT count(*) FROM sensitive_word').fetchone()
            word('committed-during-read')
            assert reader.execute('SELECT count(*) FROM sensitive_word').fetchone() == before_words
            assert not check('committed-during-read')['passed']
            reader.rollback()
            assert reader.execute('SELECT count(*) FROM sensitive_word').fetchone()[0] == before_words[0] + 1

        # Keep the commit-failure test on a guarded model using the rollback
        # journal. The staged matcher must be discarded on a failed COMMIT.
        guarded = 'qa.sensitive_guarded'
        api('POST', '/admin/content/save', dict(model, xid=guarded,
            capabilities=model['capabilities'] + [{'key': 'content.access'}]))
        api('POST', '/admin/content/generate', {'xid': guarded})
        api('POST', '/admin/plugin/enable', {'name': guarded})
        with closing(sqlite3.connect(site / 'data/db/plugin' / guarded / 'plugin.db')) as reader:
            assert reader.execute('PRAGMA journal_mode').fetchone()[0] == 'delete'
            reader.execute('BEGIN')
            reader.execute('SELECT count(*) FROM sensitive_word').fetchone()
            api('POST', f'/admin/api/plugin/{guarded}/sensitive/word/save',
                {'word': 'commit-blocked', 'scope': 'all', 'level': 1, 'status': 1}, ok=False)
            reader.rollback()
            assert not reader.execute("SELECT id FROM sensitive_word WHERE word='commit-blocked'").fetchall()
        assert api('POST', f'/api/plugin/{guarded}/sensitive/check',
                   {'data': {'title': 'commit-blocked'}}, who=None)['passed']
        assert api('POST', f'/admin/api/plugin/{guarded}/sensitive/word/save',
                   {'word': 'commit-blocked', 'scope': 'all', 'level': 1, 'status': 1})['id']

        before_content = select('SELECT count(*) FROM content_item')[0][0]
        assert 'sensitive word hit' in save('contains legacy-key', ok=False)['message']
        assert select('SELECT count(*) FROM content_item')[0][0] == before_content
        assert logs(targetType='content', word='legacy-key')['data'][0]['targetId'] == 0
        good = save('Public article')['id']
        assert 'sensitive word hit' in comment(good, 'invisible-to-check', ok=False)['message']
        assert logs(targetType='comment', word='invisible-to-check')['data'][0]['targetId'] == 0

        regenerate('mark', 'asciiWord')
        word('bad', replacement='safe')
        assert check('badger _bad xbad')['passed']
        assert check('(bad) bad!')['hitCount'] == 1
        marked = save('A bad title')
        assert marked['status'] == 1 and not marked['isDraft'], marked
        api('GET', public + f'/detail?id={marked["id"]}', who=None, ok=False)
        mark_comment = comment(good, 'a bad remark')
        assert mark_comment['status'] == 0
        assert logs(targetType='comment', targetId=mark_comment['id'], fieldName='body')['data'][0]['word'] == 'bad'
        assert logs(limit=999)['limit'] == 50

        regenerate('replace', 'cjkLoose')
        cjk = word('敏-感', replacement='[过滤]', level=7)
        text = '敏\u200d，感'
        assert check(text)['hits'][0]['wordId'] == cjk
        saved = save('保留 ' + text + ' 与 敏感')['id']
        assert select('SELECT title FROM content_item WHERE id=?', (saved,)) == [('保留 [过滤] 与 [过滤]',)]
        posted = comment(good, '正文 ' + text)
        assert posted['status'] == 1
        assert select('SELECT body FROM comment_item WHERE id=?', (posted['id'],)) == [('正文 [过滤]',)]
        assert logs(targetType='content', targetId=saved, action='hit')['data'][0]['wordId'] == cjk
        word('abc', level=12, replacement='[same-start]')
        word('ab', level=1, replacement='[lower]')
        overlap = save('abc')['id']
        assert select('SELECT title FROM content_item WHERE id=?', (overlap,)) == [('[same-start]',)]
        with closing(sqlite3.connect(database)) as db, db:
            db.execute("CREATE TRIGGER reject_hit BEFORE INSERT ON sensitive_hit_log "
                       "WHEN new.target_type IN('content','comment') BEGIN SELECT RAISE(ABORT,'test'); END")
        rows = select('SELECT count(*) FROM content_item UNION ALL SELECT count(*) FROM comment_item')
        save('回滚 ' + text, ok=False)
        comment(good, '回滚评论 ' + text, ok=False)
        assert select('SELECT count(*) FROM content_item UNION ALL SELECT count(*) FROM comment_item') == rows
        with closing(sqlite3.connect(database)) as db, db:
            db.execute('DROP TRIGGER reject_hit')
            db.executemany("INSERT INTO sensitive_hit_log(word,create_time) VALUES(?,1)", [('old-a',), ('old-b',), ('old-c',)])
        stats = api('GET', admin + '/sensitive/stats')['data']
        assert stats['recentDays'] == 3 and stats['hitLogCount'] - stats['recentHitCount'] >= 3
        assert stats['topWords'] and stats['topGroups'] and 'default' in {x['groupKey'] for x in stats['topGroups']}
        reject_invalid_cleanup()
        cleaned = api('POST', cleanup_path, {'keepDays': 1, 'limit': 999})
        assert cleaned['deleted'] == cleaned['maxCleanupRows'] == 2
        assert len(select('SELECT id FROM sensitive_hit_log WHERE create_time=1')) == 1

        regenerate('log', 'substring')
        logged = save('Still bad')['id']
        assert select('SELECT title FROM content_item WHERE id=?', (logged,)) == [('Still bad',)]
        assert logs(targetType='content', targetId=logged)['data'][0]['word'] == 'bad'

        old = 'qa.sensitive_old'
        api('POST', '/admin/content/save', {'xid': old, 'title': 'Early dictionary schema',
            'fields': [{'name': 'title', 'type': 'text'}],
            'capabilities': [{'key': 'content.sensitive', 'config': {'strategy': 'mark'}}]})
        api('POST', '/admin/content/generate', {'xid': old})
        old_db = site / 'data/db/plugin' / old / 'plugin.db'
        old_db.parent.mkdir(parents=True, exist_ok=True)
        with closing(sqlite3.connect(old_db)) as db, db:
            schema = (ROOT / 'content/capability-pack/content.sensitive/schema.sql').read_text(encoding='utf-8')
            db.executescript(schema.replace("group_key TEXT NOT NULL DEFAULT 'default',\n", ''))
            db.execute("INSERT INTO sensitive_word(word,scope) VALUES('early','all')")
        api('POST', '/admin/plugin/enable', {'name': old})
        early_admin = f'/admin/api/plugin/{old}'
        assert api('GET', early_admin + '/pack/list?pack=content.sensitive')['data'][0]['group_key'] == 'default'
        reviewed = api('POST', early_admin + '/save', {'data': {'title': 'early draft'}})
        assert reviewed['isDraft'] and reviewed['status'] == 0

    print('native sensitive upgrade, dictionary publication, matching, comment moderation and rollback passed')


if __name__ == '__main__':
    main()
