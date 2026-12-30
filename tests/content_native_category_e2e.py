"""Upgrade a populated category site, then exercise native trees and bindings."""

from contextlib import closing
import json
import sqlite3

from mainline_recovery_e2e import server, spare_port
from smoke import CONTENT_COMPAT_PACK, PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.native_category'
    package = site / 'plugin' / xid
    database = site / 'data/db/plugin' / xid / 'plugin.db'
    admin = f'/admin/api/plugin/{xid}'
    public = f'/api/plugin/{xid}'
    category = admin + '/category'
    model = {
        'xid': xid, 'title': 'Category migration',
        'fields': [{'name': 'title', 'type': 'text'}, {'name': 'score', 'type': 'integer', 'filterable': True}],
        'capabilities': [
            {'key': 'content.category', 'config': {'maxDepth': 3, 'maxPublicContentRows': 2}},
            {'key': 'content.audit-log'},
            {'key': CONTENT_COMPAT_PACK},
        ],
    }
    log = site / 'mainline-recovery.log'

    try:
        with server(site, port):
            _, headers, _ = request(port, 'POST', '/admin/login', {
                'username': USER, 'password': client_hash(USER, PASSWORD)})
            cookie = headers['Set-Cookie'].split(';')[0]

            def call(method, path, body=None, success=True):
                status, _, raw = request(port, method, path, body, cookie)
                data = json.loads(raw)
                assert status == 200 and data['result'] is success, (path, status, data)
                return data

            def build(engine):
                call('POST', '/admin/content/save', model)
                call('POST', '/admin/content/generate', {'xid': xid})
                manifest = json.loads((package / 'plugin.json').read_bytes())
                assert manifest['runtime']['contentEngine'] == engine
                return manifest

            def create(slug, parent=0, **fields):
                return call('POST', category + '/save', {
                    'title': slug.title(), 'slug': slug, 'parentId': parent, 'status': 1, **fields,
                })['id']

            def get_node(id_):
                return call('GET', category + f'/get?id={id_}')['data']

            build('managed-compat')
            with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
                db.execute("INSERT INTO menu(id,title,isDelete) VALUES(4294967296,'large',1)")
            call('POST', '/admin/plugin/enable', {'name': xid})
            with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
                rows = db.execute('SELECT id,parent FROM menu WHERE plugin_xid=? AND isDelete=0 ORDER BY id',
                                  (xid,)).fetchall()
                assert rows[0][0] > 2**32 and rows[0][1] == 0 and len(rows) >= 4
                assert all(parent == rows[0][0] for _, parent in rows[1:]), rows
            assert request(port, 'GET', f'/admin/view/plugin/{xid}/categories', cookie=cookie)[0] == 200
            root = create('report')
            archive = create('archive')
            child = create('local_news', root, templateKey='compact', seoTitle='Local news')
            leaf = create('archive_leaf', child)
            story = call('POST', admin + '/save', {'categoryId': child, 'data': {'title': 'Legacy story', 'score': 7}})['id']
            missing = call('POST', admin + '/save', {'categoryId': root, 'data': {'title': 'Legacy second', 'score': 5}})['id']
            # Recovery on an active site must not strand a new column with NULL values.
            with closing(sqlite3.connect(database)) as db, db:
                db.execute('ALTER TABLE content_item DROP COLUMN f_score')
                db.execute('DROP INDEX idx_content_item_admin')
                db.execute("CREATE TRIGGER reject_repair BEFORE UPDATE OF f_score ON content_item "
                           "BEGIN SELECT RAISE(ABORT,'test'); END")
            call('GET', public + f'/detail?id={story}', success=False)
            with closing(sqlite3.connect(database)) as db, db:
                assert not db.execute("SELECT 1 FROM pragma_table_info('content_item') WHERE name='f_score'").fetchone()
                db.execute('DROP TRIGGER reject_repair')
            call('GET', public + f'/detail?id={story}')
            with closing(sqlite3.connect(database)) as db, db:
                assert db.execute('SELECT f_score FROM content_item WHERE id=?', (story,)).fetchone() == (7,)
                assert db.execute('PRAGMA index_info(idx_content_item_admin)').fetchall()
                db.execute('BEGIN IMMEDIATE')
                call('GET', public + f'/detail?id={story}')
            retire = 'UPDATE content_category_bind SET delete_time=1,status=0 WHERE content_id=?'
            with closing(sqlite3.connect(database)) as db, db:
                db.execute(retire, (missing,))
            assert call('GET', category + '/bind/status')['data']['missingBindRows'] == 1
            assert call('POST', category + '/bind/backfill', {})['data']['missingBindRows'] == 0
            with closing(sqlite3.connect(database)) as db, db:
                created, updated = db.execute('SELECT create_time,update_time FROM content_category_bind '
                                              'WHERE content_id=? AND delete_time=0', (missing,)).fetchone()
                assert created == updated > 62135596800000
                db.execute(retire, (missing,))
            call('POST', '/admin/plugin/reload', {'name': xid})
            assert call('GET', category + '/bind/status')['data']['missingBindRows'] == 0
            with closing(sqlite3.connect(database)) as db, db:
                db.execute('UPDATE content_item SET category_id=? WHERE id=?', (root, story))
                db.execute(retire, (missing,))
                # Simulate an existing native order index from before visibility was covered.
                db.execute('CREATE INDEX idx_content_category_order ON content_item(category_id,update_time DESC,id DESC) WHERE delete_time=0')

            model['capabilities'].pop()
            manifest = build('native-core')
            assert 'generated/packs/content.category/native/category_tree.c' in manifest['build']['sources']
            assert 'generated/packs/content.audit-log/native/audit_log.c' in manifest['build']['sources']
            call('POST', '/admin/plugin/reload', {'name': xid})
            with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
                assert db.execute("SELECT DISTINCT parent FROM menu WHERE plugin_xid=? AND isDelete=0 "
                                  "AND type=1", (xid,)).fetchall() == [(rows[0][0],)]

            status, _, page = request(port, 'GET', f'/admin/view/plugin/{xid}/categories', cookie=cookie)
            assert status == 200 and b'CategoryFilter_' in page and b'{{PLUGIN_XID}}' not in page
            assert call('GET', category + '/tree')['count'] == 4
            recovered = call('GET', category + '/bind/status')['data']
            assert (recovered['activeBindRows'], recovered['missingBindRows'], recovered['mismatchRows']) == (2, 0, 0)
            view = call('GET', public + '/category/detail?slug=local_news')['data']
            assert view['id'] == child and view['templateKey'] == 'compact' and view['seoTitle'] == 'Local news'
            assert (view['childCount'], view['contentCount']) == (1, 1)
            blocked = call('POST', category + '/delete', {'id': child}, success=False)
            assert (blocked['childCount'], blocked['contentCount']) == (1, 1)

            draft = call('POST', admin + '/save', {'categoryId': child, 'isDraft': True,
                         'data': {'title': 'Private draft', 'score': 7}})['id']
            items = call('GET', public + f'/category/contents?id={child}&limit=100')
            assert items['limit'] == 2 and [row['id'] for row in items['data']] == [story]
            assert call('GET', public + f'/category/detail?id={child}')['data']['contentCount'] == 1
            assert get_node(child)['contentCount'] == 2
            filtered = call('GET', public + f'/list?categoryId={child}&f_score=7')
            assert filtered['count'] == 1 and filtered['data'][0]['id'] == story
            assert call('GET', public + f'/list?categoryId={root}&f_score=7')['count'] == 0
            assert call('GET', public + '/list?f_score=5')['count'] == 1
            assert call('GET', admin + f'/drafts?categoryId={child}')['data'][0]['id'] == draft
            status, _, index = request(port, 'GET', f'/plugin/{xid}?categoryId={child}')
            assert status == 200 and b'<title>Local news</title>' in index and b'category-content compact' in index
            assert b'Legacy story' in index and b'Private draft' not in index
            assert f'name="categoryId" value="{child}"'.encode() in index

            with closing(sqlite3.connect(database)) as db:
                assert [row[2] for row in db.execute('PRAGMA index_info(idx_content_category_order)')] == [
                    'category_id', 'update_time', 'id', 'is_draft', 'status']
                plan = ' '.join(row[-1] for row in db.execute(
                    'EXPLAIN QUERY PLAN SELECT id,title FROM content_item INDEXED BY idx_content_category_order '
                    'WHERE delete_time=0 AND is_draft=0 AND status>=1 AND category_id=? '
                    'ORDER BY update_time DESC,id DESC LIMIT ?', (child, 2)))
                assert 'idx_content_category_order' in plan and 'TEMP B-TREE' not in plan, plan
                for action in ("ABORT,'test'", "IGNORE"):
                    with db:
                        db.execute("CREATE TRIGGER reject_descendant BEFORE UPDATE OF path ON content_category "
                                   f"WHEN OLD.id={leaf} BEGIN SELECT RAISE({action}); END")
                    failed = call('POST', category + '/sort', {'items': [{'id': child, 'parentId': archive, 'sort': 2}]})
                    assert failed['updated'] == 0 and failed['descendantPathFailures'] == 1
                    call('POST', category + '/save', {'id': root, 'title': 'New', 'slug': 'new', 'status': 1}, success=False)
                    assert get_node(root)['path'] == '/report/'
                    assert get_node(child)['path'] == '/report/local_news/'
                    assert get_node(leaf)['path'] == '/report/local_news/archive_leaf/'
                    with db:
                        db.execute('DROP TRIGGER reject_descendant')

            # The root would fit under Archive by itself, but its children would exceed maxDepth.
            too_deep = call('POST', category + '/sort', {'items': [{'id': root, 'parentId': archive}]})
            assert too_deep['updated'] == 0 and 'maxDepth' in too_deep['rows'][0]['message']
            cycle = call('POST', category + '/sort', {'items': [{'id': root, 'parentId': leaf}]})
            assert cycle['updated'] == 0 and 'descendant' in cycle['rows'][0]['message']
            moved = call('POST', category + '/sort', {'items': [
                {'id': child, 'parentId': archive, 'sort': 2}, {'id': 999999, 'sort': 10}]})
            assert moved['updated'] == 1 and moved['rows'][0]['descendantPathsUpdated'] and not moved['rows'][1]['updated']
            assert get_node(leaf)['path'] == '/archive/local_news/archive_leaf/'
            assert call('GET', admin + '/audit-log/list?action=category.sort')['data']

            with closing(sqlite3.connect(database)) as db:
                original = db.execute('SELECT * FROM content_category_bind WHERE content_id=?', (story,)).fetchall()
                for event, action in [('INSERT', "ABORT,'test'"), ('INSERT', 'IGNORE'), ('UPDATE', 'IGNORE')]:
                    with db:
                        db.execute(f"CREATE TRIGGER reject_binding BEFORE {event} ON content_category_bind "
                                   f"BEGIN SELECT RAISE({action}); END")
                    change = {'categoryId': archive, 'data': {'title': 'Must not survive'}}
                    call('POST', admin + '/save', dict(change, id=story), success=False)
                    if event == 'INSERT':
                        call('POST', admin + '/save', change, success=False)
                    else:
                        call('POST', admin + '/delete', {'id': story}, success=False)
                    assert db.execute("SELECT count(*) FROM content_item WHERE title='Must not survive'").fetchone()[0] == 0
                    assert db.execute('SELECT category_id,delete_time FROM content_item WHERE id=?', (story,)).fetchone() == (child, 0)
                    assert db.execute('SELECT * FROM content_category_bind WHERE content_id=?', (story,)).fetchall() == original
                    with db:
                        db.execute('DROP TRIGGER reject_binding')
                with db:
                    db.execute('UPDATE content_item SET category_id=? WHERE id=?', (root, story))
                drift = call('GET', category + '/bind/status')['data']
                assert drift['mismatchRows'] == 1 and drift['mismatchSamples'][0]['contentId'] == story
                repaired = call('POST', category + '/bind/backfill', {})['data']
                assert repaired['missingBindRows'] == repaired['mismatchRows'] == 0
                assert db.execute('SELECT category_id FROM content_item WHERE id=?', (story,)).fetchone()[0] == child

            call('POST', admin + '/save', {'id': story, 'categoryId': archive, 'data': {'title': 'Moved story', 'score': 7}})
            assert call('GET', public + f'/category/contents?id={child}')['count'] == 0
            assert call('GET', public + f'/category/contents?id={archive}')['data'][0]['id'] == story
            call('POST', admin + '/delete', {'id': draft})
            with closing(sqlite3.connect(database)) as db:
                assert db.execute('SELECT count(*) FROM content_category_bind WHERE content_id=? AND delete_time=0', (draft,)).fetchone()[0] == 0
            call('POST', category + '/delete', {'id': leaf})
            call('GET', public + f'/category/detail?id={leaf}', success=False)
            call('POST', '/admin/plugin/reload', {'name': xid})
            assert get_node(child)['path'] == '/archive/local_news/'

            custom = package / 'custom/index.html'
            custom.write_text('<h1>Custom index</h1>', encoding='utf-8')
            build('native-core')
            list_source = (package / 'generated/list.inc').read_text(encoding='utf-8')
            assert 'Category_IndexData(page)' not in list_source
            call('POST', '/admin/plugin/reload', {'name': xid})
            status, _, html = request(port, 'GET', f'/plugin/{xid}?categoryId={archive}')
            assert status == 200 and html == b'<h1>Custom index</h1>'
    except Exception:
        print(log.read_text(encoding='utf-8', errors='replace')[-8500:])
        raise
    print('PASS native category upgrade, indexed contents, audited trees and atomic binding/branch updates')


if __name__ == '__main__':
    main()
