"""Compare like transactions and view ranking with equivalent handwritten SQLite C."""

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
    xid = 'qa.metric_bench'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, body):
            status, _, raw = request(port, 'POST', path, body, cookie)
            assert status == 200 and json.loads(raw)['result'], (status, path, raw)

        admin('/admin/content/save', {'xid': xid, 'title': 'Metric benchmarks', 'fields': [{'name': 'title', 'type': 'text'}],
            'capabilities': [{'key': 'content.like'}, {'key': 'content.view-stat'}]})
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        code = Path(__file__).with_suffix('.c').read_text(encoding='utf-8')
        for package, filename, define in (('content.like', 'like.c', '#define METRIC_BENCH_LIKE 1\n'),
                                          ('content.view-stat', 'view_public.c', '')):
            with (generated / 'packs' / package / 'native' / filename).open('a', encoding='utf-8') as output:
                output.write('\n' + define + code)
        entry = generated / 'main.c'
        signature = '(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);\n'
        source = entry.read_text(encoding='utf-8')
        entry.write_text(source.replace('static const XAdminRouteDecl CONTENT_ROUTES[] = {',
            'void Like_Benchmark' + signature + 'void View_Benchmark' + signature +
            'static const XAdminRouteDecl CONTENT_ROUTES[] = {\n'
            '\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench-like", Like_Benchmark),\n'
            '\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench-rank", View_Benchmark),'), encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})

        with closing(sqlite3.connect(site / 'data/db/plugin' / xid / 'plugin.db')) as db, db:
            db.execute('WITH RECURSIVE rows(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM rows WHERE i<20000) '
                       'INSERT INTO content_item(title,status,is_draft,create_time,update_time,publish_time) '
                       "SELECT 'article '||i,1,i%3=0,1796000000000000,1796000000000000+i,1796000000000000 FROM rows")
            db.execute('INSERT INTO view_counter(content_id,view_count,unique_view_count,last_view_time) '
                       'SELECT id,20001-id,1,63931635900000+id FROM content_item')
            db.execute("INSERT INTO like_record(content_id,actor_key,status) SELECT id,'benchmark',0 FROM content_item WHERE id<=100")
            db.execute('INSERT INTO like_counter(content_id,like_count) SELECT id,0 FROM content_item WHERE id<=100')

        for kind in ('like', 'rank'):
            samples = []
            for sample in range(7):
                status, _, raw = request(port, 'GET', f'/admin/api/plugin/{xid}/bench-{kind}?sample={sample}', cookie=cookie)
                result = json.loads(raw)
                assert status == 200 and result['result'], (kind, result)
                if sample:
                    samples.append(result)
            print(f'{kind} SQLite VM steps in each path: {samples[-1]["vmSteps"]} over {samples[-1]["iterations"]} operations')
            if kind == 'rank':
                print(f'rank index advances per query: {samples[-1]["orderedSteps"] // samples[-1]["iterations"]}, zero sorts and reprepares')
            for key in ('generatedUs', 'handwrittenUs'):
                print(f'{kind} {key}: {median(row[key] / row["iterations"] for row in samples):.3f} us/operation (median of 6 rounds)')


if __name__ == '__main__':
    main()
