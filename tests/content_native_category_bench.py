"""Compare generated and handwritten indexed category queries."""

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
    xid = 'qa.category_bench'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login', {
            'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, body):
            status, _, raw = request(port, 'POST', path, body, cookie)
            assert status == 200 and json.loads(raw)['result'], (status, path, raw)

        admin('/admin/content/save', {'xid': xid, 'title': 'Category index benchmark',
            'fields': [{'name': 'title', 'type': 'text'}, {'name': 'score', 'type': 'integer'}],
            'capabilities': [{'key': 'content.category'}]})
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        entry = generated / 'main.c'
        source = entry.read_text(encoding='utf-8')
        assert '#include "write.inc"' in source and 'Category_Contents' in source
        (generated / 'benchmark.inc').write_bytes(Path(__file__).with_suffix('.c').read_bytes())
        entry.write_text(source.replace('#include "write.inc"', '#include "write.inc"\n#include "benchmark.inc"')
                         .replace('static const XAdminRouteDecl CONTENT_ROUTES[] = {',
                                  'static const XAdminRouteDecl CONTENT_ROUTES[] = {\n'
                                  '\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench", CategoryBenchmark),'), encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})
        with closing(sqlite3.connect(site / 'data/db/plugin' / xid / 'plugin.db')) as db, db:
            db.execute('WITH RECURSIVE rows(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM rows WHERE i<20000) '
                       'INSERT INTO content_item(title,status,is_draft,category_id,create_time,update_time,publish_time,f_score) '
                       "SELECT 'article '||i,1,i%3=0,i%10+1,1796000000000000,1796000000000000+i,1796000000000000,i%5 FROM rows")

        samples = []
        for sample in range(7):
            status, _, raw = request(port, 'GET', f'/admin/api/plugin/{xid}/bench?sample={sample}', cookie=cookie)
            result = json.loads(raw)
            assert status == 200 and result['result'], result
            if sample:
                samples.append(result)
        for key in ('generatedUs', 'handwrittenUs'):
            print(f'{key}: {median(row[key] / row["queries"] for row in samples):.3f} us/query (median of 6 rounds)')
        print(f'VM steps in each path: {samples[-1]["vmSteps"]} over {samples[-1]["queries"]} queries; zero scans and sorts')


if __name__ == '__main__':
    main()
