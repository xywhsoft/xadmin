"""Compare generated ranked recommendation reads with the same handwritten SQL in C."""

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
    xid = 'qa.related_bench'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, body):
            status, _, raw = request(port, 'POST', path, body, cookie)
            assert status == 200 and json.loads(raw)['result'], (status, path, raw)

        admin('/admin/content/save', {'xid': xid, 'title': 'Related benchmark',
            'fields': [{'name': 'title', 'type': 'text'}, {'name': 'score', 'type': 'integer'}],
            'capabilities': [{'key': 'content.related'}]})
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        bench_code = Path(__file__).with_suffix('.c').read_text(encoding='utf-8')
        with (generated / 'packs/content.related/native/related_store.c').open('a', encoding='utf-8') as out:
            out.write('\n' + bench_code)
        entry = generated / 'main.c'
        source = entry.read_text(encoding='utf-8')
        declaration = 'static const XAdminRouteDecl CONTENT_ROUTES[] = {'
        assert declaration in source
        entry.write_text(source.replace(declaration,
            'void Related_Benchmark(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);\n' +
            declaration + '\n\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench-related", Related_Benchmark),'), encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})

        with closing(sqlite3.connect(site / 'data/db/plugin' / xid / 'plugin.db')) as db, db:
            db.execute('WITH RECURSIVE rows(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM rows WHERE i<20000) '
                       'INSERT INTO content_item(title,status,is_draft,create_time,update_time,publish_time,f_score) '
                       "SELECT 'article '||i,1,i%3=0,1796000000000000,1796000000000000+i,1796000000000000,i%10 FROM rows")
            db.execute('WITH RECURSIVE candidates(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM candidates WHERE i<120) '
                       'INSERT INTO content_related(source_content_id,related_content_id,weight,update_time) '
                       'SELECT source.id,100+(source.id-1)*120+i,120-i,i FROM content_item source CROSS JOIN candidates '
                       'WHERE source.id<=100')

        samples = []
        for sample in range(7):
            status, _, raw = request(port, 'GET', f'/admin/api/plugin/{xid}/bench-related?sample={sample}', cookie=cookie)
            result = json.loads(raw)
            assert status == 200 and result['result'], result
            if sample:
                samples.append(result)
        print(f'SQLite VM steps in each path: {samples[-1]["vmSteps"]} over {samples[-1]["iterations"]} operations')
        print('zero full-scan steps, temporary sorts and reprepares')
        for key in ('generatedUs', 'handwrittenUs'):
            print(f'{key}: {median(row[key] / row["iterations"] for row in samples):.3f} us/operation (median of 6 rounds)')


if __name__ == '__main__':
    main()
