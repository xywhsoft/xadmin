"""Compare native redirect hits with equivalent handwritten SQLite C."""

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
    xid = 'qa.redirect_bench'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login',
                                {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, body):
            status, _, raw = request(port, 'POST', path, body, cookie)
            assert status == 200 and json.loads(raw)['result'], (path, status, raw)

        admin('/admin/content/save', {'xid': xid, 'title': 'Native redirect benchmark',
            'fields': [{'name': 'title', 'type': 'text'}], 'capabilities': [{'key': 'content.redirect'}]})
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        with (generated / 'packs/content.redirect/native/redirect_routes.c').open('a', encoding='utf-8') as output:
            output.write('\n#include <stdio.h>\n' + Path(__file__).with_suffix('.c').read_text(encoding='utf-8'))
        entry = generated / 'main.c'
        source = entry.read_text(encoding='utf-8')
        marker = 'static const XAdminRouteDecl CONTENT_ROUTES[] = {'
        assert marker in source
        entry.write_text(source.replace(marker,
            'void RedirectBench_Run(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);\n' +
            marker + '\n\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench-redirect", RedirectBench_Run),'), encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})

        database = site / 'data/db/plugin' / xid / 'plugin.db'
        with closing(sqlite3.connect(database)) as db, db:
            db.execute('WITH RECURSIVE rows(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM rows WHERE i<20000) '
                       "INSERT INTO content_redirect(source_path,target_url,content_id) SELECT '/old/'||i,'/destination',0 FROM rows")
            plan = db.execute("EXPLAIN QUERY PLAN UPDATE content_redirect SET hit_count=hit_count+1 "
                              "WHERE source_path=? AND status=1 AND delete_time=0 "
                              "AND (content_id IS NULL OR content_id=0 OR EXISTS(SELECT 1 FROM content_item WHERE content_item.delete_time=0 "
                              "AND content_item.is_draft=0 AND content_item.status>=1 "
                              "AND content_item.id=content_redirect.content_id)) RETURNING id", ('/old/10',)).fetchall()
            assert any('SEARCH content_redirect USING INDEX idx_content_redirect' in step[-1] for step in plan), plan

        samples = []
        for n in range(7):
            status, _, raw = request(port, 'GET', f'/admin/api/plugin/{xid}/bench-redirect?sample={n}', cookie=cookie)
            result = json.loads(raw)
            assert status == 200 and result['result'], result
            if n:
                samples.append(result)
        with closing(sqlite3.connect(database)) as db:
            assert db.execute('SELECT sum(hit_count) FROM content_redirect').fetchone()[0] == 0
        for key in ('generatedUs', 'handwrittenUs'):
            print(f'{key}: {median(row[key] / row["reads"] for row in samples):.3f} us/hit (median of 6 rounds)')
        last = samples[-1]
        print(f'{last["vmSteps"]} VM steps in each path over {last["reads"]} hits; zero scan steps, sorts and reprepares')


if __name__ == '__main__':
    main()
