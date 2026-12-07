"""Compare generated and handwritten C detail reads inside an isolated xs plugin."""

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
    xid = 'qa.core_bench'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login', {
            'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, body):
            status, _, raw = request(port, 'POST', path, body, cookie)
            assert status == 200 and json.loads(raw)['result'], (path, status, raw)

        admin('/admin/content/save', {'xid': xid, 'title': 'Native detail benchmark', 'fields': [
            {'name': 'title', 'type': 'text'}, {'name': 'summary', 'type': 'text'},
            {'name': 'stars', 'type': 'integer'}]})
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        entry = generated / 'main.c'
        main_source = entry.read_text(encoding='utf-8')
        assert '#include "detail.inc"' in main_source and '#undef CONTENT_ROUTE' in main_source
        (generated / 'benchmark.inc').write_bytes(Path(__file__).with_suffix('.c').read_bytes())
        entry.write_text(main_source.replace('#include "detail.inc"', '#include "detail.inc"\n#include "benchmark.inc"')
                         .replace('static const XAdminRouteDecl CONTENT_ROUTES[] = {',
                                  'static const XAdminRouteDecl CONTENT_ROUTES[] = {\n'
                                  '\tCONTENT_ROUTE(CONTENT_PUBLIC_API "/bench", Bench_Detail),'), encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})
        with closing(sqlite3.connect(site / 'data/db/plugin' / xid / 'plugin.db')) as database:
            with database:
                database.execute('WITH RECURSIVE items(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM items WHERE i<10000) '
                                 'INSERT INTO content_item(title,status,create_time,update_time,publish_time,f_summary,f_stars) '
                                 "SELECT 'article '||i,1,1796000000000000,1796000000000000,1796000000000000,'summary '||i,i%5 FROM items")

        samples = []
        for sample in range(7):
            status, _, raw = request(port, 'GET', f'/api/plugin/{xid}/bench?sample={sample}')
            result = json.loads(raw)
            assert status == 200 and result['result'], result
            if sample:
                samples.append(result)
        for key in ('nativeUs', 'handwrittenUs', 'prepareEachUs'):
            print(f'{key}: {median(row[key] / row["reads"] for row in samples):.3f} us/read (median of 6 rounds)')
        last = samples[-1]
        print(f'VM steps/read: {last["nativeVmSteps"] / last["reads"]:.0f}; '
              f'native reprepares={last["nativeReprepares"]}; fullscan steps={last["nativeFullscanSteps"]}')


if __name__ == '__main__':
    main()
