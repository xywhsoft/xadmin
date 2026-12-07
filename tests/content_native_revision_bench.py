"""Compare snapshot recording and retention with independently prepared SQLite C."""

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
    xid = 'qa.revisionbench'
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login',
                                {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def admin(path, body):
            status, _, raw = request(port, 'POST', path, body, cookie)
            assert status == 200 and json.loads(raw)['result'], (status, path, raw[:1200])

        admin('/admin/content/save', {'xid': xid, 'title': 'Revision benchmark',
              'fields': [{'name': 'title', 'type': 'text'}, {'name': 'score', 'type': 'number', 'storage': {'type': 'integer'}}],
              'capabilities': [{'key': 'content.revision', 'config': {'maxSnapshotsPerContent': 8}}]})
        admin('/admin/content/generate', {'xid': xid})
        generated = site / 'plugin' / xid / 'generated'
        with (generated / 'packs/content.revision/native/revision_store.c').open('a', encoding='utf-8') as stream:
            stream.write('\n' + Path(__file__).with_suffix('.c').read_text(encoding='utf-8'))
        entry = generated / 'main.c'
        source = entry.read_text(encoding='utf-8')
        marker = 'static const XAdminRouteDecl CONTENT_ROUTES[] = {'
        assert marker in source and '#define CONTENT_PACK_BEFORE_SNAPSHOT' not in source
        assert '#define CONTENT_PACK_WRITE_SNAPSHOTS 1' in (generated / 'model.inc').read_text(encoding='utf-8')
        entry.write_text(source.replace(marker,
            'void RevisionBench_Record(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);\n' +
            marker + '\n\tCONTENT_RESTRICTED(CONTENT_ADMIN_API "/bench-revision", RevisionBench_Record),'), encoding='utf-8')
        admin('/admin/plugin/enable', {'name': xid})
        database = site / 'data/db/plugin' / xid / 'plugin.db'
        with closing(sqlite3.connect(database)) as db, db:
            db.execute("WITH RECURSIVE rows(i) AS (SELECT 0 UNION ALL SELECT i+1 FROM rows WHERE i<19999) "
                       "INSERT INTO content_revision(content_id,revision_no,title,action) SELECT i/8+1,i%8+1,'archive','save' FROM rows")
        samples = []
        for sample in range(7):
            status, _, raw = request(port, 'GET', f'/admin/api/plugin/{xid}/bench-revision?sample={sample}', cookie=cookie)
            result = json.loads(raw)
            assert status == 200 and result['result'], (status, result)
            if sample:
                samples.append(result)
        for key in ('generatedUs', 'handwrittenUs'):
            timing = median(sample[key] / sample['iterations'] for sample in samples)
            print(f'{key}: {timing:.3f} us/snapshot (median of 6 rounds)')
        last = samples[-1]
        print(f'{last["vm"] // last["iterations"]} SQLite VM steps per snapshot for both paths')
        with closing(sqlite3.connect(database)) as db:
            assert db.execute('SELECT COUNT(*) FROM content_revision').fetchone()[0] == 20000


if __name__ == '__main__':
    main()
