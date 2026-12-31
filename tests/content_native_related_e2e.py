"""Upgrade legacy recommendations and test native rules, permissions and rollback."""

from contextlib import closing
import json
import sqlite3
from urllib.parse import urlencode

from mainline_recovery_e2e import server, spare_port
from smoke import CONTENT_COMPAT_PACK, PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.native_related'
    folder = site / 'plugin' / xid
    db_path = site / 'data/db/plugin' / xid / 'plugin.db'
    admin, public = f'/admin/api/plugin/{xid}', f'/api/plugin/{xid}'
    workbench = f'/admin/view/plugin/{xid}/pack/content_related'
    model = {'xid': xid, 'title': 'Related upgrade',
             'fields': [{'name': 'title', 'type': 'text'}, {'name': 'score', 'type': 'integer'}],
             'capabilities': [
                 {'key': 'content.related', 'config': {'ruleLimit': 2, 'publishRefreshLimit': 2, 'maxPublicRelated': 1,
                                                       'maxRebuildSources': 1, 'categoryWeight': 11, 'tagWeight': 13,
                                                       'topicWeight': 5}},
                 {'key': 'content.category'}, {'key': 'content.tag'}, {'key': 'content.topic'},
                 {'key': 'content.access'}, {'key': 'content.audit-log'}, {'key': CONTENT_COMPAT_PACK}]}

    def all_relations():
        with closing(sqlite3.connect(db_path)) as db:
            return db.execute('SELECT * FROM content_related ORDER BY id').fetchall()

    try:
        with server(site, port):
            def login(user):
                _, headers, raw = request(port, 'POST', '/admin/login',
                    {'username': user, 'password': client_hash(user, PASSWORD)})
                assert json.loads(raw)['result'], raw
                return headers['Set-Cookie'].split(';')[0]

            cookie = login(USER)

            def api(method, path, body=None, *, who=cookie, ok=True):
                status, _, raw = request(port, method, path, body, who)
                data = json.loads(raw)
                assert status == 200 and data['result'] is ok, (path, status, data)
                return data

            def build(engine):
                api('POST', '/admin/content/save', model)
                api('POST', '/admin/content/generate', {'xid': xid})
                manifest = json.loads((folder / 'plugin.json').read_bytes())
                assert manifest['runtime']['contentEngine'] == engine
                return manifest

            def term(kind, label):
                return api('POST', admin + f'/{kind}/save',
                    {'name' if kind == 'tag' else 'title': label, 'slug': label.lower(), 'status': 1})['id']

            def article(title, category, item_id=0, draft=False, ok=True):
                return api('POST', admin + '/save',
                    {'id': item_id, 'categoryId': category, 'isDraft': draft, 'data': {'title': title, 'score': 7}}, ok=ok)

            def relations(source, kind):
                return api('GET', admin + f'/related/list?sourceContentId={source}&relationType={kind}')['data']

            def relate(source, target, weight, status=1):
                return api('POST', admin + '/related/save',
                    {'sourceContentId': source, 'relatedContentId': target, 'weight': weight, 'status': status})

            build('managed-compat')
            api('POST', '/admin/plugin/enable', {'name': xid})
            a, b = term('category', 'Local'), term('category', 'Other')
            source = article('Source story', a)['id']
            peer = article('Peer story', a)['id']
            visible = article('Visible target', a)['id']
            private = article('Hidden target', a)['id']
            draft = article('Draft target', a, draft=True)['id']
            outside = article('Other story', b)['id']
            tag = term('tag', 'Shared')
            topic = term('topic', 'Featured')
            for item in (source, peer):
                api('POST', admin + '/tag/bind', {'contentId': item, 'tagIds': [tag]})
            api('POST', admin + '/topic/bind', {'topicId': topic, 'contentIds': [source, peer]})
            for target, weight in ((visible, 500), (private, 600), (draft, 700)):
                relate(source, target, weight)
            api('POST', admin + '/access/rule/save', {'contentId': private, 'accessMode': 'private', 'status': 1})
            old_rows = {row['relatedContentId']: row['id'] for row in relations(source, 'manual')}
            assert len(old_rows) == 3

            def check_targets():
                published = api('GET', public + f'/related/list?contentId={source}', who=None)
                assert published['maxPublicRelated'] == 1
                assert [(row['id'], row['data']['score'], row['weight'], row['relationType']) for row in
                        published['data']] == [(visible, 7, 500, 'manual')]
                assert published['data'][0].get('slug') != 'manual'
                detail = api('GET', public + f'/detail?id={source}', who=None)['data']
                assert detail['relatedList'] == published['data']
                admin_detail = api('GET', admin + f'/get?id={source}')['data']
                assert [row['id'] for row in admin_detail['relatedList']] == [private]
                api('GET', public + f'/related/list?id={private}', who=None, ok=False)

            def reject_bad_scope():
                before = all_relations()
                for bad in (str(source), -1, 1.5, True, None):
                    api('POST', admin + '/related/rebuild', {'contentId': bad}, ok=False)
                for path in ('rule/preview', 'rebuild'):
                    for body in (b'{', {'limit': -1}, {'contentId': source, 'limit': '1'}, {'contentId': source, 'limit': 1.5}):
                        api('POST', admin + '/related/' + path, body, ok=False)
                assert all_relations() == before

            reject_bad_scope()
            rebuild = admin + '/related/rebuild'
            before = all_relations()
            for table, condition in (('content_related', "NEW.relation_type='rule'"),
                                     ('content_audit_log', "NEW.action='related.rebuild'")):
                with closing(sqlite3.connect(db_path)) as db, db:
                    db.execute(f"CREATE TRIGGER skip BEFORE INSERT ON {table} WHEN {condition} BEGIN SELECT RAISE(IGNORE); END")
                api('POST', rebuild, {'contentId': source}, ok=False)
                assert all_relations() == before
                with closing(sqlite3.connect(db_path)) as db, db:
                    db.execute('DROP TRIGGER skip')
            assert api('POST', rebuild, {'contentId': source})['created'] == 1
            check_targets()
            preview = api('POST', admin + '/related/rule/preview', {'contentId': source, 'limit': 2})
            assert preview['candidateCount'] == 1 and preview['candidates'][0]['relatedContentId'] == peer
            kept = relations(source, 'rule')
            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute('UPDATE content_item SET update_time=update_time+10000000 WHERE id=?', (outside,))
            assert api('POST', rebuild, {})['sources'] == 1
            assert kept and relations(source, 'rule') == kept
            with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
                view_auth = db.execute('SELECT id FROM auth WHERE plugin_xid=? AND name=? AND isDelete=0',
                    (xid, xid + '.related.view')).fetchone()[0]
                db.execute("UPDATE role SET authList=? WHERE name='smoke-denied'", (json.dumps([1, view_auth]),))
            observer = login(USER + '_denied')
            assert request(port, 'GET', workbench, cookie=observer)[0] == 200
            api('GET', admin + '/related/stats', who=observer)

            model['capabilities'].pop()
            manifest = build('native-core')
            package = 'generated/packs/content.related/native'
            assert {f'{package}/related_{part}.c' for part in ('store', 'rule', 'routes')} <= set(manifest['build']['sources'])
            assert all((folder / package / name).is_file() for name in ('related.h', 'related_internal.h', 'indexes.sql', 'admin_order.sql'))
            api('POST', '/admin/plugin/reload', {'name': xid})
            status, _, panel = request(port, 'GET', workbench, cookie=observer)
            assert status == 200 and b'/related' in panel
            assert request(port, 'GET', admin + '/related/list')[0] == 302
            stats = api('GET', admin + '/related/stats', who=observer)['data']
            assert stats['manualCount'] == 3 and stats['ruleConfig']['tagWeight'] == 13
            assert {row['relatedContentId']: row['id'] for row in relations(source, 'manual')} == old_rows

            before = all_relations()
            pair = {'sourceContentId': source, 'relatedContentId': visible, 'weight': 27, 'status': 1}
            for invalid in ({'relationType': '\0alias'}, {'relationType': False}, {'id': str(old_rows[visible])},
                            {'id': -1}, {'weight': 1.5}, {'status': True}):
                api('POST', admin + '/related/save', {**pair, **invalid}, ok=False)
            assert all_relations() == before

            check_targets()
            status, _, html = request(port, 'GET', f'/plugin/{xid}/detail?id={source}')
            assert status == 200 and b'Hidden target' not in html and b'Draft target' not in html
            assert f'<a href="?id={visible}">Visible target</a>'.encode() in html, html[-1800:]

            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute("UPDATE content_related SET update_time=64000000000000 WHERE relation_type='manual'")
            newest = api('GET', admin + f'/related/list?sourceContentId={source}&relationType=manual&limit=2')
            assert [r['id'] for r in newest['data']] == sorted(old_rows.values(), reverse=True)[:2]
            for query, expected in (({'relatedContentId': visible}, [old_rows[visible]]),
                                    ({'sourceContentId': source, 'relatedContentId': draft, 'status': 1}, [old_rows[draft]]),
                                    ({'sourceContentId': peer, 'relatedContentId': visible}, [])):
                found = api('GET', admin + '/related/list?' + urlencode(query))
                assert [r['id'] for r in found['data'] if r['relationType'] == 'manual'] == expected

            before_preview = all_relations()
            preview = api('POST', admin + '/related/rule/preview', {'contentId': source})
            assert not preview['writesData'] and preview['candidateCount'] == 1 and preview['limit'] == 2, preview
            candidate = preview['candidates'][0]
            assert [candidate[key] for key in ('relatedContentId', 'rank', 'categoryScore', 'sharedTagCount',
                    'sharedTopicCount', 'weight')] == [peer, 1, 22, 1, 1, 40], preview
            reject_bad_scope()
            assert all_relations() == before_preview
            assert api('POST', admin + '/related/rebuild', {'contentId': source})['created'] == 1
            active = relations(source, 'rule')
            assert [(row['relatedContentId'], row['weight']) for row in active] == [(peer, 40)], active

            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute('UPDATE content_item SET update_time=update_time+10000000 WHERE id=?', (outside,))
            assert api('POST', admin + '/related/rebuild', {})['sources'] == 1
            assert relations(source, 'rule') == active
            assert relate(source, visible, 450)['id'] == old_rows[visible]
            assert relate(source, visible, 450, status=0)['id'] == old_rows[visible]
            api('POST', admin + '/related/delete', {'id': old_rows[visible]})
            stats = api('GET', admin + '/related/stats')['data']
            assert stats['manualCount'] == 2 and stats['ruleCount'] > 0
            assert stats['totalCount'] == stats['manualCount'] + stats['ruleCount']
            assert old_rows[visible] not in [row['id'] for row in relations(source, 'manual')]

            before_failed_save = all_relations()
            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute('CREATE TRIGGER reject_related_rule BEFORE INSERT ON content_related '
                           f"WHEN new.relation_type='rule' AND new.source_content_id={source} "
                           'BEGIN SELECT raise(IGNORE); END')
            article('Rejected title', a, item_id=source, ok=False)
            assert all_relations() == before_failed_save
            assert api('GET', admin + f'/get?id={source}')['data']['title'] == 'Source story'
            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute('DROP TRIGGER reject_related_rule')

            article('Moved story', b, item_id=source)
            assert [row['relatedContentId'] for row in relations(source, 'rule')] == [outside]
            assert not [row for row in relations(peer, 'rule') if row['relatedContentId'] == source]
            incoming = relate(outside, source, 25)['id']
            before_failed_delete = all_relations()
            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute('CREATE TRIGGER reject_related_delete BEFORE UPDATE OF delete_time ON content_related '
                           f'WHEN old.id={incoming} BEGIN SELECT raise(IGNORE); END')
            api('POST', admin + '/delete', {'id': source}, ok=False)
            assert all_relations() == before_failed_delete
            assert api('GET', admin + f'/get?id={source}')['data']['title'] == 'Moved story'
            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute('DROP TRIGGER reject_related_delete')
            api('POST', admin + '/delete', {'id': source})
            with closing(sqlite3.connect(db_path)) as db:
                assert db.execute('SELECT count(*) FROM content_related WHERE delete_time=0 '
                                  'AND (source_content_id=? OR related_content_id=?)', (source, source)).fetchone() == (0,)
            api('GET', public + f'/related/list?id={source}', who=None, ok=False)

            standalone = 'qa.related_only'
            api('POST', '/admin/content/save', {'xid': standalone, 'title': 'Related only',
                'fields': [{'name': 'title', 'type': 'text'}], 'capabilities': [{'key': 'content.related'}]})
            api('POST', '/admin/content/generate', {'xid': standalone})
            api('POST', '/admin/plugin/enable', {'name': standalone})
            root = f'/admin/api/plugin/{standalone}'
            totals = ('totalCount', 'enabledCount', 'disabledCount', 'manualCount', 'ruleCount', 'lastUpdateTime')
            stats = api('GET', root + '/related/stats')['data']
            assert [stats[key] for key in totals] == [0] * 6 and not stats['typeStats']
            first, second = (api('POST', root + '/save', {'data': {'title': title}})['id'] for title in ('One', 'Two'))
            status, _, empty = request(port, 'GET', f'/plugin/{standalone}/detail?id={first}')
            assert status == 200 and b'id="related-title"' not in empty
            api('POST', root + '/related/save', {'sourceContentId': first, 'relatedContentId': second, 'status': 1})
            assert not api('POST', root + '/related/rule/preview', {'contentId': first})['candidates']
            assert api('GET', f'/api/plugin/{standalone}/related/list?id={first}', who=None)['data'][0]['id'] == second
            kind = 'a' * 128
            link = api('POST', root + '/related/save', {'sourceContentId': first, 'relatedContentId': second,
                                                       'relationType': kind})['id']
            for value in (kind + 'x', kind[:-1] + '中', kind):
                listing = api('GET', root + '/related/list?' + urlencode({'relationType': value}))
                assert listing['relationTypeFilter'] == value
                assert [r['id'] for r in listing['data']] == ([link] if value == kind else [])
            stats = api('GET', root + '/related/stats')['data']
            assert [stats[key] for key in totals[:-1]] == [2, 1, 1, 1, 0]
            assert stats['lastUpdateTime'] == max(row['lastUpdateTime'] for row in stats['typeStats'])
    except Exception:
        log = site / 'mainline-recovery.log'
        if log.exists():
            print(log.read_text(encoding='utf-8', errors='replace')[-7400:])
        raise

    print('native related upgrade, projections, rules, workbench grants, and transaction rollback passed')


if __name__ == '__main__':
    main()
