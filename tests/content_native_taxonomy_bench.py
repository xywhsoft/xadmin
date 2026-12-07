"""Compare generated and handwritten taxonomy detail reads in a loaded plugin."""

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
    xid = 'qa.taxonomy_bench'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, body):
            status, _, raw = request(port, 'POST', path, body, cookie)
            assert status == 200 and json.loads(raw)['result'], (status, path, raw)

        admin('/admin/content/save', {'xid': xid, 'title': 'Taxonomy benchmark',
            'fields': [{'name': 'title', 'type': 'text'}, {'name': 'score', 'type': 'integer'}],
            'capabilities': [{'key': 'content.tag'}, {'key': 'content.topic'}]})
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        entry = generated / 'main.c'
        source = entry.read_text(encoding='utf-8')
        (generated / 'benchmark.inc').write_bytes(Path(__file__).with_suffix('.c').read_bytes())
        entry.write_text(source.replace('#include "write.inc"', '#include "write.inc"\n#include "benchmark.inc"')
                         .replace('static const XAdminRouteDecl CONTENT_ROUTES[] = {',
                                  'static const XAdminRouteDecl CONTENT_ROUTES[] = {\n'
                                  '\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench", TaxonomyBenchmark),'), encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})
        with closing(sqlite3.connect(site / 'data/db/plugin' / xid / 'plugin.db')) as db, db:
            db.execute('WITH RECURSIVE rows(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM rows WHERE i<10000) '
                       'INSERT INTO content_item(title,status,create_time,update_time,publish_time,f_score) '
                       "SELECT 'article '||i,1,1796000000000000,1796000000000000+i,1796000000000000,i%5 FROM rows")
            db.executemany('INSERT INTO tag(name,slug) VALUES(?,?)', [(f'tag {i}', f't-{i}') for i in range(20)])
            db.executemany('INSERT INTO topic(title,slug) VALUES(?,?)', [(f'topic {i}', f's-{i}') for i in range(10)])
            for position in range(3):
                db.execute('INSERT INTO content_tag(content_id,tag_id,sort) SELECT id,(id+?1)%20+1,?1 FROM content_item', (position,))
            for position in range(2):
                db.execute('INSERT INTO topic_content(content_id,topic_id,sort) SELECT id,(id+?1)%10+1,?1 FROM content_item', (position,))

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
