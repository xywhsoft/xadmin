"""Exercise the native content core through the normal xs plugin entry points."""

from contextlib import closing
from concurrent.futures import ThreadPoolExecutor
from urllib.parse import quote
import json
import sqlite3

from mainline_recovery_e2e import server, spare_port
from smoke import CONTENT_COMPAT_PACK, PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.content_core'
    package = site / 'plugin' / xid
    model = {'xid': xid, 'title': 'Core content', 'fields': [
        {'name': 'title', 'type': 'text', 'required': True},
        {'name': 'summary', 'type': 'text'},
        {'name': 'stars', 'type': 'integer', 'sortable': True, 'filterable': True},
        {'name': 'featured', 'type': 'boolean'},
        {'name': 'price', 'type': 'number', 'defaultValue': 2.5},
        {'name': 'private_note', 'type': 'text', 'public': False, 'sortable': True, 'filterable': True},
    ], 'pages': {'detailFields': 'title,summary,stars,featured,price'}}
    api = f'/api/plugin/{xid}'
    admin_api = f'/admin/api/plugin/{xid}'
    page = f'/plugin/{xid}/detail'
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

            def build(spec=model, success=True):
                call('POST', '/admin/content/save', spec)
                call('POST', '/admin/content/generate', {'xid': spec['xid']}, success=success)

            build()
            entry = package / 'generated/main.c'
            generated = entry.read_text(encoding='utf-8')
            assert len(generated) < 20_000 and 'Managed_EnsureSchema' not in generated
            assert all((entry.parent / name).exists() for name in (
                'detail.inc', 'list.inc', 'write.inc', 'model.inc', 'queries.h'))
            migrations = json.loads((package / 'runtime/migration.plan.json').read_text(encoding='utf-8'))
            assert migrations['strategy'] == 'additive-startup'
            assert next(item for item in migrations['items'] if item['field'] == 'stars')['affinity'] == 'INTEGER'
            page_file = package / 'custom/detail.html'
            page_file.write_text('<p>{{$content.data.summary}}/{{$content.data.stars}}</p>', encoding='utf-8')
            build()
            call('POST', '/admin/plugin/enable', {'name': xid})
            first = call('POST', admin_api + '/save', {'data': {
                'title': 'first', 'summary': 'text <em>', 'stars': 4, 'featured': True,
                'price': 1.5, 'private_note': 'only admin'}})['id']
            prefix = 'a' * 159
            long_text = prefix + 'b' + '\u754c' * 60
            second = call('POST', admin_api + '/save', {'data': {
                'title': 'second', 'summary': long_text, 'private_note': long_text}})['id']
            draft = call('POST', admin_api + '/save', {'isDraft': True, 'data': {'title': 'draft'}})['id']
            assert call('GET', admin_api + '/drafts')['data'][0]['id'] == draft
            detail = call('GET', api + f'/detail?id={first}')['data']
            assert detail['publishTime'] == detail['createTime'] == detail['updateTime'] > 0
            assert detail['createTimeText'] and detail['updateTimeText'] == detail['createTimeText']
            assert detail['data'] == {'title': 'first', 'summary': 'text <em>', 'stars': 4,
                                      'featured': True, 'price': 1.5}
            admin_detail = call('GET', admin_api + f'/get?id={first}')['data']
            assert admin_detail['data']['private_note'] == 'only admin'
            assert request(port, 'GET', page + f'?id={first}')[2] == b'<p>text &lt;em&gt;/4</p>'
            assert request(port, 'GET', page + f'?id={draft}')[0] == 404
            assert request(port, 'GET', page + '?id=99999')[0] == 404
            padded = str(first).zfill(31)
            assert call('GET', api + '/detail?id=' + padded)['data']['id'] == first
            call('GET', api + '/detail?id=' + padded + '9', success=False)
            call('POST', admin_api + '/delete?id=' + padded + '%39', {}, success=False)
            assert call('GET', api + f'/detail?id={first}')['data']['id'] == first
            call('GET', api + f'/detail?id={draft}', success=False)
            rows = call('GET', api + '/list?sortBy=id&sortDir=asc&limit=1&page=2')
            assert rows['count'] == 2 and [row['id'] for row in rows['data']] == [second]
            empty = call('GET', api + '/list?sortBy=createTime&limit=2&page=2')
            assert empty['count'] == 2 and empty['page'] == 2 and empty['pageSize'] == 2 and not empty['data']
            empty = call('GET', admin_api + '/list?limit=1&page=9223372036854775807')
            assert empty['count'] == 3 and not empty['data']
            assert request(port, 'GET', api + '/list?limit=2&page=9223372036854775807')[0] == 400
            empty = call('GET', api + '/list?cursor=start&count=1&status=77')
            assert not empty['data'] and empty['count'] == 0 and not empty['hasMore'] and not empty['nextCursor']
            cursor = call('GET', api + '/list?sortBy=id&sortDir=asc&limit=1&cursor=start')
            assert 'count' not in cursor and cursor['hasMore'] and cursor['data'][0]['id'] == first
            end = call('GET', api + '/list?sortBy=id&sortDir=asc&limit=1&count=1&cursor=' + cursor['nextCursor'])
            assert end['count'] == 2 and not end['hasMore'] and end['data'][0]['id'] == second
            cursor = call('GET', api + '/list?cursor=start&limit=1')
            end = call('GET', api + '/list?limit=1&cursor=' + cursor['nextCursor'])
            assert cursor['data'][0]['id'] == second and end['data'][0]['id'] == first
            assert request(port, 'GET', api + '/list?cursor=invalid')[0] == 400

            def read_public(index):
                selected = (first, second)[index % 2]
                record = call('GET', api + f'/detail?id={selected}')['data']
                assert record['id'] == selected
                items = call('GET', api + '/list?cursor=start&limit=1&sortBy=id&sortDir=asc')['data']
                assert len(items) == 1 and items[0]['id'] == first

            with ThreadPoolExecutor(max_workers=12) as pool:
                list(pool.map(read_public, range(96)))

            def save_draft(index):
                title = f'Parallel draft {index}'
                row = call('POST', admin_api + '/save', {'isDraft': True, 'data': {'title': title}})
                return row['id'], title

            with ThreadPoolExecutor(max_workers=8) as pool:
                drafts = dict(pool.map(save_draft, range(16)))
            assert len(drafts) == 16
            assert all(call('GET', admin_api + f'/get?id={id_}')['data']['title'] == title for id_, title in drafts.items())
            assert call('GET', api + '/list?q=text')['data'][0]['id'] == first
            assert call('GET', api + '/list?q=' + prefix + 'c')['count'] == 0
            assert call('GET', api + '/list?q=' + prefix)['count'] == 1
            encoded = quote(long_text)
            matches = call('GET', api + '/list?cursor=start&count=1&q=' + encoded)
            assert matches['count'] == 1 and matches['data'][0]['id'] == second
            assert call('GET', admin_api + '/list?f_private_note=' + encoded)['data'][0]['id'] == second
            assert call('GET', admin_api + '/list?f_private_note=' + encoded + 'x')['count'] == 0
            html = request(port, 'GET', f'/plugin/{xid}?q=' + encoded)[2]
            assert f'name="q" value="{long_text}"'.encode() in html
            assert call('GET', api + '/list?q=only%20admin')['count'] == 0
            assert call('GET', api + '/list?f_stars=4')['count'] == 1
            assert call('GET', api + '/list?sortBy=stars&sortDir=desc')['data'][0]['id'] == first
            assert call('GET', api + '/list?f_private_note=wrong')['count'] == 2
            private_sort = admin_api + '/list?sortBy=private_note&sortDir=desc&limit=1'
            assert call('GET', private_sort)['data'][0]['data']['private_note'] == 'only admin'
            assert call('GET', private_sort + '&f_stars=4')['count'] == 1
            assert call('GET', admin_api + '/list?f_private_note=wrong')['count'] == 0
            assert b'private_note' not in request(port, 'GET', api + '/meta')[2]
            assert call('GET', api + f'/detail?id={second}')['data']['data']['price'] == 2.5
            index_status, _, index = request(port, 'GET', f'/plugin/{xid}?q=first')
            assert index_status == 200 and f'/detail?id={first}'.encode() in index and b'>second<' not in index, index
            assert call('GET', admin_api + '/form-meta')['data']['schema']
            assert call('GET', api + '/contracts')['data']['capabilities'] == []
            duplicate = dict(model, fields=[*model['fields'], {'name': 'extra', 'storage': {'key': 'STARS'}}])
            call('POST', '/admin/content/save', duplicate, success=False)

            # A private DB writer reservation must not force DDL on a public read.
            db_file = site / 'data/db/plugin' / xid / 'plugin.db'
            with closing(sqlite3.connect(db_file)) as other:
                other.execute('BEGIN IMMEDIATE')
                assert call('GET', api + f'/detail?id={first}')['data']['id'] == first
                other.rollback()
                assert other.execute('SELECT f_stars,payload_json FROM content_item WHERE id=?', (first,)).fetchone() == (4, '{}')

                with other:
                    other.execute("UPDATE content_item SET update_time=create_time+60000 WHERE id=?", (second,))
                changed = call('GET', api + f'/detail?id={second}')['data']
                assert changed['createTimeText'] != changed['updateTimeText']

                # Simulate the previous native schema for the next activation.
                other.executescript('DROP INDEX idx_cms_active_order; CREATE INDEX idx_cms_active_update '
                                    'ON content_item(update_time DESC,id DESC) WHERE delete_time=0;')

            # Generating a new revision must leave the active template unchanged.
            model['fields'][1] = {'name': 'teaser', 'type': 'text', 'storage': {'key': 'summary'}}
            model['pages']['detailFields'] = 'title,teaser,stars,featured,price'
            page_file.write_text('<p>{{$content.data.teaser}}</p>', encoding='utf-8')
            build()
            assert request(port, 'GET', page + f'?id={first}')[2] == b'<p>text &lt;em&gt;/4</p>'
            call('POST', '/admin/plugin/reload', {'name': xid})
            with closing(sqlite3.connect(db_file)) as other:
                assert [r[2] for r in other.execute('PRAGMA index_info(idx_cms_active_order)')] == [
                    'update_time', 'id', 'is_draft', 'status']
                assert not other.execute('PRAGMA index_info(idx_cms_active_update)').fetchall()
            assert call('GET', api + '/list?status=1')['count'] == 2
            assert call('GET', admin_api + '/drafts')['count'] == 17
            assert request(port, 'GET', page + f'?id={first}')[2] == b'<p>text &lt;em&gt;</p>'
            assert call('GET', api + f'/detail?id={first}')['data']['data']['teaser'] == 'text <em>'
            call('POST', admin_api + '/delete', {'id': second})
            assert request(port, 'GET', page + f'?id={second}')[0] == 404
            page_file.write_bytes(b'')
            build()
            call('POST', '/admin/plugin/reload', {'name': xid})
            assert request(port, 'GET', page + f'?id={first}')[::2] == (200, b'')
            assert request(port, 'GET', page + '?id=99999')[0] == 404
            page_file.write_text('{{#form}}{ not json }{{#end}}', encoding='utf-8')
            build(success=False)
            assert request(port, 'GET', page + f'?id={first}')[::2] == (200, b'')
            page_file.write_text('{{#form}}{"source":"form","file":"demo_form.json"}{{#end}}', encoding='utf-8')
            build()
            call('POST', '/admin/plugin/reload', {'name': xid})
            assert b'xform-tpl-field' in request(port, 'GET', page + f'?id={first}')[2]

            # Incompatible affinity changes must reject a new image without dropping old data.
            model['fields'][2]['type'] = 'text'
            build()
            call('POST', '/admin/plugin/reload', {'name': xid}, success=False)
            assert call('GET', api + f'/detail?id={first}')['data']['data']['stars'] == 4
            private_compat = dict(model, capabilities=[{'key': CONTENT_COMPAT_PACK, 'enabled': True, 'config': {}}])
            build(private_compat, success=False)

            # Add and remove a legacy pack without changing the private database or column key.
            transition = 'qa.core_transition'
            trans_admin = f'/admin/api/plugin/{transition}'
            trans_api = f'/api/plugin/{transition}'
            trans_detail = trans_api + '/detail?id=1'
            trans_model = {'xid': transition, 'title': 'Test content engine transition', 'fields': [
                {'name': 'title', 'type': 'text'},
                {'name': 'summary', 'type': 'text', 'storage': {'key': 'old-summary'}},
                {'name': 'featured', 'type': 'boolean'}, {'name': 'gallery', 'type': 'images'}]}
            build(trans_model)
            call('POST', '/admin/plugin/enable', {'name': transition})
            call('POST', trans_admin + '/save', {'data': {'title': 'original', 'summary': 'native', 'featured': True,
                                                         'gallery': [{'xid': 'original'}]}})
            trans_model['capabilities'] = [{'key': 'content.category'}, {'key': CONTENT_COMPAT_PACK}]
            build(trans_model)
            call('POST', '/admin/plugin/reload', {'name': transition})
            assert call('GET', trans_api + '/category/list')['data'] == []
            assert call('GET', trans_detail)['data']['data']['summary'] == 'native'
            with closing(sqlite3.connect(site / 'data/db/plugin' / transition / 'plugin.db')) as compat_db:
                payload, = compat_db.execute('SELECT payload_json FROM content_item WHERE id=1').fetchone()
                assert json.loads(payload)['featured'] is True
                assert json.loads(payload)['gallery'] == [{'xid': 'original'}]
            call('POST', trans_admin + '/save', {'id': 1, 'data': {'title': 'updated', 'summary': 'legacy', 'featured': False,
                                                                  'gallery': [{'xid': 'after'}]}})
            trans_model['capabilities'] = []
            build(trans_model)
            call('POST', '/admin/plugin/reload', {'name': transition})
            assert call('GET', trans_detail)['data']['data'] == {'title': 'updated', 'summary': 'legacy', 'featured': False,
                                                                   'gallery': [{'xid': 'after'}]}
    except Exception:
        print(log.read_text(encoding='utf-8', errors='replace')[-6500:])
        raise
    print('PASS native CMS build, typed CRUD, server-rendered detail, revision isolation and stable column keys')


if __name__ == '__main__':
    main()
