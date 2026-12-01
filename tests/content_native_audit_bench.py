"""Compare generated and handwritten orchestration of the same audited C write."""

import json
from pathlib import Path
from statistics import median

from mainline_recovery_e2e import server, spare_port
from smoke import PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port)
    xid = 'qa.audit_bench'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login', {
            'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, body):
            status, _, raw = request(port, 'POST', path, body, cookie)
            assert status == 200 and json.loads(raw)['result'], (status, path, raw)

        admin('/admin/content/save', {'xid': xid, 'title': 'Audit write benchmark',
            'fields': [{'name': 'title', 'type': 'text'}, {'name': 'score', 'type': 'integer'}],
            'capabilities': [{'key': 'content.audit-log'}]})
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        entry = generated / 'main.c'
        source = entry.read_text(encoding='utf-8')
        assert '#include "write.inc"' in source and 'AuditLog_AfterWrite(db, mutation)' in source
        (generated / 'benchmark.inc').write_bytes(Path(__file__).with_suffix('.c').read_bytes())
        entry.write_text(source.replace('#include "write.inc"', '#include "write.inc"\n#include "benchmark.inc"')
                         .replace('static const XAdminRouteDecl CONTENT_ROUTES[] = {',
                                  'static const XAdminRouteDecl CONTENT_ROUTES[] = {\n'
                                  '\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench", AuditBenchRequest),'), encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})

        samples = []
        for sample in range(7):
            status, _, raw = request(port, 'GET', f'/admin/api/plugin/{xid}/bench?sample={sample}', cookie=cookie)
            result = json.loads(raw)
            assert status == 200 and result['result'], result
            if sample:
                samples.append(result)
        for key in ('generatedUs', 'handwrittenUs'):
            print(f'{key}: {median(row[key] / row["writes"] for row in samples):.3f} us/write (median of 6 rounds)')
        print(f'SQL statements per audited insert: {samples[-1]["statements"]} in both cases')


if __name__ == '__main__':
    main()
