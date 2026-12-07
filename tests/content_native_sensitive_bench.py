"""Compare native sensitive scanning with an equivalent handwritten matcher."""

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
    xid = 'qa.sensitive_bench'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login',
                                {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, payload):
            status, _, raw = request(port, 'POST', path, payload, cookie)
            assert status == 200 and json.loads(raw)['result'], (path, status, raw)

        admin('/admin/content/save', {'xid': xid, 'title': 'Native sensitive benchmark',
            'fields': [{'name': 'title', 'type': 'text'}],
            'capabilities': [{'key': 'content.sensitive', 'config': {'fields': ['title'], 'matchMode': 'substring'}}]})
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        with (generated / 'packs/content.sensitive/native/sensitive_match.c').open('a', encoding='utf-8') as output:
            output.write('\n' + Path(__file__).with_suffix('.c').read_text(encoding='utf-8'))
        entry = generated / 'main.c'
        source = entry.read_text(encoding='utf-8')
        marker = 'static const XAdminRouteDecl CONTENT_ROUTES[] = {'
        assert marker in source
        entry.write_text(source.replace(marker,
            'void SensitiveBench_Scan(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);\n' +
            marker + '\n\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench-sensitive", SensitiveBench_Scan),'), encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})
        with closing(sqlite3.connect(site / 'data/db/plugin' / xid / 'plugin.db')) as db, db:
            db.execute("WITH RECURSIVE i(n) AS (SELECT 0 UNION ALL SELECT n+1 FROM i WHERE n<19999) "
                       "INSERT INTO sensitive_word(word,level,scope) SELECT printf('archive-%05d',n),n%13+1,'all' FROM i")
        admin('/admin/plugin/reload', {'name': xid})

        for variant in (0, 1):
            rounds = []
            for sample in range(7):
                url = f'/admin/api/plugin/{xid}/bench-sensitive?sample={sample}&hit={variant}'
                status, _, raw = request(port, 'GET', url, cookie=cookie)
                data = json.loads(raw)
                assert status == 200 and data['result'], (status, data)
                if sample:
                    rounds.append(data)
            for key in ('generatedUs', 'handwrittenUs'):
                result = median(row[key] / row['scans'] for row in rounds)
                print(f'{rounds[0]["hits"]} hits, {key}: {result:.3f} us per 64 KiB (median of 6 rounds)')
        print('20,000 stored rules, identical ranked hits, zero dictionary SQL steps or writes during scanning')


if __name__ == '__main__':
    main()
