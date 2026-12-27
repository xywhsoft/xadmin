"""Generate, upgrade and test native search, including visibility and index repair."""

from contextlib import closing
import json
import sqlite3
from urllib.parse import urlencode

from mainline_recovery_e2e import server, spare_port
from smoke import CONTENT_COMPAT_PACK, PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.search'
    database = site / 'data/db/plugin' / xid / 'plugin.db'
    folder = site / 'plugin' / xid
    admin, public = f'/admin/api/plugin/{xid}', f'/api/plugin/{xid}'
    config = {'minQueryLength': 2, 'maxResultLimit': 3, 'maxRebuildRows': 2, 'prefixTitleWeight': 61, 'titleWeight': 73}
    model = {'xid': xid, 'title': 'Search migration',
             'fields': [
                 {'name': 'title', 'type': 'text'},
                 {'name': 'summary', 'type': 'textarea', 'storage': {'key': 'description', 'type': 'text'}},
                 {'name': 'content', 'type': 'textarea'},
                 {'name': 'internal', 'type': 'text'},
                 {'name': 'ignored', 'type': 'text', 'searchable': False},
                 {'name': 'edition', 'type': 'select', 'storage': {'type': 'text'},
                  'list': [{'value': 'p_314', 'label': "Editor's featured collection"}]},
                 {'name': 'status', 'type': 'number', 'storage': {'type': 'integer'}},
             ],
             'policies': {'statusFlow': 'draft-review-published'},
             'capabilities': [{'key': 'content.category'}, {'key': 'content.access'}, {'key': 'content.audit-log'},
                              {'key': 'content.slug'}, {'key': 'content.seo'}, {'key': 'content.search', 'config': config},
                              {'key': CONTENT_COMPAT_PACK}]}

    with server(site, port):
        _, headers, raw = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
        assert json.loads(raw)['result']
        cookie = headers['Set-Cookie'].split(';')[0]

        def api(method, path, payload=None, *, who=cookie, ok=True):
            status, _, raw = request(port, method, path, payload, who)
            result = json.loads(raw)
            assert status == 200 and result['result'] is ok, (path, status, result)
            return result

        def build(engine):
            api('POST', '/admin/content/save', model)
            api('POST', '/admin/content/generate', {'xid': xid})
            manifest = json.loads((folder / 'plugin.json').read_bytes())
            assert manifest['runtime']['contentEngine'] == engine
            return manifest

        def save(title, *, id=0, draft=False, category=0, ok=True, slug='', status=2, **fields):
            return api('POST', admin + '/save', {'id': id, 'isDraft': draft, 'categoryId': category,
                'data': {'title': title, 'slug': slug, 'status': status, **fields}}, ok=ok).get('id')

        def query(text=None, *, staff=False, ok=True, **params):
            if text is not None:
                params['q'] = text
            prefix = admin if staff else public
            return api('GET', prefix + '/search/query?' + urlencode(params), who=cookie if staff else None, ok=ok)

        def rows(sql, params=()):
            with closing(sqlite3.connect(database)) as db:
                return db.execute(sql, params).fetchall()

        def ids(result):
            return [row['id'] for row in result['data']]

        def stats():
            return api('GET', admin + '/search/stats')['data']

        def posted_grams(content_id):
            return rows('SELECT gram,is_public FROM content_search_gram WHERE content_id=? ORDER BY gram', (content_id,))

        build('managed-compat')
        api('POST', '/admin/plugin/enable', {'name': xid})
        first = save('Legacy Search Title', summary='legacy searchable snippet', internal='previouslypublicsecret', edition='p_314')
        assert stats()['indexCount'] == 1
        old_index_id = rows('SELECT id FROM content_search_index WHERE content_id=?', (first,))[0][0]
        model['capabilities'].pop()
        internal = next(field for field in model['fields'] if field['name'] == 'internal')
        internal['public'] = False
        manifest = build('native-core')
        native = 'generated/packs/content.search/native'
        for name in ('search.h', 'search_internal.h', 'search_index.c', 'search_query.c', 'search_rank.c', 'search_admin.c', 'postings.sql'):
            assert (folder / native / name).is_file(), name
            if name.endswith('.c'):
                assert f'{native}/{name}' in manifest['build']['sources']
        entry = (folder / 'generated/main.c').read_text('utf-8')
        assert '#include "packs/content.search/native/search.h"' in entry and 'content_search_weighted_score' not in entry
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert rows('SELECT id FROM content_search_index WHERE content_id=?', (first,))[0][0] == old_index_id
        assert ids(query('legacy searchable')) == [first]
        assert ids(query("Editor's featured collection")) == [first] and query('p_314')['count'] == 0
        assert query('previouslypublicsecret')['count'] == 0 and ids(query('previouslypublicsecret', staff=True)) == [first]
        assert stats()['dirtyCount'] == 0 and posted_grams(first)

        def grams(text):
            raw = text.encode().lower()
            return {int.from_bytes(raw[i:i + 3], 'big') for i in range(len(raw) - 2)}

        body, visible = rows('SELECT body,public_body FROM content_search_index WHERE content_id=?', (first,))[0]
        public_grams = grams(visible)
        assert dict(posted_grams(first)) == {gram: int(gram in public_grams) for gram in grams(body) | public_grams}

        sequence = "SELECT seq FROM sqlite_sequence WHERE name='content_search_index'"
        before_reload = rows(sequence)
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert rows(sequence) == before_reload
        assert request(port, 'GET', admin + '/search/stats')[0] == 302
        view = f'/admin/view/plugin/{xid}/pack/content_search'
        assert request(port, 'GET', view)[0] == 302
        assert b'data-search-panel' in request(port, 'GET', view, cookie=cookie)[2]
        asset = f'/plugin-static/{xid}/content-packs/content.search/native/workbench.js'
        assert b"createElement('mark')" in request(port, 'GET', asset)[2]

        category = api('POST', admin + '/category/save', {'title': 'Public', 'slug': 'public', 'status': 1})['id']
        other_category = api('POST', admin + '/category/save', {'title': 'Other', 'slug': 'other', 'status': 1})['id']
        a = save('A needle archive', summary='public passage needle', content='xy present', category=category,
                 internal='PASTSECRET', ignored='excludedtag')
        b = save('A lesser page', content='best needle passage', category=category)
        private = save('needle', category=category)
        draft = save('hidden draft needle', category=category, draft=True)
        review = save('review only needle', category=category, status=1)
        other = save('needle context another category', category=other_category)
        api('POST', admin + '/access/rule/save', {'contentId': private, 'accessMode': 'private', 'status': 1})
        suggestions = api('GET', public + f'/search/suggest?q=needle&categoryId={category}', who=None)['data']
        assert {r['id'] for r in suggestions} == {a, b} and all(set(r) == {'id', 'title'} for r in suggestions), suggestions
        actual = query('NEEDLE', categoryId=category, limit=1)
        assert actual['count'] == 2 and actual['pageSize'] == 1 and actual['categoryFilter'] and ids(actual) == [a], actual
        assert ids(query('needle', categoryId=category, limit=1, page=2)) == [b]
        assert query('needle', categoryId=category, limit=1, page=3)['data'] == []
        assert set(ids(query('needle', limit=999))) == {a, b, other}
        staff = query('needle', staff=True, categoryId=category)
        assert staff['count'] == 5 and ids(staff)[0] == private
        staff_rows = set(ids(staff) + ids(query('needle', staff=True, categoryId=category, page=2)))
        assert staff_rows == {a, b, private, draft, review}
        assert 'PASTSECRET' not in json.dumps(actual) and query('pastsecret')['count'] == 0
        assert ids(query('pastsecret', staff=True)) == [a] and query('excludedtag', staff=True)['count'] == 0
        assert query('x')['queryTooShort'] and ids(query('xy')) == [a]
        assert query('xy xy')['count'] == 0
        assert query('x' * 260, ok=False)['message']
        assert query(None)['count'] >= 4
        rank = actual['data'][0]
        assert rank['seoMeta']['title'] == 'A needle archive'
        assert rank['exactPhraseScore'] == 2 * actual['exactPhraseWeight']
        assert rank['termCoverageScore'] == actual['termCoverageWeight']
        assert rank['searchScore'] == sum(rank[field] for field in ('searchBaseScore', 'exactPhraseScore',
            'termCoverageScore', 'cjkBigramScore', 'freshnessScore'))
        assert actual['titleWeight'] == 73 and actual['prefixTitleWeight'] == 61 and actual['maxResultLimit'] == 3
        phrase = save('Exact passage', summary='dual phrase')
        spaced = save('Newer passage', summary='dual interrupted phrase')
        assert ids(query('dual phrase', limit=1)) == [phrase]
        assert ids(query('dual phrase', limit=1, page=2)) == [spaced]
        assert ids(query('DUAL inTeRruPted PHRASE')) == [spaced]
        assert query('interrupted dual')['count'] == 0

        literal = save('literal 100%_~it', content='case', slug='literal')
        save('literal 100_AXit')
        assert ids(query('100%_~')) == [literal]
        long_snippet = '🙂界' * 90 + ' UTF needle anchor ' + '片' * 90
        utf = save('UTF document', content=long_snippet, slug='utf')
        assert grams(long_snippet) <= {gram for gram, visible in posted_grams(utf) if visible}
        snippet = query('needle anchor')['data'][0]['searchSnippet']
        assert query('nEEdle ANCHOR')['data'][0]['searchSnippet'] == snippet
        assert len(snippet.encode()) <= 240 and 'needle anchor' in snippet and '\ufffd' not in snippet
        loose = save('Wandering 杭和州 guide')
        exact = save('杭州')
        result = query('【杭州】')
        assert ids(result) == [exact, loose] and result['normalizedQuery'] == '杭州' and result['cjkLooseLike'], result
        assert result['data'][0]['cjkBigramScore'] > 0
        save('Repeated text', content='a' * 8192)
        assert query('a ' * 68 + 'z')['count'] == 0

        assert a in ids(query('public passage'))
        old_grams = posted_grams(a)
        # A stale index row can mask a missing document when only table totals are compared.
        with closing(sqlite3.connect(database)) as db, db:
            db.execute('UPDATE content_search_index SET content_id=-1 WHERE content_id=?', (a,))
        stale = stats()
        assert stale['contentCount'] == stale['indexCount'] and stale['missingCount'] == 1, stale
        with closing(sqlite3.connect(database)) as db, db:
            db.execute('UPDATE content_search_index SET content_id=? WHERE content_id=-1', (a,))
            db.execute(f"CREATE TRIGGER keep_old_gram BEFORE DELETE ON content_search_gram "
                       f"WHEN old.content_id={a} AND old.gram={int.from_bytes(b'ubl', 'big')} BEGIN SELECT RAISE(IGNORE); END")
        save('Replacement', id=a, category=category, summary='updated', content='different', ok=False)
        assert posted_grams(a) == old_grams and ids(query('public passage')) == [a]
        with closing(sqlite3.connect(database)) as db, db:
            db.execute('DROP TRIGGER keep_old_gram')
        for table in ('content_search_index', 'content_search_gram'):
            with closing(sqlite3.connect(database)) as db, db:
                db.execute(f"CREATE TRIGGER skip_remove BEFORE DELETE ON {table} WHEN old.content_id={a} "
                           "BEGIN SELECT RAISE(IGNORE); END")
            api('POST', admin + '/delete', {'id': a}, ok=False)
            assert posted_grams(a) == old_grams and ids(query('public passage')) == [a]
            with closing(sqlite3.connect(database)) as db, db:
                db.execute('DROP TRIGGER skip_remove')
        with closing(sqlite3.connect(database)) as db, db:
            db.execute("CREATE TRIGGER skip_index BEFORE INSERT ON content_search_index BEGIN SELECT RAISE(IGNORE); END")
        save('Missing document', ok=False)
        assert not rows("SELECT id FROM content_item WHERE title='Missing document'")
        tasks = "SELECT count(*) FROM content_background_task WHERE task_type='content.search.rebuild'"
        before_skip = rows(tasks)
        api('POST', admin + '/search/rebuild?limit=1', {}, ok=False)
        assert rows(tasks) == before_skip
        with closing(sqlite3.connect(database)) as db, db:
            db.execute("DROP TRIGGER skip_index")
            db.execute(f"CREATE TRIGGER reject_search BEFORE INSERT ON content_search_gram WHEN new.content_id={a} "
                       "BEGIN SELECT RAISE(ABORT,'test'); END")
        save('Rollback title', id=a, category=category, content='transient searchable text', ok=False)
        assert posted_grams(a) == old_grams and ids(query('public passage')) == [a]
        with closing(sqlite3.connect(database)) as db, db:
            db.execute('DROP TRIGGER reject_search')
            db.execute('DELETE FROM content_search_gram WHERE content_id=?', (a,))
            db.execute("CREATE TRIGGER reject_search_task BEFORE INSERT ON content_background_task "
                       "WHEN new.task_type='content.search.rebuild' BEGIN SELECT RAISE(ABORT,'test'); END")
        assert query('public passage')['count'] == 0
        offset = rows('SELECT count(*) FROM content_item WHERE delete_time=0 AND id<?', (a,))[0][0]
        api('POST', admin + f'/search/rebuild?limit=1&offset={offset}', {}, ok=False)
        assert not posted_grams(a)
        with closing(sqlite3.connect(database)) as db, db:
            db.execute('DROP TRIGGER reject_search_task')
        rebuilt = api('POST', admin + f'/search/rebuild?limit=1&offset={offset}', {})
        assert rebuilt['indexed'] == 1 and rebuilt['hasMore'] and rebuilt['nextOffset'] == offset + 1
        task = api('GET', admin + f'/task/detail?id={rebuilt["backgroundTaskId"]}')['rows'][0]
        assert task['status'] == 2 and task['taskType'] == 'content.search.rebuild'
        assert ids(query('public passage')) == [a] and ids(query('needle anchor')) == [utf]
        assert api('POST', admin + '/search/rebuild?limit=999&offset=0', {})['limit'] == 2
        assert ids(query('杭州')) == [exact, loose]

        repaired_id = save('Will Get A Slug')
        repair = api('POST', admin + '/slug/repair', {'afterId': repaired_id - 1, 'limit': 1, 'confirm': True})['data']
        repaired_slug = repair['rows'][0]['newSlug']
        assert rows('SELECT keywords FROM content_search_index WHERE content_id=?', (repaired_id,)) == [(repaired_slug,)]
        assert repaired_id in ids(query(repaired_slug))
        api('POST', admin + '/delete', {'id': utf})
        assert not posted_grams(utf) and query('needle anchor')['count'] == 0

        model['capabilities'].append({'key': CONTENT_COMPAT_PACK})
        internal.pop('public')
        build('managed-compat')
        api('POST', '/admin/plugin/reload', {'name': xid})
        save('Edited in compatibility', id=first, summary='fresh match safe')
        assert rows('SELECT postings_dirty FROM content_search_index WHERE content_id=?', (first,)) == [(1,)]
        model['capabilities'].pop()
        internal['public'] = False
        config.update(summaryWeight=0, bodyWeight=0)
        build('native-core')
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert ids(query('fresh match safe')) == [first] and query('legacy searchable')['count'] == 0
        # A hit in a zero-weight field still contributes to phrase and term coverage.
        result = query('FRESH')
        hit = result['data'][0]
        assert hit['id'] == first and hit['searchBaseScore'] == 0
        assert hit['exactPhraseScore'] == result['exactPhraseWeight'] > 0
        assert hit['termCoverageScore'] == result['termCoverageWeight'] > 0
        assert rows('SELECT id FROM content_search_index WHERE content_id=?', (first,)) == [(old_index_id,)]
        assert stats()['dirtyCount'] == 0 and stats()['missingCount'] == 0

    print('native search upgrade, posting indexes, ranking, publication and rollback passed')


if __name__ == '__main__':
    main()
