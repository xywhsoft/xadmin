"""Compare generated workflow approval with independent prepared SQLite C."""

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
    xid = 'qa.workflowbench'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login',
                                {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, body):
            status, _, raw = request(port, 'POST', path, body, cookie)
            assert status == 200 and json.loads(raw)['result'], (status, path, raw[:1200])

        admin('/admin/content/save', {'xid': xid, 'title': 'Workflow benchmark',
              'policies': {'statusFlow': 'draft-review-published'},
              'fields': [{'name': 'title', 'type': 'text'}, {'name': 'body', 'type': 'textarea'},
                         {'name': 'status', 'type': 'number', 'storage': {'type': 'integer'}},
                         {'name': 'publishedAt', 'type': 'number', 'storage': {'type': 'integer'}}],
              'capabilities': [{'key': 'content.workflow', 'config': {'schedulePollSeconds': 0}}]})
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        with (generated / 'packs/content.workflow/native/workflow_actions.c').open('a', encoding='utf-8') as stream:
            stream.write('\n' + Path(__file__).with_suffix('.c').read_text(encoding='utf-8'))
        entry = generated / 'main.c'
        source = entry.read_text(encoding='utf-8')
        marker = 'static const XAdminRouteDecl CONTENT_ROUTES[] = {'
        assert marker in source and '#define CONTENT_PACK_STATE_WRITES 1' in source
        entry.write_text(source.replace(marker,
            'void WorkflowBench_Approve(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);\n' +
            marker + '\n\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench-workflow", WorkflowBench_Approve),'), encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})
        database = site / 'data/db/plugin' / xid / 'plugin.db'
        with closing(sqlite3.connect(database)) as db, db:
            db.execute("WITH RECURSIVE rows(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM rows WHERE i<20000) "
                       "INSERT INTO content_item(id,title,status,f_body,create_time) "
                       "SELECT i,'Benchmark',1,'Unchanged text',0 FROM rows")
        samples = []
        for sample in range(7):
            status, _, raw = request(port, 'GET', f'/admin/api/plugin/{xid}/bench-workflow?sample={sample}', cookie=cookie)
            result = json.loads(raw)
            assert status == 200 and result['result'], (status, result)
            if sample:
                samples.append(result)
        for key in ('generatedUs', 'handwrittenUs'):
            timing = median(sample[key] / sample['iterations'] for sample in samples)
            print(f'{key}: {timing:.3f} us/approval (median of 6 rounds)')
        print(f'{samples[-1]["vm"] // samples[-1]["iterations"]} SQLite VM steps per approval for both paths')
        with closing(sqlite3.connect(database)) as db:
            assert db.execute('SELECT count(*) FROM content_item WHERE status=1').fetchone() == (20000,)
            assert db.execute('SELECT count(*) FROM content_workflow_log').fetchone() == (0,)


if __name__ == '__main__':
    main()
