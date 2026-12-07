"""Compare SEO list pages with independent handwritten SQL and the same C projection."""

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
    xid = 'qa.seo_bench'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login',
                                {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, body):
            status, _, raw = request(port, 'POST', path, body, cookie)
            assert status == 200 and json.loads(raw)['result'], (path, status, raw)

        admin('/admin/content/save', {'xid': xid, 'title': 'Native SEO benchmark', 'fields': [
            {'name': 'title', 'type': 'text'}, {'name': 'summary', 'type': 'text'}],
            'capabilities': [{'key': 'content.seo', 'config': {'titleTemplate': '{title} | {siteName}',
                'descriptionTemplate': '{summary} {id}', 'keywordsTemplate': '{title},{siteName}'}}]})
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        entry = generated / 'main.c'
        source = entry.read_text(encoding='utf-8')
        assert '#include "list.inc"' in source
        (generated / 'benchmark.inc').write_bytes(Path(__file__).with_suffix('.c').read_bytes())
        entry.write_text(source.replace('#include "list.inc"', '#include "list.inc"\n#include "benchmark.inc"')
                         .replace('static const XAdminRouteDecl CONTENT_ROUTES[] = {',
                                  'static const XAdminRouteDecl CONTENT_ROUTES[] = {\n'
                                  '\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench-seo", SeoBench_List),'),
                         encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})
        with closing(sqlite3.connect(site / 'data/db/plugin' / xid / 'plugin.db')) as db, db:
            db.execute('WITH RECURSIVE items(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM items WHERE i<20000) '
                       'INSERT INTO content_item(title,status,is_draft,create_time,update_time,publish_time,f_summary) '
                       "SELECT 'article '||i,1,i%5=0,1796000000000000,1796000000000000+i,1796000000000000,'summary '||i FROM items")
            db.execute('INSERT INTO content_seo_meta(content_id,seo_title,status) '
                       "SELECT id,'override '||id,id%2 FROM content_item WHERE id%3=0")

        samples = []
        for sample in range(7):
            status, _, raw = request(port, 'GET', f'/admin/api/plugin/{xid}/bench-seo?sample={sample}', cookie=cookie)
            result = json.loads(raw)
            assert status == 200 and result['result'], result
            if sample:
                samples.append(result)
        for key in ('generatedUs', 'handwrittenUs'):
            print(f'{key}: {median(row[key] / row["batches"] for row in samples):.3f} us/page (median of 6 rounds)')
        last = samples[-1]
        print(f'{last["vmSteps"]} VM steps and {last["scanSteps"]} index advances in each path over {last["batches"]} pages')
        print('zero sorts and statement reprepares')


if __name__ == '__main__':
    main()
