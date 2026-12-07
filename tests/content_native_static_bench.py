"""Compare indexed static artifact lookup and file read with prepared handwritten C."""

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
    xid = 'qa.staticbench'
    admin = f'/admin/api/plugin/{xid}'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login',
                                {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def call(method, path, body=None):
            status, _, raw = request(port, method, path, body, cookie)
            assert status == 200, (status, path, raw[:800])
            result = json.loads(raw)
            assert result['result'], (path, result)
            return result

        call('POST', '/admin/content/save', {'xid': xid, 'title': 'Static benchmark',
             'fields': [{'name': 'title', 'type': 'text'}, {'name': 'content', 'type': 'textarea'}],
             'capabilities': [{'key': 'content.static', 'config': {'autoGenerate': False}}]})
        call('POST', '/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        with (generated / 'packs/content.static/native/static_pack.c').open('a', encoding='utf-8') as stream:
            stream.write('\n' + Path(__file__).with_suffix('.c').read_text(encoding='utf-8'))
        entry = generated / 'main.c'
        source = entry.read_text(encoding='utf-8')
        marker = 'static const XAdminRouteDecl CONTENT_ROUTES[] = {'
        entry.write_text(source.replace(marker,
            'void StaticBench_Read(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);\n' +
            marker + '\n\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench-static", StaticBench_Read),'), encoding='utf-8')
        call('POST', '/admin/plugin/enable', {'name': xid})
        item = call('POST', admin + '/save', {'data': {'title': 'Static artifact', 'content': 'Artifact text. ' * 800}})['id']
        call('POST', admin + '/static/generate', {'targetId': item})
        database = site / 'data/db/plugin' / xid / 'plugin.db'
        with closing(sqlite3.connect(database)) as db, db:
            db.execute("WITH RECURSIVE ids(i) AS (SELECT 2 UNION ALL SELECT i+1 FROM ids WHERE i<20000) "
                       "INSERT INTO static_artifact(target_id,target_type,path) SELECT i,'content',printf('cold/%d.html',i) FROM ids")
        samples = []
        for sample in range(7):
            result = call('GET', admin + f'/bench-static?id={item}&sample={sample}')
            if sample:
                samples.append(result)
        for key in ('generatedUs', 'handwrittenUs'):
            timing = median(sample[key] / sample['iterations'] for sample in samples)
            print(f'{key}: {timing:.3f} us/lookup+read (median of 6 rounds)')
        last = samples[-1]
        print(f'{last["bytes"]} bytes and {last["vm"] / last["iterations"]:.2f} SQLite VM steps per read for both paths')


if __name__ == '__main__':
    main()
