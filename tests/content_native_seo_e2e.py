"""Upgrade existing SEO metadata and verify native templates, visibility and writes."""

from contextlib import closing
import json
import sqlite3

from mainline_recovery_e2e import server, spare_port
from smoke import CONTENT_COMPAT_PACK, PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.native_seo'
    folder = site / 'plugin' / xid
    db_path = site / 'data/db/plugin' / xid / 'plugin.db'
    admin, public = f'/admin/api/plugin/{xid}', f'/api/plugin/{xid}'
    page = f'/plugin/{xid}'
    workbench = f'/admin/view/plugin/{xid}/pack/content_seo'
    model = {'xid': xid, 'title': 'SEO Lab',
             'fields': [{'name': 'title', 'type': 'text'}, {'name': 'summary', 'type': 'text'},
                        {'name': 'seo_title', 'storage': {'key': 'specific_title', 'type': 'text'}}],
             'capabilities': [
                 {'key': 'content.seo', 'config': {'titleTemplate': '{title} | {siteName}', 'keywordsTemplate': '{title},{unknown}',
                     'descriptionTemplate': '{summary} / {categoryId}', 'canonicalTemplate': '/archive/{id}', 'maxListRows': 10}},
                 {'key': 'content.category'}, {'key': 'content.access'}, {'key': 'content.tag'},
                 {'key': 'content.related'}, {'key': CONTENT_COMPAT_PACK}]}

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

            def article(title, category, *, id=0, draft=False, seo_title='', ok=True):
                return api('POST', admin + '/save', {'id': id, 'categoryId': category, 'isDraft': draft,
                    'data': {'title': title, 'summary': 'A < B', 'seo_title': seo_title}}, ok=ok)

            def meta(id, **kwargs):
                return api('GET', public + f'/seo/meta?id={id}', who=None, **kwargs).get('data')

            def rows():
                return api('GET', admin + '/seo/list?limit=1000')['data']

            build('managed-compat')
            api('POST', '/admin/plugin/enable', {'name': xid})
            category = api('POST', admin + '/category/save', {'title': 'News', 'slug': 'news', 'description': 'Local news',
                                                              'seoDescription': 'Editorial <news>', 'status': 1})['id']
            original = article('Original', category)['id']
            visible = article('Visible', category, seo_title='Explicit model title')['id']
            private = article('Private', category)['id']
            draft = article('Draft', category, draft=True)['id']
            api('POST', admin + '/seo/save', {'contentId': original, 'seoTitle': 'Old <title>', 'seoKeywords': 'old-keywords',
                                            'seoDescription': 'Old description', 'canonical': '/historic', 'status': 1})
            api('POST', admin + '/access/rule/save', {'contentId': private, 'accessMode': 'private', 'status': 1})
            old_row_id = next(row['id'] for row in rows() if row['contentId'] == original)
            assert meta(original)['title'] == 'Old <title>'
            with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
                view_id = db.execute('SELECT id FROM auth WHERE plugin_xid=? AND name=? AND isDelete=0',
                    (xid, xid + '.seo.view')).fetchone()[0]
                db.execute("UPDATE role SET authList=? WHERE name='smoke-denied'", (json.dumps([1, view_id]),))
            observer = login(USER + '_denied')
            assert request(port, 'GET', workbench, cookie=observer)[0] == 200

            model['capabilities'].pop()
            manifest = build('native-core')
            package = 'generated/packs/content.seo/native'
            assert {f'{package}/seo_{part}.c' for part in ('store', 'meta', 'routes')} <= set(manifest['build']['sources'])
            assert all((folder / package / name).is_file() for name in ('seo.h', 'seo_internal.h', 'workbench.html.tpl', 'detail.html.tpl'))
            api('POST', '/admin/plugin/reload', {'name': xid})
            status, _, panel = request(port, 'GET', workbench, cookie=observer)
            assert status == 200 and b'data-preview' in panel
            assert request(port, 'GET', admin + '/seo/list')[0] == 302
            assert api('GET', admin + '/seo/list?limit=1000', who=observer)['limit'] == 10
            assert next(row['id'] for row in rows() if row['contentId'] == original) == old_row_id
            original_meta = meta(original)
            assert original_meta['title'] == 'Old <title>' and original_meta['canonical'] == '/historic'
            assert original_meta['templateVariables']['siteName'] == 'SEO Lab'
            assert meta(visible)['templateVariables']['seoTitle'] == 'Explicit model title'
            article('Original revised', category, id=original)
            assert meta(original)['title'] == 'Old <title>' and meta(original)['canonical'] == '/historic'
            meta(private, ok=False)
            meta(draft, ok=False)

            status, _, html = request(port, 'GET', f'{page}/detail?id={original}')
            assert status == 200 and b'<title>Old &lt;title&gt;</title>' in html and b'href="/historic"' in html, html
            status, _, old_link = request(port, 'GET', f'{page}?id={original}')
            assert status == 200 and b'<title>Old &lt;title&gt;</title>' in old_link
            category_meta = api('GET', public + '/category/detail?slug=news', who=None)['data']['seo']
            assert category_meta['title'] == 'News - SEO Lab' and category_meta['description'] == 'Editorial <news>'
            assert category_meta['templateVariables']['pluginTitle'] == 'SEO Lab'
            _, _, category_page = request(port, 'GET', f'{page}?categoryId={category}')
            assert b'<title>News - SEO Lab</title>' in category_page and b'Editorial &lt;news&gt;' in category_page
            assert f'<link rel="canonical" href="{page}?categoryId={category}">'.encode() in category_page

            generated = article('Generated', category)['id']
            new_meta = meta(generated)
            assert new_meta['title'] == 'Generated | SEO Lab'
            assert new_meta['keywords'] == 'Generated | SEO Lab,{unknown}'
            assert new_meta['description'] == f'A < B / {category}' and new_meta['canonical'] == f'/archive/{generated}'
            assert new_meta['templateVariables']['title'] == new_meta['title']
            assert api('GET', public + f'/detail?id={generated}', who=None)['data']['seoMeta'] == new_meta
            public_list = api('GET', public + '/list', who=None)['data']
            assert private not in [row['id'] for row in public_list]
            on_list = next(row for row in public_list if row['id'] == generated)
            assert on_list['seoMeta'] == new_meta and on_list['tagIds'] == []
            assert any(row['id'] == generated and row['seoMeta'] == new_meta
                       for row in api('GET', public + f'/category/contents?categoryId={category}', who=None)['data'])
            recommendations = api('GET', public + f'/related/list?contentId={generated}', who=None)['data']
            assert recommendations and all('seoMeta' in row and row['id'] != private for row in recommendations)

            api('POST', admin + '/seo/save', {'id': old_row_id, 'contentId': original, 'seoTitle': 'Invisible override', 'status': 0})
            assert meta(original)['title'] == 'Original revised | SEO Lab'
            api('POST', admin + '/seo/save', {'id': old_row_id, 'contentId': original,
                                             'canonical': 'javascript:doNotUse()', 'status': 1}, ok=False)
            api('POST', admin + '/seo/delete', {'id': old_row_id})
            assert meta(original)['title'] == 'Original revised | SEO Lab'
            api('POST', admin + '/seo/save', {'contentId': 999999, 'seoTitle': 'Missing', 'status': 1}, ok=False)
            assert api('POST', admin + '/seo/save', {'contentId': generated, 'seoDescription': 'x' * 70000}, ok=False)['message'] == 'seo request body is too large'

            with closing(sqlite3.connect(db_path)) as db, db:
                assert db.execute('SELECT f_specific_title FROM content_item WHERE id=?', (visible,)).fetchone() == ('Explicit model title',)
                db.execute('CREATE TRIGGER reject_meta BEFORE UPDATE ON content_seo_meta '
                           f"WHEN old.content_id={generated} BEGIN SELECT raise(IGNORE); END")
            article('Should roll back', category, id=generated, ok=False)
            api('POST', admin + '/delete', {'id': generated}, ok=False)
            assert meta(generated) == new_meta
            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute('DROP TRIGGER reject_meta')
            api('POST', admin + '/delete', {'id': generated})
            assert all(row['contentId'] != generated for row in rows())
            meta(generated, ok=False)

            private_model = 'qa.seo_private_field'
            api('POST', '/admin/content/save', {'xid': private_model, 'title': 'SEO only', 'capabilities': [{'key': 'content.seo'}],
                'fields': [{'name': 'title', 'type': 'text'}, {'name': 'seo_title', 'type': 'text', 'public': False}]})
            api('POST', '/admin/content/generate', {'xid': private_model})
            api('POST', '/admin/plugin/enable', {'name': private_model})
            item = api('POST', f'/admin/api/plugin/{private_model}/save',
                {'data': {'title': 'Public title', 'seo_title': 'Internal title'}})['id']
            detail = api('GET', f'/api/plugin/{private_model}/detail?id={item}', who=None)['data']
            assert detail['seoMeta']['title'] == 'Public title' and 'Internal title' not in json.dumps(detail)
            assert detail['seoMeta']['canonical'] == f'/plugin/{private_model}/detail?id={item}'

            projection = site / 'plugin' / private_model / 'generated/model.inc'
            source = projection.read_bytes()
            count = next(line for line in source.splitlines() if line.startswith(b'#define CONTENT_DETAIL_COLUMN_COUNT '))
            projection.write_bytes(source.replace(count, b'#define CONTENT_DETAIL_COLUMN_COUNT 999'))
            api('POST', '/admin/plugin/reload', {'name': private_model}, ok=False)
            projection.write_bytes(source)
            assert api('GET', f'/api/plugin/{private_model}/detail?id={item}', who=None)['data'] == detail

            slug_model = 'qa.seo_slugs'
            api('POST', '/admin/content/save', {'xid': slug_model, 'title': 'SEO with slugs',
                'capabilities': [{'key': 'content.seo'}, {'key': 'content.slug'}],
                'fields': [{'name': 'title', 'type': 'text'}, {'name': 'slug', 'type': 'text'}]})
            api('POST', '/admin/content/generate', {'xid': slug_model})
            slug_manifest = json.loads((site / 'plugin' / slug_model / 'plugin.json').read_bytes())
            assert slug_manifest['runtime']['contentEngine'] == 'native-core'
            api('POST', '/admin/plugin/enable', {'name': slug_model})
            api('POST', f'/admin/api/plugin/{slug_model}/save', {'data': {'title': 'Slug content', 'slug': 'hello-seo'}})
            assert api('GET', f'/api/plugin/{slug_model}/seo/meta?slug=hello-seo', who=None)['data']['title'] == 'Slug content'
    except Exception:
        log = site / 'mainline-recovery.log'
        if log.exists():
            print(log.read_text(encoding='utf-8', errors='replace')[-8200:])
        raise

    print('native SEO upgrade, list projection, content/category rendering, permissions and rollback passed')


if __name__ == '__main__':
    main()
