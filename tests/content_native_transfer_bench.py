"""Compare the native selected-column export with independently prepared C and SQL."""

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
    xid = 'qa.transferbench'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, body):
            status, _, raw = request(port, 'POST', path, body, cookie)
            assert status == 200 and json.loads(raw)['result'], (status, path, raw)

        admin('/admin/content/save', {'xid': xid, 'title': 'Transfer benchmark',
              'fields': [{'name': 'title', 'type': 'text'}, {'name': 'score', 'type': 'number',
                          'storage': {'key': 'points', 'type': 'integer'}}, {'name': 'body', 'type': 'textarea'}],
              'capabilities': [{'key': 'content.import-export'}]})
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        with (generated / 'packs/content.import-export/native/transfer_fields.c').open('a', encoding='utf-8') as stream:
            stream.write('\n' + Path(__file__).with_suffix('.c').read_text(encoding='utf-8'))
        entry = generated / 'main.c'
        source = entry.read_text(encoding='utf-8')
        marker = 'static const XAdminRouteDecl CONTENT_ROUTES[] = {'
        assert marker in source
        signature = '(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);\n'
        entry.write_text(source.replace(marker,
            'void TransferBench_Export' + signature + 'void TransferBench_Import' + signature +
            marker + '\n\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench-export", TransferBench_Export),'
            '\n\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench-import", TransferBench_Import),'), encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})
        database = site / 'data/db/plugin' / xid / 'plugin.db'
        with closing(sqlite3.connect(database)) as db, db:
            db.execute("WITH RECURSIVE rows(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM rows WHERE i<18000) "
                       "INSERT INTO content_item(title,status,is_draft,delete_time,create_time,update_time,f_points,f_body) "
                       "SELECT 'content '||i,1,i%3=0,i%17=0,i,i,i,hex(zeroblob(1024)) FROM rows")
        for action, unit in (('export', 'page'), ('import', 'row')):
            samples = []
            for sample in range(7):
                status, _, raw = request(port, 'GET', f'/admin/api/plugin/{xid}/bench-{action}?sample={sample}', cookie=cookie)
                result = json.loads(raw)
                assert status == 200 and result['result'], (action, status, result)
                if sample:
                    samples.append(result)
            for key in ('generatedUs', 'handwrittenUs'):
                duration = median(sample[key] / sample['iterations'] for sample in samples)
                print(f'{action} {key}: {duration:.3f} us/{unit} (median of 6 rounds)')
            last = samples[-1]
            if action == 'export':
                print(f'{last["vm"] // last["iterations"]} SQLite VM steps per export page for both paths')
        with closing(sqlite3.connect(database)) as db:
            assert db.execute('SELECT COUNT(*) FROM content_item').fetchone()[0] == 18000


if __name__ == '__main__':
    main()
