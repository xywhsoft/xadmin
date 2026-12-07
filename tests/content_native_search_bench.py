"""Measure indexed search against handwritten SQL C and unindexed candidate matching."""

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
    xid = 'qa.search_bench'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login',
                                {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, args):
            status, _, raw = request(port, 'POST', path, args, cookie)
            assert status == 200 and json.loads(raw)['result'], (path, status, raw)

        admin('/admin/content/save', {'xid': xid, 'title': 'Native search benchmark',
            'fields': [{'name': 'title', 'type': 'text'}], 'capabilities': [{'key': 'content.search'}]})
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        with (generated / 'packs/content.search/native/search_query.c').open('a', encoding='utf-8') as output:
            output.write('\n' + Path(__file__).with_suffix('.c').read_text(encoding='utf-8'))
        entry = generated / 'main.c'
        source = entry.read_text(encoding='utf-8')
        marker = 'static const XAdminRouteDecl CONTENT_ROUTES[] = {'
        assert marker in source
        entry.write_text(source.replace(marker,
            'void SearchBench_Query(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);\n' +
            marker + '\n\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench-search", SearchBench_Query),'), encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})
        database = site / 'data/db/plugin' / xid / 'plugin.db'
        with closing(sqlite3.connect(database)) as db, db:
            db.execute('WITH RECURSIVE rows(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM rows WHERE i<20000) '
                       'INSERT INTO content_item(title,status,create_time,update_time) '
                       "SELECT CASE WHEN i%4000=0 THEN 'quartz notes interleave' ELSE 'reference archive' END,1,i,i FROM rows")
        admin('/admin/plugin/reload', {'name': xid})
        with closing(sqlite3.connect(database)) as db:
            plan = db.execute("EXPLAIN QUERY PLAN SELECT count(*) FROM content_search_gram g "
                              "CROSS JOIN content_search_index idx ON idx.content_id=g.content_id "
                              "CROSS JOIN content_item ON content_item.id=g.content_id WHERE g.gram=? AND idx.title LIKE ?",
                              (int.from_bytes(b'ave', 'big'), '%quartz%interleave%')).fetchall()
            assert any('SEARCH g USING PRIMARY KEY (gram=?)' in row[-1] for row in plan), plan
        samples = []
        for sample in range(7):
            status, _, raw = request(port, 'GET', f'/admin/api/plugin/{xid}/bench-search?sample={sample}', cookie=cookie)
            data = json.loads(raw)
            assert status == 200 and data['result'], (status, data)
            if sample:
                samples.append(data)
        for key, count in [('generatedUs', 'queryCount'), ('handwrittenUs', 'queryCount'), ('fallbackUs', 'fallbackCount')]:
            timing = median(sample[key] / sample[count] for sample in samples)
            print(f'{key}: {timing:.3f} us/query (median of 6 rounds)')
        sample = samples[-1]
        for steps, count in [('vmSteps', 'queryCount'), ('handwrittenVmSteps', 'queryCount'), ('fallbackVmSteps', 'fallbackCount')]:
            print(f'{steps}: {sample[steps] / sample[count]:.0f} SQLite VM steps/query')


if __name__ == '__main__':
    main()
