"""Exercise native media on an upgraded private database and a real xs plugin."""

from contextlib import closing
import json
import sqlite3
import struct
from urllib.parse import urlencode

from mainline_recovery_e2e import multipart, post, server, spare_port
from smoke import CONTENT_COMPAT_PACK, PASSWORD, ROOT, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.native_media'
    folder = site / 'plugin' / xid
    database = site / 'data/db/plugin' / xid / 'plugin.db'
    admin, public = f'/admin/api/plugin/{xid}', f'/api/plugin/{xid}'
    options = {'maxListRows': 50, 'maxRefListRows': 3, 'maxDetailMediaRows': 3, 'maxPublicRefCheckRows': 2,
               'maxBatchRows': 3, 'maxRequestBytes': 4096, 'maxAssetSizeBytes': 1024, 'maxImageDimension': 120,
               'allowedMimeTypes': 'image/png, image/gif, image/jpeg, application/pdf'}
    model = {'xid': xid, 'title': 'Media migration',
             'fields': [{'name': 'title', 'type': 'text', 'required': True},
                        {'name': 'cover_media_id', 'type': 'number', 'storage': {'type': 'integer'}},
                        {'name': 'media_ids', 'type': 'text', 'storage': {'type': 'text', 'key': 'asset_ids'}}],
             'capabilities': [{'key': 'content.access'}, {'key': 'content.audit-log'}, {'key': 'content.import-export'},
                              {'key': 'content.media', 'config': options}, {'key': CONTENT_COMPAT_PACK}]}

    def rows(sql, params=()):
        with closing(sqlite3.connect(database)) as db:
            return db.execute(sql, params).fetchall()

    def change(sql, params=()):
        with closing(sqlite3.connect(database)) as db, db:
            db.execute(sql, params)

    with server(site, port):
        def login(user):
            _, headers, raw = request(port, 'POST', '/admin/login', {'username': user, 'password': client_hash(user, PASSWORD)})
            assert json.loads(raw)['result']
            return headers['Set-Cookie'].split(';')[0]

        cookie = login(USER)

        def api(method, path, data=None, *, ok=True, who=cookie):
            status, _, raw = request(port, method, path, data, who)
            assert status == 200, (path, status, raw[:550])
            result = json.loads(raw)
            assert result['result'] is ok, (path, result)
            return result

        def build(engine):
            api('POST', '/admin/content/save', model)
            api('POST', '/admin/content/generate', {'xid': xid})
            manifest = json.loads((folder / 'plugin.json').read_bytes())
            assert manifest['runtime']['contentEngine'] == engine
            return manifest

        def asset(title, *, url=None, ok=True, **values):
            result = api('POST', admin + '/media/save', {'title': title, 'url': url or f'/upload/{title}.png', 'status': 1, **values}, ok=ok)
            if ok and 'id' not in result:
                return rows('SELECT id FROM content_media WHERE title=?', (title,))[0][0]
            return result.get('id') if ok else result['message']

        def save(title, *, id_=0, draft=False, ok=True, **values):
            return api('POST', admin + '/save', {'id': id_, 'isDraft': draft, 'data': {'title': title, **values}}, ok=ok).get('id')

        def list_(staff=False, **params):
            return api('GET', (admin if staff else public) + '/media/list?' + urlencode(params), who=cookie if staff else None)

        def content(id_, *, staff=False):
            return api('GET', (admin + '/get' if staff else public + '/detail') + f'?id={id_}', who=cookie if staff else None)['data']

        def media(id_, *, ok=True):
            return api('GET', public + f'/media/detail?id={id_}', who=None, ok=ok)

        build('managed-compat')
        api('POST', '/admin/plugin/enable', {'name': xid})
        cover = asset('cover', url='/media/Cover.PNG?token=a.b', mime='image/png', ext='png')
        body = asset('body', url='/media/body.pdf')
        story = save('Legacy article', cover_media_id=cover, media_ids=str(body))
        draft_asset = asset('draft')
        save('Draft article', draft=True, cover_media_id=draft_asset)
        refs = rows('SELECT id,media_id,ref_type,create_time FROM content_media_ref WHERE content_id=? ORDER BY id', (story,))
        assert [(row[1], row[2]) for row in refs] == [(cover, 'cover'), (body, 'body')]
        with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
            view_id = db.execute('SELECT id FROM auth WHERE name=? AND isDelete=0', (xid + '.media.view',)).fetchone()[0]
            db.execute("UPDATE role SET authList=? WHERE name='smoke-denied'", (json.dumps([1, view_id]),))
        viewer = login(USER + '_denied')

        model['capabilities'].pop()
        for field in model['fields'][1:]:
            field['public'] = False
        manifest = build('native-core')
        native = 'generated/packs/content.media/native/'
        for name in ('media.h', 'media_internal.h', 'media_store.c', 'media_refs.c', 'media_read.c', 'media_admin.c',
                     'media_metadata.c', 'detail.html.tpl', 'workbench.html.tpl', 'references.sql'):
            assert (folder / (native + name)).read_bytes() == (ROOT / 'content/capability-pack/content.media/native' / name).read_bytes()
            if name.endswith('.c'):
                assert native + name in manifest['build']['sources']
        assert '#include "packs/content.media/native/media.h"' in (folder / 'generated/main.c').read_text(encoding='utf-8')
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert refs == rows('SELECT id,media_id,ref_type,create_time FROM content_media_ref WHERE content_id=? ORDER BY id', (story,))
        assert api('GET', admin + '/media/list?limit=500', who=viewer)['limit'] == 50
        health = api('GET', admin + '/media/health', who=viewer)
        assert health['total'] >= 3 and cover not in [row['id'] for row in health['data']]
        assert request(port, 'POST', admin + '/media/delete', {'id': cover}, viewer)[0] == 403
        view = f'/admin/view/plugin/{xid}/pack/content_media'
        assert b'data-media-workbench' in request(port, 'GET', view, cookie=viewer)[2]
        assert b'xadminAttachmentUploaded' in request(port, 'GET',
            f'/plugin-static/{xid}/content-packs/content.media/native/workbench.js')[2]
        assert b'window.opener.postMessage' in request(port, 'GET', '/admin/view/attachment/upload?picker=media', cookie=cookie)[2]
        assert [{'id': item['id'], 'refType': item['refType']} for item in content(story)['mediaList']] == [
            {'id': cover, 'refType': 'cover'}, {'id': body, 'refType': 'body'}]
        assert 'media_ids' not in content(story)['data']
        html = request(port, 'GET', f'/plugin/{xid}/detail?id={story}')[2]
        assert b'<img src="/media/Cover.PNG?token=a.b"' in html and b'/media/body.pdf' in html
        assert media(draft_asset, ok=False)['message'] == 'media not found'
        assert list_(limit=1)['data'][0]['id'] == body

        local = folder / 'static' / 'media'
        local.mkdir(parents=True, exist_ok=True)
        png = b'\x89PNG\r\n\x1a\n' + b'\0\0\0\rIHDR' + struct.pack('>II', 17, 19)
        gif = b'GIF89a' + struct.pack('<HH', 6, 8)
        jpg = bytes.fromhex('ffd8 ffe0 0004 1111 ffc0 000b 08 0008 000d 01 011100 ffd9')
        samples = [('thumb.png', png, (17, 19)), ('thumb.gif', gif, (6, 8)), ('thumb.jpg', jpg, (13, 8))]
        for name, data, _ in samples:
            (local / name).write_bytes(data)
        (local / 'large.png').write_bytes(png + bytes(1200))
        api('POST', '/admin/plugin/reload', {'name': xid})
        for name, data, wh in samples:
            ident = asset(name, url=f'/plugin-static/{xid}/media/{name}?source=thumb.txt', width=1, height=1, size=1)
            found = media(ident)['data']
            assert (found['width'], found['height']) == wh and found['size'] == len(data)
        assert asset('large', url=f'/plugin-static/{xid}/media/large.png', size=1, ok=False).endswith('<= 1024 bytes')
        assert asset('too-wide', width=121, ok=False).endswith('<= 120')
        mime, payload = multipart({'modelName': 'media-test'}, 'file', 'picker.png', png)
        response = json.loads(post(port, '/admin/attachment/upload', cookie, mime, payload)[1])
        assert response['result']
        attachment = response['data']['xid']
        attachment_meta = api('GET', '/admin/attachment/get?xid=' + attachment)['data']
        host_asset = asset('host attachment', url='/attachment?xid=' + attachment, attachmentXid=attachment,
                           ext=attachment_meta['ext'], mime=attachment_meta['mime'], size=attachment_meta['size'])
        assert media(host_asset)['data']['attachmentXid'] == attachment
        assert 'mime is not allowed' in asset('invalid', url='https://example.invalid/video.mp4', ok=False)
        assert 'relative' in asset('invalid', url='javascript:alert(1)', ok=False)
        api('POST', admin + '/media/save', b'{"url":"/a","title":"' + b'x' * 4200 + b'"}', ok=False)

        extra = asset('extra', url='https://example.invalid/p.png')
        restricted = asset('restricted')
        private_story = save('Hidden content', coverMediaId=restricted, mediaIds=[extra])
        api('POST', admin + '/access/rule/save', {'contentId': private_story, 'accessMode': 'private', 'status': 1})
        media(restricted, ok=False)
        media(extra, ok=False)
        assert extra not in {row['id'] for row in list_()['data']}

        save('New title only', id_=story)
        assert content(story, staff=True)['data']['media_ids'] == str(body)
        assert refs == rows('SELECT id,media_id,ref_type,create_time FROM content_media_ref WHERE content_id=? ORDER BY id', (story,))
        save('New media sequence', id_=story, coverMediaId=cover, mediaIds=[extra, body, extra])
        assert [row['id'] for row in content(story)['mediaList']] == [cover, extra, body]
        visible = next(row for row in list_()['data'] if row['id'] == extra)
        assert visible['refCount'] == 1
        assert next(row for row in list_(staff=True, mime='image/png')['data'] if row['id'] == extra)['refCount'] == 2
        api('POST', admin + '/media/delete', {'id': extra}, ok=False)
        api('POST', admin + '/media/batch', {'ids': [extra], 'action': 'disable'})
        assert extra not in {row['id'] for row in content(story)['mediaList']}
        assert extra in {row['id'] for row in content(story, staff=True)['mediaList']}
        api('POST', admin + '/media/batch', {'ids': [extra], 'action': 'enable'})

        new_asset = asset('unlinked')
        report = api('POST', admin + '/media/batch', {'ids': [extra, new_asset, -1], 'action': 'delete'})
        assert (report['successCount'], report['failCount']) == (1, 2)
        assert report['data'][0]['message'] == 'media is still referenced'
        assert not api('POST', admin + '/media/batch', {'ids': [1, 2, 3, 4], 'action': 'disable'}, ok=False)['result']
        ref_reply = api('GET', admin + f'/media/ref/list?mediaId={extra}&limit=50')
        assert ref_reply['limit'] == 3 and len(ref_reply['data']) == 2
        assert all(row['mediaId'] == extra and row['createTimeText'] for row in ref_reply['data'])

        previous = rows('SELECT id,media_id,position FROM content_media_ref WHERE content_id=? ORDER BY id', (story,))
        change("CREATE TRIGGER fail_ref BEFORE INSERT ON content_media_ref WHEN NEW.media_id=909090 "
               "BEGIN SELECT RAISE(ABORT,'test ref'); END")
        save('rolled back media change', id_=story, mediaIds=[909090], ok=False)
        assert rows('SELECT id,media_id,position FROM content_media_ref WHERE content_id=? ORDER BY id', (story,)) == previous
        assert content(story)['title'] == 'New media sequence'
        change('DROP TRIGGER fail_ref')
        change("CREATE TRIGGER fail_media_audit BEFORE INSERT ON content_audit_log WHEN NEW.action='media.batch' "
               "BEGIN SELECT RAISE(ABORT,'test media audit'); END")
        api('POST', admin + '/media/batch', {'ids': [extra, body], 'action': 'disable'}, ok=False)
        assert all(row[0] == 1 for row in rows('SELECT status FROM content_media WHERE id IN (?,?)', (extra, body)))
        change('DROP TRIGGER fail_media_audit')

        result = api('POST', admin + '/import-export/import/commit', {'confirm': True, 'items': [
            {'title': 'Imported media', 'cover_media_id': body, 'media_ids': str(cover)}]})
        imported = result['data'][0]['contentId']
        assert [row['id'] for row in content(imported)['mediaList']] == [body, cover]
        api('POST', admin + '/delete', {'id': private_story})
        assert rows('SELECT id FROM content_media_ref WHERE content_id=?', (private_story,)) == []
        api('POST', admin + '/media/delete', {'id': restricted})

        for field in model['fields'][1:]:
            field.pop('public')
        model['capabilities'].append({'key': CONTENT_COMPAT_PACK})
        build('managed-compat')
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert [row['id'] for row in content(imported)['mediaList']] == [body, cover]
        model['capabilities'].pop()
        for field in model['fields'][1:]:
            field['public'] = False
        build('native-core')
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert [row['id'] for row in content(story)['mediaList']] == [cover, extra, body]

    print('native media upgrade, local PNG/GIF/JPEG, visibility, references, import and rollback passed')


if __name__ == '__main__':
    main()
