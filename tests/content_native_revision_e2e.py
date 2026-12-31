"""Verify native revision history, typed diffs and coordinated restore."""

from contextlib import closing
import json
import sqlite3
from urllib.parse import urlencode

from mainline_recovery_e2e import server, spare_port
from smoke import CONTENT_COMPAT_PACK, PASSWORD, ROOT, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.native_rev'
    folder = site / 'plugin' / xid
    dbfile = site / 'data/db/plugin' / xid / 'plugin.db'
    admin, public = f'/admin/api/plugin/{xid}', f'/api/plugin/{xid}'
    rev = admin + '/revision'
    model = {'xid': xid, 'title': 'Revision upgrade',
             'policies': {'statusFlow': 'draft-review-published'},
             'fields': [
                 {'name': 'headline', 'type': 'text', 'required': True, 'semantic': {'role': 'title'}},
                 {'name': 'status', 'type': 'number', 'storage': {'type': 'integer'}},
                 {'name': 'score', 'type': 'number', 'storage': {'type': 'integer', 'key': 'points'}},
                 {'name': 'featured', 'type': 'switch', 'storage': {'type': 'boolean'}},
                 {'name': 'edition', 'type': 'select', 'storage': {'type': 'text'},
                  'list': [{'value': 'a', 'label': 'Edition A'}, {'value': 'b', 'label': 'Edition B'}]},
                 {'name': 'moment', 'type': 'datetime', 'storage': {'type': 'integer'}},
                 {'name': 'linkedContentId', 'type': 'number', 'storage': {'type': 'integer'}},
                 {'name': 'content', 'type': 'textarea'},
                 {'name': 'slug', 'type': 'text'},
                 {'name': 'cover_media_id', 'type': 'number', 'storage': {'type': 'integer'}},
                 {'name': 'media_ids', 'type': 'text'},
             ],
             'capabilities': [{'key': 'content.category'}, {'key': 'content.media'}, {'key': 'content.slug'},
                              {'key': 'content.search'}, {'key': 'content.audit-log'}, {'key': 'content.import-export'},
                              {'key': 'content.revision', 'config': {'maxSnapshotsPerContent': 4, 'maxListRows': 3, 'maxRequestBytes': 1024}},
                              {'key': CONTENT_COMPAT_PACK}]}

    def select(sql, arguments=()):
        with closing(sqlite3.connect(dbfile)) as db:
            return db.execute(sql, arguments).fetchall()

    def change(sql, arguments=()):
        with closing(sqlite3.connect(dbfile)) as db, db:
            return db.execute(sql, arguments).lastrowid

    view = f'/admin/view/plugin/{xid}/pack/content_revision'
    with server(site, port):
        def login(user):
            _, headers, raw = request(port, 'POST', '/admin/login', {'username': user, 'password': client_hash(user, PASSWORD)})
            assert json.loads(raw)['result']
            return headers['Set-Cookie'].split(';')[0]

        cookie = login(USER)

        def api(method, path, data=None, *, ok=True, who=cookie):
            status, _, raw = request(port, method, path, data, who)
            assert status == 200, (status, path, raw[:700])
            result = json.loads(raw)
            assert result['result'] is ok, (path, result)
            return result

        def build(engine):
            api('POST', '/admin/content/save', model)
            api('POST', '/admin/content/generate', {'xid': xid})
            manifest = json.loads((folder / 'plugin.json').read_bytes())
            assert manifest['runtime']['contentEngine'] == engine
            return manifest

        def save(title, *, id_=0, category=0, status=2, ok=True, **fields):
            return api('POST', admin + '/save', {'id': id_, 'categoryId': category,
                'data': {'headline': title, 'status': status, **fields}}, ok=ok).get('id')

        def history(**params):
            return api('GET', rev + '/list?' + urlencode(params))

        def detail(id_, **options):
            return api('GET', rev + f'/detail?id={id_}', **options)['data']

        def search(title):
            return api('GET', public + '/search/query?' + urlencode({'q': title}), who=None)['data']

        def snapshot(id_):
            return select('SELECT id,revision_no,title,status,category_id,is_draft,payload_json,action,operator_id,create_time '
                          'FROM content_revision WHERE content_id=? ORDER BY revision_no', (id_,))

        build('managed-compat')
        api('POST', '/admin/plugin/enable', {'name': xid})
        categories = [api('POST', admin + '/category/save', {'title': title, 'slug': slug, 'status': 1})['id']
                      for title, slug in [('History', 'history'), ('Current', 'current')]]
        target = save('Reference title', slug='reference-title')
        for title in ('archive-asset', 'latest-asset'):
            api('POST', admin + '/media/save', {'title': title, 'url': '/' + title + '.png', 'status': 1})
        first_asset, later_asset = [row[0] for row in select('SELECT id FROM content_media ORDER BY id')]
        first_values = {'score': 12, 'featured': False, 'edition': 'a', 'moment': 63931734000000,
                        'linkedContentId': target, 'content': 'first\nsecond', 'slug': 'legacy-alpha',
                        'cover_media_id': first_asset, 'media_ids': ''}
        story = save('Legacy alpha', category=categories[0], **first_values)

        def saved_state():
            tables = ('content_item', 'content_revision', 'content_category_bind', 'content_slug_history',
                      'content_media_ref', 'content_search_index', 'content_audit_log', 'static_task')
            with closing(sqlite3.connect(dbfile)) as db:
                return [db.execute(f'SELECT * FROM {table} ORDER BY 1').fetchall() for table in tables]

        before = saved_state()
        for table, failure in [('category_bind', 'IGNORE'), ('revision', "ABORT,'fail'"),
                               ('audit_log', 'IGNORE'), ('search_index', "ROLLBACK,'fail'")]:
            change(f'CREATE TRIGGER fail_save BEFORE INSERT ON content_{table} BEGIN SELECT RAISE({failure}); END')
            try:
                for id_ in (0, story):
                    save('Rejected', id_=id_, category=categories[1], ok=False,
                         **dict(first_values, slug='rejected', cover_media_id=later_asset))
                    assert saved_state() == before, (table, id_)
            finally:
                change('DROP TRIGGER fail_save')
        save('Legacy beta', id_=story, category=categories[0], **dict(first_values, score=14, slug='legacy-beta'))
        old = snapshot(story)
        assert [row[1] for row in old] == [1, 2]
        original = old[0][0]
        with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
            grant = db.execute('SELECT id FROM auth WHERE name=? AND isDelete=0', (xid + '.revision.view',)).fetchone()[0]
            db.execute("UPDATE role SET authList=? WHERE name='smoke-denied'", (json.dumps([1, grant]),))
        viewer = login(USER + '_denied')

        model['capabilities'].pop()
        manifest = build('native-core')
        rel = 'generated/packs/content.revision/native/'
        for name in ('revision.h', 'revision_internal.h', 'revision_store.c', 'revision_admin.c', 'revision_diff.c',
                     'lookup.sql', 'workbench.html.tpl'):
            assert (folder / (rel + name)).read_bytes() == (ROOT / 'content/capability-pack/content.revision/native' / name).read_bytes()
            if name.endswith('.c'):
                assert rel + name in manifest['build']['sources']
        entry = (folder / 'generated/main.c').read_text(encoding='utf-8')
        assert '#include "packs/content.revision/native/revision.h"' in entry and 'SELECT id,content_id,revision_no' not in entry
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert snapshot(story) == old
        assert detail(original, who=viewer)['data']['score'] == 12
        assert request(port, 'POST', rev + '/restore', {'id': original}, viewer)[0] == 403
        assert request(port, 'GET', rev + '/list')[0] == 302
        assert request(port, 'GET', public + '/revision/list')[0] == 404
        assert b'data-revision-workbench' in request(port, 'GET', view, cookie=viewer)[2]
        assert b'restore-preview' in request(port, 'GET', f'/plugin-static/{xid}/content-packs/content.revision/native/workbench.js')[2]
        editor = request(port, 'GET', f'/admin/view/plugin/{xid}/editor?id={story}', cookie=cookie)[2]
        assert b'RevisionList_' in editor and b'/revision/restore-preview' in editor

        fresh_values = dict(first_values, score=23, featured=True, edition='b', moment=63931820400000, linkedContentId=story,
                            content='new body with\nthree\nlines', slug='new-entry', cover_media_id=later_asset)
        save('Native gamma', id_=story, category=categories[1], **fresh_values)
        latest = history(contentId=story, status=2, action='save', limit=500)
        assert latest['limit'] == 3 and [row['revisionNo'] for row in latest['data']] == [3, 2, 1]
        assert all('payloadJson' not in row for row in latest['data'])
        for name in ('a' * 96, 'b' * 94 + '中'):
            filtered = history(action=name)
            assert filtered['actionFilter'] == name and filtered['data'] == []
        current = latest['data'][0]['id']
        assert detail(current)['operatorId'] > 0
        implicit = api('GET', rev + f'/diff?id={current}')['data']
        assert implicit['base']['id'] == old[1][0]
        explicit = api('GET', rev + f'/diff?id={current}&baseId={original}')['data']
        delta = {row['field']: row for row in explicit['changes']}
        assert delta['score']['numberDelta'] == 11
        assert delta['featured']['beforeBool'] is False and delta['featured']['afterBool'] is True
        assert (delta['edition']['beforeLabel'], delta['edition']['afterLabel']) == ('Edition A', 'Edition B')
        assert delta['moment']['beforeTimeText'] and delta['moment']['afterTimeText'] and delta['moment']['diffMode'] == 'datetime'
        assert delta['linkedContentId']['beforeLabel'] == f'Reference title (#{target})'
        assert delta['categoryId']['relationKind'] == 'category' and 'History' in delta['categoryId']['beforeLabel']
        assert delta['content']['diffMode'] == 'longText' and delta['content']['afterLineCount'] == 3
        before = snapshot(story)
        preview = api('GET', rev + f'/restore-preview?id={original}')['data']
        assert preview['current']['title'] == 'Native gamma' and preview['target']['title'] == 'Legacy alpha'
        assert snapshot(story) == before

        change("CREATE TRIGGER abort_revision BEFORE INSERT ON content_revision WHEN NEW.action='restore' "
               "BEGIN SELECT RAISE(ABORT,'revision failure'); END")
        api('POST', rev + '/restore', {'id': original}, ok=False)
        assert snapshot(story) == before and search('native gamma')[0]['id'] == story
        assert select('SELECT category_id FROM content_category_bind WHERE content_id=? AND delete_time=0', (story,)) == [(categories[1],)]
        assert select('SELECT media_id FROM content_media_ref WHERE content_id=?', (story,)) == [(later_asset,)]
        change('DROP TRIGGER abort_revision')
        change("CREATE TRIGGER abort_search BEFORE INSERT ON content_search_index WHEN NEW.title='Legacy alpha' "
               "BEGIN SELECT RAISE(ABORT,'search failure'); END")
        api('POST', rev + '/restore', {'id': original}, ok=False)
        assert snapshot(story) == before and select("SELECT id FROM content_audit_log WHERE action='content.restore'") == []
        change('DROP TRIGGER abort_search')
        api('POST', rev + '/restore', b'{"id":1,"unused":"' + b'x' * 1200 + b'"}', ok=False)
        restored = api('POST', rev + '/restore', {'id': original})
        assert (restored['revisionId'], restored['contentId'], restored['title'], restored['categoryId']) == (
            original, story, 'Legacy alpha', categories[0])
        assert restored['updateTime'] > 0 and restored['status'] == 2 and not restored['isDraft']
        raw = api('GET', public + f'/detail?id={story}', who=None)['data']
        assert raw['data']['score'] == 12 and raw['data']['headline'] == 'Legacy alpha'
        assert raw['coverMediaId'] == first_asset and raw['data']['slug'] == 'legacy-alpha'
        assert select('SELECT category_id FROM content_category_bind WHERE content_id=? AND delete_time=0', (story,)) == [(categories[0],)]
        assert search('legacy alpha')[0]['id'] == story and search('native gamma') == []
        restore_rows = history(contentId=story, action='restore')['data']
        assert [row['revisionNo'] for row in restore_rows] == [4]
        assert select("SELECT target_id FROM content_audit_log WHERE action='content.restore'") == [(story,)]

        change(f"CREATE TRIGGER abort_prune BEFORE DELETE ON content_revision WHEN OLD.id={original} "
               "BEGIN SELECT RAISE(ABORT,'prune failure'); END")
        save('Prune must roll back', id_=story, category=categories[0], ok=False, **first_values)
        assert [row[1] for row in snapshot(story)] == [1, 2, 3, 4] and search('legacy alpha')[0]['id'] == story
        change('DROP TRIGGER abort_prune')
        save('After restore', id_=story, category=categories[0], **first_values)
        assert [row[1] for row in snapshot(story)] == [2, 3, 4, 5]
        api('GET', rev + f'/detail?id={original}', ok=False)
        imported = api('POST', admin + '/import-export/import/commit', {'confirm': True, 'items': [
            {'headline': 'Imported revision', 'slug': 'imported-revision', 'status': 2, 'score': 8}]})['data'][0]['contentId']
        api('POST', admin + '/import-export/import/commit', {'confirm': True, 'conflictMode': 'update', 'items': [
            {'id': imported, 'headline': 'Imported update', 'slug': 'imported-revision', 'status': 2, 'score': 9}]})
        assert [row['action'] for row in history(contentId=imported)['data']] == ['import-update', 'import']
        listed = api('GET', rev + '/stats')['data']
        assert listed['maxRevisionNo'] == 5 and listed['lastCreateTimeText'] and listed['contentCount'] == 3
        assert {row['action'] for row in listed['actionStats']} == {'save', 'restore', 'import', 'import-update'}
        damaged = change("INSERT INTO content_revision(content_id,revision_no,payload_json) VALUES(?,?,'bad')", (imported, 3))
        assert api('POST', rev + '/restore', {'id': damaged}, ok=False)['message'] == 'revision payload is invalid'
        change('DELETE FROM content_revision WHERE id=?', (damaged,))
        api('POST', admin + '/delete', {'id': imported})
        api('POST', rev + '/restore', {'id': history(contentId=imported)['data'][0]['id']}, ok=False)

        model['capabilities'].append({'key': CONTENT_COMPAT_PACK})
        build('managed-compat')
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert detail(restore_rows[0]['id'])['data']['score'] == 12

        # Exercise the compatibility writer after a round trip through native migrations.
        restore_id = save('Archived', category=categories[0], **dict(first_values, slug='archived'))
        saved = snapshot(restore_id)[0][0]
        save('Edited', id_=restore_id, category=categories[1], **dict(fresh_values, slug='edited'))
        damaged = change("INSERT INTO content_revision(content_id,revision_no,payload_json) VALUES(?,3,?)",
                         (restore_id, '{}\0trailing'))
        before = saved_state()
        api('POST', rev + '/restore', {'id': damaged}, ok=False)
        change("CREATE TRIGGER fail_restore BEFORE INSERT ON content_audit_log BEGIN SELECT RAISE(IGNORE); END")
        try:
            api('POST', rev + '/restore', {'id': saved}, ok=False)
            assert saved_state() == before
        finally:
            change('DROP TRIGGER fail_restore')
            change('DELETE FROM content_revision WHERE id=?', (damaged,))
        assert api('POST', rev + '/restore', {'id': saved})['contentId'] == restore_id
        assert select('SELECT title,category_id,slug_value,f_points,f_cover_media_id FROM content_item WHERE id=?',
                      (restore_id,)) == [('Archived', categories[0], 'archived', 12, first_asset)]
        assert snapshot(restore_id)[-1][7] == 'restore'
        model['capabilities'].pop()
        build('native-core')
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert [row[1] for row in snapshot(story)] == [2, 3, 4, 5]

    print('native revision upgrade, typed diff, retention, synchronized restore, permissions and rollback passed')


if __name__ == '__main__':
    main()
