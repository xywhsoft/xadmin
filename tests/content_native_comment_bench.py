"""Compare generated and handwritten approved-comment reads in XS."""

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
    xid = 'qa.comment_bench'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, body):
            status, _, raw = request(port, 'POST', path, body, cookie)
            assert status == 200 and json.loads(raw)['result'], (status, path, raw)

        admin('/admin/content/save', {'xid': xid, 'title': 'Comment benchmark',
            'fields': [{'name': 'title', 'type': 'text'}], 'capabilities': [{'key': 'content.comment'}]})
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        package = generated / 'packs/content.comment/native'
        (package / 'benchmark.inc').write_bytes(Path(__file__).with_suffix('.c').read_bytes())
        with (package / 'comment_public.c').open('a', encoding='utf-8') as source:
            source.write('\n#include "benchmark.inc"\n')
        entry = generated / 'main.c'
        source = entry.read_text(encoding='utf-8')
        entry.write_text(source.replace('static const XAdminRouteDecl CONTENT_ROUTES[] = {',
            'void Comment_Benchmark(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);\n'
            'static const XAdminRouteDecl CONTENT_ROUTES[] = {\n'
            '\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench", Comment_Benchmark),'), encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})

        with closing(sqlite3.connect(site / 'data/db/plugin' / xid / 'plugin.db')) as db, db:
            db.execute('WITH RECURSIVE rows(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM rows WHERE i<20000) '
                       'INSERT INTO comment_item(content_id, author_name, body, status, create_time, delete_time) '
                       "SELECT i%100+1, 'author '||i, 'comment text '||i, (i/100)%3<>0, 63931635900000+i, "
                       'CASE WHEN (i/100)%17=0 THEN 63931635900000 ELSE 0 END FROM rows')

        samples = []
        for sample in range(7):
            status, _, raw = request(port, 'GET', f'/admin/api/plugin/{xid}/bench?sample={sample}', cookie=cookie)
            result = json.loads(raw)
            assert status == 200 and result['result'], result
            if sample:
                samples.append(result)
        for key in ('generatedUs', 'handwrittenUs'):
            print(f'{key}: {median(row[key] / row["queries"] for row in samples):.3f} us/read (median of 6 rounds)')
        print(f'VM steps in each path: {samples[-1]["vmSteps"]} over {samples[-1]["queries"]} queries; zero scans, sorts and reprepares')


if __name__ == '__main__':
    main()
