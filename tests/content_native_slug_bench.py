"""Compare native fixed-link lookup with equivalent handwritten SQLite C."""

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
    xid = 'qa.slug_bench'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login',
                                {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, body):
            status, _, raw = request(port, 'POST', path, body, cookie)
            assert status == 200 and json.loads(raw)['result'], (path, status, raw)

        admin('/admin/content/save', {'xid': xid, 'title': 'Native fixed-link benchmark',
            'fields': [{'name': 'title', 'type': 'text'}], 'capabilities': [{'key': 'content.slug'}]})
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        with (generated / 'packs/content.slug/native/slug_routes.c').open('a', encoding='utf-8') as output:
            output.write('\n#include <stdio.h>\n' + Path(__file__).with_suffix('.c').read_text(encoding='utf-8'))
        entry = generated / 'main.c'
        source = entry.read_text(encoding='utf-8')
        marker = 'static const XAdminRouteDecl CONTENT_ROUTES[] = {'
        assert marker in source
        entry.write_text(source.replace(marker,
            'void SlugBench_Resolve(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);\n' +
            marker + '\n\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench-slug", SlugBench_Resolve),'), encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})

        with closing(sqlite3.connect(site / 'data/db/plugin' / xid / 'plugin.db')) as db, db:
            db.execute('WITH RECURSIVE items(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM items WHERE i<20000) '
                       'INSERT INTO content_item(title,f_slug,status,is_draft,create_time,update_time,publish_time) '
                       "SELECT 'article '||i,'item-'||i,1,i%3=0,1796000000000000,1796000000000000+i,1796000000000000 FROM items")
            plan = db.execute("EXPLAIN QUERY PLAN SELECT title FROM content_item WHERE delete_time=0 AND is_draft=0 AND status>=1 "
                              "AND f_slug=? AND f_slug<>'' ORDER BY id LIMIT 1", ('item-10',)).fetchall()
            assert any('SEARCH content_item USING INDEX idx_cms_key_f_slug' in step[-1] for step in plan), plan

        samples = []
        for n in range(7):
            status, _, raw = request(port, 'GET', f'/admin/api/plugin/{xid}/bench-slug?sample={n}', cookie=cookie)
            result = json.loads(raw)
            assert status == 200 and result['result'], result
            if n:
                samples.append(result)
        for key in ('generatedUs', 'handwrittenUs'):
            print(f'{key}: {median(row[key] / row["reads"] for row in samples):.3f} us/read (median of 6 rounds)')
        last = samples[-1]
        print(f'{last["vmSteps"]} VM steps in each path over {last["reads"]} lookups; zero scan steps, sorts and reprepares')


if __name__ == '__main__':
    main()
