"""Compare the native public media listing with equivalent handwritten SQLite C."""

from contextlib import closing
import json
from pathlib import Path
import sqlite3
from statistics import median

from mainline_recovery_e2e import server, spare_port
from smoke import PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port)
    xid = 'qa.mediabench'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login',
                                {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, body):
            status, _, raw = request(port, 'POST', path, body, cookie)
            assert status == 200 and json.loads(raw)['result'], (status, path, raw[:1000])

        admin('/admin/content/save', {'xid': xid, 'title': 'Media benchmark',
              'fields': [{'name': 'title', 'type': 'text'}], 'capabilities': [{'key': 'content.media'}]})
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        with (generated / 'packs/content.media/native/media_read.c').open('a', encoding='utf-8') as stream:
            stream.write('\n' + Path(__file__).with_suffix('.c').read_text(encoding='utf-8'))
        entry = generated / 'main.c'
        source = entry.read_text(encoding='utf-8')
        marker = 'static const XAdminRouteDecl CONTENT_ROUTES[] = {'
        assert marker in source
        entry.write_text(source.replace(marker,
            'void MediaBench_List(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);\n' +
            marker + '\n\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench-media", MediaBench_List),'), encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})
        database = site / 'data/db/plugin' / xid / 'plugin.db'
        with closing(sqlite3.connect(database)) as db, db:
            db.execute("WITH RECURSIVE rows(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM rows WHERE i<20000) "
                       "INSERT INTO content_item(title,status,is_draft,create_time,update_time) "
                       "SELECT 'content '||i,1,i>19975,i,i FROM rows")
            db.execute("INSERT INTO content_media(title,url,mime,ext,size,create_time,update_time) "
                       "SELECT title,'/images/'||id||'.png','image/png','png',4000,63931734000000,63931734000000 FROM content_item")
            db.execute("INSERT INTO content_media_ref(media_id,content_id,ref_type) SELECT id,20000,'cover' FROM content_media")
            db.execute("INSERT INTO content_media_ref(media_id,content_id,ref_type) SELECT id,id,'body' FROM content_media")
        samples = []
        for sample in range(7):
            status, _, raw = request(port, 'GET', f'/admin/api/plugin/{xid}/bench-media?sample={sample}', cookie=cookie)
            result = json.loads(raw)
            assert status == 200 and result['result'], (status, result)
            if sample:
                samples.append(result)
        for key in ('generatedUs', 'handwrittenUs'):
            timing = median(sample[key] / sample['iterations'] for sample in samples)
            print(f'{key}: {timing:.3f} us/media page (median of 6 rounds)')
        last = samples[-1]
        print(f'{last["vm"] // last["iterations"]} SQLite VM steps per media page for both paths')


if __name__ == '__main__':
    main()
