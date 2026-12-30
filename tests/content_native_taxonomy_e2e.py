"""Upgrade taxonomy relations and verify native labels, filtering and mutations."""

from contextlib import closing
import json
import sqlite3

from mainline_recovery_e2e import server, spare_port
from smoke import CONTENT_COMPAT_PACK, PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.native_taxonomy'
    folder = site / 'plugin' / xid
    db_path = site / 'data/db/plugin' / xid / 'plugin.db'
    admin, public = f'/admin/api/plugin/{xid}', f'/api/plugin/{xid}'
    model = {'xid': xid, 'title': 'Taxonomy upgrade',
             'fields': [{'name': 'title', 'type': 'text'}, {'name': 'score', 'type': 'integer', 'filterable': True, 'sortable': True},
                        {'name': 'kind', 'type': 'text', 'sortable': True}],
             'capabilities': [{'key': 'content.tag', 'config': {'maxTags': 3, 'maxDetailTags': 1}},
                              {'key': 'content.topic', 'config': {'mode': 'single', 'maxBindContents': 5}},
                              {'key': 'content.category'}, {'key': 'content.access'}, {'key': 'content.audit-log'},
                              {'key': CONTENT_COMPAT_PACK}]}

    try:
        with server(site, port):
            _, headers, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
            cookie = headers['Set-Cookie'].split(';')[0]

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

            def term(kind, label, status=1):
                return api('POST', admin + f'/{kind}/save', {'title' if kind == 'topic' else 'name': label, 'slug': label, 'status': status})['id']

            def article(title, category, score=3):
                data = {'title': title, 'score': score, 'kind': 'Z' if title == 'Visible' else 'a'}
                return api('POST', admin + '/save', {'categoryId': category, 'data': data})['id']

            def tag(id_, tags, **kwargs):
                return api('POST', admin + '/tag/bind', {'contentId': id_, 'tagIds': tags, **kwargs})

            def links(kind, query=''):
                return api('GET', admin + f'/{kind}/content/list' + query)['data']

            def bind_topic(topic, content):
                return api('POST', admin + '/topic/bind', {'topicId': topic, 'contentIds': content})

            build('managed-compat')
            api('POST', '/admin/plugin/enable', {'name': xid})
            group = api('POST', admin + '/category/save', {'title': 'Local', 'slug': 'local', 'status': 1})['id']
            alpha, beta = term('tag', 'alpha'), term('tag', 'beta')
            featured, archive = term('topic', 'featured'), term('topic', 'archive')
            visible, second, private = article('Visible', group), article('Second', group, 9), article('Private', group)
            tag(visible, [alpha, beta])
            tag(second, [alpha])
            tag(private, [alpha])
            bind_topic(featured, [private, second, visible])
            api('POST', admin + '/access/rule/save', {'contentId': private, 'accessMode': 'private', 'status': 1})
            # The compatibility list counts visible matches before paging and preserves attached fields.
            page = api('GET', public + f'/list?tagId={alpha}&topicId={featured}&sortBy=id&sortDir=asc&limit=1&page=2', who=None)
            assert page['count'] == 2 and [row['id'] for row in page['data']] == [second]
            assert page['data'][0]['tagIds'] == [alpha] and page['data'][0]['topicIds'] == [featured]
            selected = api('GET', public + f'/list?categoryId={group}&f_score=9', who=None)
            assert selected['count'] == 1 and selected['data'][0]['id'] == second
            ordered = api('GET', public + '/list?sortBy=title&sortDir=asc', who=None)
            assert [row['id'] for row in ordered['data']] == [second, visible]
            # SQL scans private, second, visible. The old exchange sort puts second before private on this tie.
            for page_no, expected in enumerate([visible, second, private], 1):
                ranked = api('GET', admin + f'/list?sortBy=kind&limit=1&page={page_no}')
                assert ranked['count'] == 3 and [row['id'] for row in ranked['data']] == [expected]
            assert api('GET', public + '/list?sortBy=score&limit=1', who=None)['data'][0]['id'] == second
            assert not api('GET', public + '/list?page=1073741825&limit=4', who=None)['data']
            old_link_ids = {row['id'] for row in links('tag')}
            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute('UPDATE tag SET content_count=900 WHERE id=?', (alpha,))
                db.execute('UPDATE topic SET content_count=900 WHERE id=?', (featured,))
            with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
                grants = [row[0] for row in db.execute('SELECT id FROM auth WHERE plugin_xid=? AND name IN (?,?) AND isDelete=0',
                          (xid, xid + '.tag.view', xid + '.topic.view'))]
                assert len(grants) == 2
                db.execute("UPDATE role SET authList=? WHERE name='smoke-denied'", (json.dumps(grants),))
            _, observer_headers, _ = request(port, 'POST', '/admin/login',
                {'username': USER + '_denied', 'password': client_hash(USER + '_denied', PASSWORD)})
            observer = observer_headers['Set-Cookie'].split(';')[0]

            model['capabilities'].pop()
            manifest = build('native-core')
            for name in ('tag', 'topic'):
                assert f'generated/packs/content.{name}/native/{name}.c' in manifest['build']['sources']
            api('POST', '/admin/plugin/reload', {'name': xid})
            for kind in ('tag', 'topic'):
                assert request(port, 'GET', f'/admin/view/plugin/{xid}/pack/content_{kind}', cookie=observer)[0] == 200
                assert api('GET', admin + f'/{kind}/stats', who=observer)['data']['relationCount'] > 0
                assert request(port, 'GET', admin + f'/{kind}/list')[0] == 302
            assert b'data-taxonomy' in request(port, 'GET', f'/admin/view/plugin/{xid}/pack/content_tag', cookie=cookie)[2]
            assert request(port, 'GET', '/content/js/taxonomy-workbench.js')[0] == 200
            assert {row['id'] for row in links('tag')} == old_link_ids
            tag_stats = api('GET', admin + '/tag/stats')['data']
            assert tag_stats['topTagStats'][0]['linkCount'] == 3
            assert api('GET', admin + '/topic/stats')['data']['topTopicStats'][0]['contentCount'] == 3
            summary = api('GET', public + '/tag/detail?slug=alpha', who=None)['data']
            assert summary['contentCount'] == 0 and summary['contentCountHiddenByAccess']

            detail = api('GET', public + f'/detail?id={visible}', who=None)['data']
            assert detail['tagIds'] == [alpha] and detail['tagNames'] == ['alpha'] and detail['topicTitles'] == ['featured']
            html = request(port, 'GET', f'/plugin/{xid}/detail?id={visible}')[2]
            assert '标签 alpha'.encode() in html and '专题 featured'.encode() in html
            html = request(port, 'GET', f'/plugin/{xid}?tagId={alpha}&topicId={featured}&limit=1')[2]
            assert f'<option value="{alpha}" selected>alpha'.encode() in html and f'name="topicId" value="{featured}"'.encode() in html
            result = api('GET', public + f'/list?tagId={beta}&topicId={featured}&categoryId={group}&f_score=3&limit=1', who=None)
            assert result['count'] == 1 and result['data'][0]['id'] == visible and result['data'][0]['categoryId'] == group
            assert api('GET', public + f'/list?tagId={alpha}&limit=1', who=None)['count'] == 2
            contents = api('GET', public + f'/topic/contents?topicId={featured}&limit=1', who=None)['data']
            assert [item['id'] for item in contents] == [second]
            assert contents[0]['data']['score'] == 9 and contents[0]['categoryId'] == group
            assert api('GET', public + f'/tag/contents?tagId={alpha}', who=None)['data'][0]['id'] in (visible, second)

            result = api('POST', admin + '/tag/batch-status', {'ids': [beta, 999999], 'status': 0})
            assert (result['successCount'], result['failCount']) == (1, 1)
            assert api('GET', public + f'/tag/contents?tagId={beta}', who=None)['data'] == []
            api('POST', admin + '/tag/batch-status', {'ids': [beta], 'status': 1})
            result = api('POST', admin + '/tag/merge', {'sourceTagId': beta, 'targetTagId': alpha, 'deleteSource': True})
            assert result['movedCount'] == 0 and result['deletedBindingCount'] == 1 and result['sourceDeleted']
            assert not links('tag', f'?tagId={beta}')
            assert tag(second, [alpha], tagNames=['inline'])['insertedCount'] == 2

            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute("CREATE TRIGGER reject_tax_bind BEFORE INSERT ON content_tag WHEN EXISTS(SELECT 1 FROM tag "
                           "WHERE id=new.tag_id AND name='rejected') BEGIN SELECT raise(IGNORE); END")
            api('POST', admin + '/tag/bind', {'contentId': second, 'tagNames': ['created before failure', 'rejected']}, ok=False)
            with closing(sqlite3.connect(db_path)) as db, db:
                assert not db.execute("SELECT 1 FROM tag WHERE name IN ('created before failure','rejected')").fetchone()
                db.execute('DROP TRIGGER reject_tax_bind')
            assert {row['tagName'] for row in links('tag', f'?contentId={second}')} == {'alpha', 'inline'}

            source = term('tag', 'unique source')
            spare = article('Merge candidate', group)
            tag(spare, [source])
            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute('CREATE TRIGGER reject_tax_merge BEFORE INSERT ON content_tag '
                           f'WHEN new.tag_id={alpha} AND new.content_id={spare} BEGIN SELECT raise(IGNORE); END')
            request_body = {'sourceTagId': source, 'targetTagId': alpha, 'deleteSource': False}
            api('POST', admin + '/tag/merge', request_body, ok=False)
            assert links('tag', f'?tagId={source}&contentId={spare}')
            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute('DROP TRIGGER reject_tax_merge')
            result = api('POST', admin + '/tag/merge', request_body)
            assert result['movedCount'] == 1 and not result['sourceDeleted']
            api('POST', admin + '/delete', {'id': spare})

            rows = links('topic', f'?topicId={featured}')
            picked = next(row['id'] for row in rows if row['contentId'] == visible)
            assert api('POST', admin + '/topic/content/sort', {'items': [{'id': picked, 'sort': -10}]})['updatedCount'] == 1
            assert api('GET', public + f'/topic/contents?topicId={featured}&limit=1', who=None)['data'][0]['id'] == visible
            bind_topic(archive, [visible])
            assert {row['topicId'] for row in links('topic', f'?contentId={visible}')} == {archive}
            api('POST', admin + '/topic/bind-content', {'contentId': visible, 'topicIds': [archive, featured]})
            assert {row['topicId'] for row in links('topic', f'?contentId={visible}')} == {archive, featured}
            relation = links('topic', f'?topicId={archive}&contentId={visible}')[0]['id']
            api('POST', admin + '/topic/unbind', {'id': relation})
            api('POST', admin + '/topic/delete', {'id': archive})

            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute(f'CREATE TRIGGER reject_tax_delete BEFORE DELETE ON topic_content WHEN old.content_id={second} '
                           'BEGIN SELECT raise(IGNORE); END')
            api('POST', admin + '/delete', {'id': second}, ok=False)
            assert links('tag', f'?contentId={second}') and links('topic', f'?contentId={second}')
            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute('DROP TRIGGER reject_tax_delete')
            api('POST', admin + '/delete', {'id': second})
            assert not links('tag', f'?contentId={second}') and not links('topic', f'?contentId={second}')
            assert api('GET', admin + '/tag/stats')['data']['topTagStats'][0]['contentCount'] == 2
            assert api('GET', admin + '/topic/stats')['data']['topTopicStats'][0]['contentCount'] == 2

            # A long slug must not resolve to a shorter sibling or to a nonexistent suffix.
            for kind, length in [('category', 255), ('tag', 511), ('topic', 511)]:
                url = public + f'/{kind}/detail?slug='
                prefix = 's' * length
                for suffix in ('', '-other'):
                    slug = prefix + suffix
                    item = api('POST', admin + f'/{kind}/save', {'title': slug, 'name': slug, 'slug': slug, 'status': 1})['id']
                    assert api('GET', url + slug, who=None)['data']['id'] == item
                api('GET', url + prefix + '-missing', who=None, ok=False)
                fields = {'category': ('title', 'description', 'coverUrl', 'templateKey', 'seoTitle', 'seoKeywords', 'seoDescription'),
                          'tag': ('name', 'description'), 'topic': ('title', 'summary', 'cover')}
                for field in ('slug', *fields[kind]):
                    form = {'id': item, 'title': 'Edited', 'name': 'Edited', 'slug': 'edited', 'status': 1}
                    form[field] = 'prefix\0tail'
                    api('POST', admin + f'/{kind}/save', form, ok=False)
                assert api('GET', url + slug, who=None)['data']['id'] == item

            for kind in ('tag', 'topic'):
                test_xid = 'qa.only_' + kind
                test_api = f'/admin/api/plugin/{test_xid}'
                api('POST', '/admin/content/save', {'xid': test_xid, 'title': kind, 'fields': [{'name': 'title', 'type': 'text'}],
                                                    'capabilities': [{'key': 'content.' + kind}]})
                api('POST', '/admin/content/generate', {'xid': test_xid})
                assert json.loads((site / 'plugin' / test_xid / 'plugin.json').read_bytes())['runtime']['contentEngine'] == 'native-core'
                api('POST', '/admin/plugin/enable', {'name': test_xid})
                item = api('POST', test_api + '/save', {'data': {'title': 'Standalone'}})['id']
                data = api('GET', f'/api/plugin/{test_xid}/detail?id={item}', who=None)['data']
                assert data[kind + 'Ids'] == []
    except Exception:
        log = site / 'mainline-recovery.log'
        if log.exists():
            print(log.read_text(encoding='utf-8', errors='replace')[-7400:])
        raise

    print('native taxonomy upgrade, package filters, binding, merge, order, permissions and rollback passed')


if __name__ == '__main__':
    main()
