"""Compare public point authorizations in a real generated native plugin."""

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
    xid = 'qa.access_bench'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, body):
            status, _, raw = request(port, 'POST', path, body, cookie)
            assert status == 200 and json.loads(raw)['result'], (status, path, raw)

        admin('/admin/content/save', {'xid': xid, 'title': 'Access benchmark', 'fields': [{'name': 'title', 'type': 'text'}],
                                     'capabilities': [{'key': 'content.access'}]})
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        entry = generated / 'main.c'
        source = entry.read_text(encoding='utf-8')
        (generated / 'benchmark.inc').write_bytes(Path(__file__).with_suffix('.c').read_bytes())
        entry.write_text(source.replace('#include "write.inc"', '#include "write.inc"\n#include "benchmark.inc"')
                         .replace('static const XAdminRouteDecl CONTENT_ROUTES[] = {',
                                  'static const XAdminRouteDecl CONTENT_ROUTES[] = {\n'
                                  '\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench", AccessBenchmark),'), encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})

        with closing(sqlite3.connect(site / 'data/db/plugin' / xid / 'plugin.db')) as db, db:
            db.execute('WITH RECURSIVE rows(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM rows WHERE i<20001) '
                       'INSERT INTO content_item(title,status,is_draft,create_time,update_time,publish_time) '
                       "SELECT 'article '||i,1,0,1796000000000000,1796000000000000,1796000000000000 FROM rows")
            db.execute('INSERT INTO content_access_rule(content_id,access_mode,required_read_level) '
                       "SELECT id,CASE WHEN id%4=0 THEN 'private' ELSE 'level' END,10 FROM content_item WHERE id%2=0")
            db.execute("INSERT INTO content_access_rule(content_id,access_mode) VALUES(20001,'paid')")

        samples = []
        for sample in range(9):
            status, _, raw = request(port, 'GET', f'/admin/api/plugin/{xid}/bench?sample={sample}', cookie=cookie)
            result = json.loads(raw)
            assert status == 200 and result['result'], result
            if sample:
                samples.append(result)
        for key in ('generatedUs', 'handwrittenUs'):
            print(f'{key}: {median(row[key] / row["queries"] for row in samples):.3f} us/check (median of 8 rounds)')
        print(f'VM steps in each path: {samples[-1]["vmSteps"]} over {samples[-1]["queries"]} checks; zero full-scan steps')


if __name__ == '__main__':
    main()
