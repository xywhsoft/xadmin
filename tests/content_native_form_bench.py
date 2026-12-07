"""Compare the warmed native submit path with a handwritten prepared C version."""

from contextlib import closing
import json
from pathlib import Path
import sqlite3
from statistics import median
import time

from mainline_recovery_e2e import server, spare_port
from smoke import PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port)
    xid = 'qa.formbench'
    api = f'/admin/api/plugin/{xid}'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login',
                                {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, body):
            status, _, raw = request(port, 'POST', path, body, cookie)
            result = json.loads(raw)
            assert status == 200 and result['result'], (status, path, result)
            return result

        admin('/admin/content/save', {'xid': xid, 'title': 'Form benchmark',
              'fields': [{'name': 'title', 'type': 'text'}], 'capabilities': [{'key': 'content.form'}]})
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        with (generated / 'packs/content.form/native/form_submit.c').open('a', encoding='utf-8') as stream:
            stream.write('\n' + Path(__file__).with_suffix('.c').read_text(encoding='utf-8'))
        entry = generated / 'main.c'
        source = entry.read_text(encoding='utf-8')
        marker = 'static const XAdminRouteDecl CONTENT_ROUTES[] = {'
        assert marker in source
        entry.write_text(source.replace(marker,
            'void FormBench_Submit(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);\n' +
            marker + '\n\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench-form", FormBench_Submit),'), encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})
        content = admin(api + '/save', {'data': {'title': 'Benchmark content'}})['id']
        schema = {'fields': [{'name': 'answer', 'type': 'text', 'required': True, 'minLength': 4, 'maxLength': 80}]}
        admin(api + '/form/save', {'formKey': 'bench', 'title': 'Form', 'schemaJson': json.dumps(schema),
                                 'contentId': content, 'status': 1})
        timestamp = time.time_ns() // 1_000_000 + 62_135_596_800_000
        database = site / 'data/db/plugin' / xid / 'plugin.db'
        with closing(sqlite3.connect(database)) as db, db:
            db.execute("WITH RECURSIVE rows(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM rows WHERE i<50000) "
                       "INSERT INTO content_form_submission(form_id,content_id,ip,create_time) "
                       "SELECT 1,?,CASE WHEN i<=13 THEN '198.51.100.17' ELSE '192.0.2.'||(i%240+1) END,? FROM rows",
                       (content, timestamp))
            plan = db.execute('EXPLAIN QUERY PLAN SELECT 1 FROM content_form_submission '
                              'WHERE ip=? AND create_time>=? AND delete_time=0 LIMIT 1 OFFSET ?',
                              ('198.51.100.17', timestamp - 60_000, 19)).fetchall()
            assert any('SEARCH content_form_submission' in row[-1] and
                       'idx_form_submission_ip_time (ip=? AND create_time>?)' in row[-1] for row in plan), plan
        samples = []
        for sample in range(7):
            status, _, raw = request(port, 'GET', api + f'/bench-form?sample={sample}', cookie=cookie)
            result = json.loads(raw)
            assert status == 200 and result['result'], (status, result)
            if sample:
                samples.append(result)
        with closing(sqlite3.connect(database)) as db:
            assert db.execute('SELECT COUNT(*) FROM content_form_submission').fetchone()[0] == 50000
            assert db.execute('SELECT COUNT(*) FROM content_form_notification').fetchone()[0] == 0
            assert db.execute('SELECT COUNT(*) FROM content_background_task').fetchone()[0] == 0
        for key in ('generatedUs', 'handwrittenUs'):
            print(f'{key}: {median(sample[key] / sample["iterations"] for sample in samples):.3f} us/submission (median of 6 rounds)')
        last = samples[-1]
        print(f'{last["generatedVmSteps"] // last["iterations"]} package SQL VM steps per submission for both paths')


if __name__ == '__main__':
    main()
