"""Validate model state transitions through the HTTP host on a disposable database."""
from contextlib import closing
import json
import sqlite3
from mainline_recovery_e2e import server, spare_port
from smoke import USER, PASSWORD, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port)
    database = site / 'data/db/main.db'
    xid = 'qa.model'
    spec = dict(xid=xid, title='Book', fields=[dict(name='title', type='text')],
                capabilities=[dict(key='content.category')])

    def sql(stmt):
        with closing(sqlite3.connect(database)) as db, db:
            return db.execute(stmt).fetchall()

    def call(path, data=None, ok=True):
        status, _, body = request(port, 'GET' if data is None else 'POST', '/admin/' + path, data, cookie, timeout=30)
        result = json.loads(body)
        assert status == 200 and result['result'] is ok, (path, status, result)
        return result.get('data')

    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]
        bad = dict(spec, fields=spec['fields'] + [dict(name='a', storage={'key': 'TITLE'})])
        assert call('content/advisor', bad)['status'] == 'error'
        call('content/save', bad, False)
        assert call('content/save', dict(spec=spec, expectedRevision=0))['revision'] == 1
        call('content/save', dict(spec=spec, expectedRevision=0), False)
        call('content/generate', dict(xid=xid, expectedRevision=2), False)
        assert not (site / 'plugin' / xid).exists()
        changed = dict(spec, title='Library')
        with closing(sqlite3.connect(database)) as reader:
            reader.execute('BEGIN')
            reader.execute('SELECT * FROM content_model').fetchall()
            call('content/save', changed, False)
            reader.rollback()
        assert sql('SELECT current_revision FROM content_model') == [(1,)]
        assert call('content/save', dict(spec=changed, expectedRevision=1))['revision'] == 2
        assert call('content/generate', dict(xid=xid, expectedRevision=2))['revision'] == 2
        switches = dict(spec, pages=dict(admin=False, public=False, detail=False, defaultSort='create_desc'))
        call('content/save', switches)
        call('content/generate', {'xid': xid})
        assert '#define CONTENT_SORT 3' in (site / 'plugin' / xid / 'generated/model.inc').read_text('utf8')
        call('plugin/enable', dict(name=xid))
        for path in ('/plugin/' + xid, '/plugin/' + xid + '/detail?id=1', '/admin/view/plugin/' + xid):
            assert request(port, 'GET', path, cookie=cookie)[0] == 404, path
        assert request(port, 'GET', '/api/plugin/' + xid + '/list')[0] == 200
        sql("CREATE TRIGGER reject_cleanup BEFORE DELETE ON content_model_pack BEGIN SELECT RAISE(ABORT,'fixture'); END")
        call('content/delete', {'xid': xid}, False)
        assert sql('SELECT status FROM content_model') == [('active',)]
        sql('DROP TRIGGER reject_cleanup')
        call('content/delete', {'xid': xid})
        assert not sql('SELECT * FROM content_model_pack')
    print('PASS model preflight, revision conflicts, busy commit rollback, deletion atomicity and retry')


if __name__ == '__main__':
    main()
