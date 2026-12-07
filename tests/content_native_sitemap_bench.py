"""Compare native sitemap and RSS rendering with handwritten SQLite C."""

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
    xid = 'qa.sitemap_bench'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login',
                                {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, payload):
            status, _, raw = request(port, 'POST', path, payload, cookie)
            assert status == 200 and json.loads(raw)['result'], (path, status, raw)

        admin('/admin/content/save', {
            'xid': xid, 'title': 'Native sitemap benchmark',
            'fields': [{'name': 'title', 'type': 'text'},
                       {'name': 'summary', 'type': 'textarea', 'storage': {'key': 'abstract', 'type': 'text'}}],
            'capabilities': [{'key': 'content.sitemap', 'config': {'siteUrl': 'https://example.test', 'maxRssRows': 1000}}],
        })
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        with (generated / 'packs/content.sitemap/native/sitemap_document.c').open('a', encoding='utf-8') as output:
            output.write('\n' + Path(__file__).with_suffix('.c').read_text(encoding='utf-8'))
        entry = generated / 'main.c'
        source = entry.read_text(encoding='utf-8')
        marker = 'static const XAdminRouteDecl CONTENT_ROUTES[] = {'
        assert marker in source
        entry.write_text(source.replace(marker,
            'void SitemapBench_Render(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);\n' +
            marker + '\n\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench-sitemap", SitemapBench_Render),'), encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})

        with closing(sqlite3.connect(site / 'data/db/plugin' / xid / 'plugin.db')) as db, db:
            db.execute('WITH RECURSIVE rows(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM rows WHERE i<30000) '
                       'INSERT INTO content_item(title,f_abstract,status,is_draft,create_time,update_time) '
                       "SELECT 'A <title> '||i,'A summary & detail '||i,1,i%4=0,i,i FROM rows")
            plan = db.execute('EXPLAIN QUERY PLAN SELECT id FROM content_item WHERE delete_time=0 '
                              'AND is_draft=0 AND status>=1 ORDER BY update_time DESC,id DESC LIMIT 5000 OFFSET 10000').fetchall()
            assert any('USING INDEX idx_cms_public_update' in row[-1] for row in plan), plan

        for kind in ('sitemap', 'rss'):
            samples = []
            for sample in range(7):
                route = f'/admin/api/plugin/{xid}/bench-sitemap?sample={sample}&rss={int(kind == "rss")}'
                status, _, raw = request(port, 'GET', route, cookie=cookie)
                result = json.loads(raw)
                assert status == 200 and result['result'], result
                if sample:
                    samples.append(result)
            for key in ('generatedUs', 'handwrittenUs'):
                print(f'{kind} {key}: {median(row[key] / row["documents"] for row in samples):.3f} us/document (median of 6 rounds)')
            last = samples[-1]
            print(f'{kind}: {last["vmSteps"]} VM steps and {last["scanSteps"]} ordered scan steps '
                  f'in each path over {last["documents"]} documents; no sort or reprepare')


if __name__ == '__main__':
    main()
