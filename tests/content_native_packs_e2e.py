"""Build and load a model with native C capability packages."""

import json
import sqlite3
from contextlib import closing

from mainline_recovery_e2e import server, spare_port
from smoke import PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port)
    model_id = 'qa.native_pack_model'
    field_pack = 'qa.score'
    code_pack = 'qa.native_comment'
    failure_pack = 'qa.failed_start'
    target = site / 'plugin' / model_id

    def install(name, native, dependencies=()):
        package = site / 'content/capability-pack' / name
        package.mkdir()
        (package / 'pack.json').write_text(json.dumps({
            'formatVersion': 1, 'packId': name, 'name': name, 'title': name,
            'version': '1.0.0', 'native': dict(native, version=1),
            'requires': {'packs': list(dependencies)},
        }), encoding='utf-8')
        return package

    fields = install(field_pack, {'order': 10, 'sources': ['first.c', 'second.c'], 'fields': [
        {'name': 'score', 'title': 'Score', 'type': 'integer', 'defaultValue': 4},
    ]})
    # Third-party sources stay isolated unless the pack explicitly opts in.
    (fields / 'first.c').write_text('#define QA_LOCAL 1\n', encoding='utf-8')
    (fields / 'second.c').write_text('#ifdef QA_LOCAL\n#error unexpected shared macros\n#endif\n', encoding='utf-8')
    failure = install(failure_pack, {'order': 30, 'headers': ['fail.h'], 'start': 'TestFailedStart',
                                    'migrations': [{'version': 1, 'file': 'fail.sql'}]}, [code_pack])
    (failure / 'fail.h').write_text('''static bool TestFailedStart(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
    (void)db; (void)handle; (void)xid;
    return false;
}
''', encoding='utf-8')
    (failure / 'fail.sql').write_text('CREATE TABLE failed_start_probe(id INTEGER);', encoding='utf-8')
    package = install(code_pack, {
        'order': 20, 'headers': ['code/comment.h'], 'unityBuild': True, 'sources': ['code/score.c', 'code/comment.c'],
        'files': ['view/comment.html'], 'publicFiles': ['assets/comment.css'],
        'migrations': [{'version': 1, 'file': 'schema.sql'}],
        'configure': 'TestCommentConfigure',
        'start': 'TestCommentStart', 'stop': 'TestCommentStop',
        'afterWrite': 'TestCommentRecord',
        'routes': [{'scope': 'public', 'path': '/comment/proof', 'handler': 'TestCommentProof'},
                   {'scope': 'admin', 'path': '/comment/direct-save', 'handler': 'TestCommentDirectSave'}],
    }, [field_pack])
    header = package / 'code/comment.h'
    (package / 'instance.xform.json').write_text(json.dumps({'groups': [{'fields': [
        {'name': 'expectedScore', 'type': 'number', 'value': 3},
        {'name': 'schemaVersion', 'type': 'number', 'value': 1},
    ]}]}), encoding='utf-8')
    schema = package / 'schema.sql'
    schema.write_text('CREATE TABLE comment_proof(id INTEGER PRIMARY KEY); INSERT INTO comment_proof VALUES(1);'
                      'CREATE TABLE comment_changes(content_id INTEGER NOT NULL);', encoding='utf-8')
    header.parent.mkdir()
    (package / 'code/score.c').write_text('#define QA_SCORE 4\n', encoding='utf-8')
    header.write_text('''#include "content_pack.h"
bool TestCommentConfigure(const xvalue* options);
bool TestCommentStart(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void TestCommentStop(void);
const char* TestCommentRecord(sqlite3* db, const ContentMutation* mutation);
void TestCommentProof(XS_ServerObject server, XS_HostObject host, XS_RequestObject req,
                      XS_ResponseObject resp, xvalue* session);
void TestCommentDirectSave(XS_ServerObject server, XS_HostObject host, XS_RequestObject req,
                           XS_ResponseObject resp, xvalue* session);
''', encoding='utf-8')
    (package / 'code/comment.c').write_text('''#include "comment.h"
#include "value_util.h"

static sqlite3_stmt* Proof;
static sqlite3_stmt* Record;
static int64 ExpectedScore;

bool TestCommentConfigure(const xvalue* options)
{
    ExpectedScore = ValueInt(options, "expectedScore");
    return ExpectedScore == QA_SCORE && ValueInt(options, "schemaVersion") == 1 && ValueBool(options, "globalOption");
}

bool TestCommentStart(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
    (void)handle; (void)xid;
    return sqlite3_prepare_v2(db, "SELECT f_score FROM content_item WHERE id IN (SELECT id FROM comment_proof)",
                              -1, &Proof, NULL) == SQLITE_OK &&
           sqlite3_prepare_v2(db, "INSERT INTO comment_changes VALUES(?)", -1, &Record, NULL) == SQLITE_OK;
}

void TestCommentStop(void)
{
    sqlite3_finalize(Proof);
    sqlite3_finalize(Record);
    Proof = NULL;
    Record = NULL;
}

const char* TestCommentRecord(sqlite3* db, const ContentMutation* mutation)
{
    if (sqlite3_get_autocommit(db)) return "missing transaction";
    bool ok = sqlite3_bind_int64(Record, 1, mutation->id) == SQLITE_OK && sqlite3_step(Record) == SQLITE_DONE;
    sqlite3_reset(Record);
    const char* title = ValueText(mutation->data, "title");
    if (!ok || (title && !strcmp(title, "reject"))) return "deliberate package rejection";
    return NULL;
}

void TestCommentProof(XS_ServerObject server, XS_HostObject host, XS_RequestObject req,
                      XS_ResponseObject resp, xvalue* session)
{
    (void)server; (void)host; (void)req; (void)session;
    bool valid = sqlite3_step(Proof) == SQLITE_ROW && sqlite3_column_int(Proof, 0) == ExpectedScore;
    sqlite3_reset(Proof);
    xsHttpReplyAuto(resp, valid ? 200 : 500, "Content-Type: text/plain\\r\\n", "comment.c", 0);
}

void TestCommentDirectSave(XS_ServerObject server, XS_HostObject host, XS_RequestObject req,
                           XS_ResponseObject resp, xvalue* session)
{
    (void)server; (void)host;
    xvalue* data = ValueObject();
    ContentMutation mutation = {.kind = CONTENT_SAVE_ITEM, .data = data, .request = req, .session = session};
    bool ok = xsReqMethodID(req) == XHTTP_METHOD_POST && data && ValueSetText(data, "title", "external write") &&
              Content_ApplyMutation(&mutation);
    xrtValueRelease(data);
    xsHttpReplyAuto(resp, ok ? 200 : 500, "Content-Type: application/json\\r\\n",
                   ok ? "{\\"result\\":true}" : "{\\"result\\":false}", 0);
}
''', encoding='utf-8')
    for path, data in [('view/comment.html', b'<section>Comment</section>'), ('assets/comment.css', b'.comment { color: navy; }')]:
        file = package / path
        file.parent.mkdir()
        file.write_bytes(data)

    model = {'xid': model_id, 'title': 'Native packages', 'fields': [{'name': 'title', 'type': 'text'}],
             'capabilities': [{'key': code_pack, 'config': {'expectedScore': 4, 'internalSetting': 'fixture-private-value'}},
                              {'key': field_pack}]}
    log = site / 'mainline-recovery.log'
    try:
        with server(site, port):
            _, headers, _ = request(port, 'POST', '/admin/login', {
                'username': USER, 'password': client_hash(USER, PASSWORD)})
            cookie = headers['Set-Cookie'].split(';')[0]

            def call(method, path, body=None, success=True):
                status, _, raw = request(port, method, path, body, cookie)
                data = json.loads(raw)
                assert status == 200 and data['result'] is success, (path, status, data)
                return data

            def build(success=True):
                return call('POST', '/admin/content/generate', {'xid': model_id}, success=success)

            call('POST', '/admin/content/pack/options', {'packId': code_pack, 'options': {'expectedScore': 99, 'globalOption': True}})
            call('POST', '/admin/content/save', model)
            # The schema creates tables unconditionally. A lost marker must roll it back before retry.
            original = schema.read_bytes()
            schema.write_bytes(original + b'CREATE TRIGGER omit_version BEFORE INSERT ON content_pack_migration '
                                          b'BEGIN SELECT RAISE(IGNORE); END;')
            build()
            call('POST', '/admin/plugin/enable', {'name': model_id}, success=False)
            schema.write_bytes(original)
            output = json.loads(build()['data']['outputJson'])['files']
            prefix = f'generated/packs/{code_pack}/'
            private_files = ['code/score.c', 'code/comment.h', 'code/comment.c', 'view/comment.html', 'schema.sql']
            assert all(f'{prefix}{path}' in output for path in private_files)
            assert all((target / prefix / path).read_bytes() == (package / path).read_bytes() for path in private_files)
            css = f'content-packs/{code_pack}/assets/comment.css'
            assert f'static/{css}' in output and (target / 'static' / css).is_file()
            source = (target / 'generated/main.c').read_text(encoding='utf-8')
            assert f'#include "packs/{code_pack}/code/comment.h"' in source and 'sqlite3_step(Proof)' not in source
            # A second key must not overwrite schemaVersion after a C string truncation.
            form = (package / 'instance.xform.json').read_text(encoding='utf-8')
            bad = dict(json.loads(form), fields=[dict(name='schemaVersion\0suffix', default=99)])
            with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
                update = 'UPDATE content_pack SET instance_form_json=? WHERE pack_id=?'
                with db:
                    db.execute(update, (json.dumps(bad), code_pack))
                assert 'data' not in call('GET', '/admin/content/pack/form?packId=' + code_pack, success=False)
                assert call('POST', '/admin/content/advisor', model)['data']['errorCount']
                assert 'configure' in build(success=False)['message']
                assert (target / 'generated/main.c').read_text(encoding='utf-8') == source
                with db:
                    db.execute(update, (form, code_pack))
            manifest = target / 'plugin.json'
            metadata = json.loads(manifest.read_bytes())
            assert metadata['runtime']['contentEngine'] == 'native-core'
            grouped = [prefix + 'code/score.c', prefix + 'code/comment.c']
            separate = [f'generated/packs/{field_pack}/{file}.c' for file in ('first', 'second')]
            assert metadata['build']['sources'] == ['generated/main.c', *separate, *grouped]
            assert metadata['build']['sourceGroups'] == dict.fromkeys(grouped, code_pack)
            call('POST', '/admin/plugin/enable', {'name': model_id})
            for endpoint in ('meta', 'contracts'):
                assert b'fixture-private-value' not in request(port, 'GET', f'/api/plugin/{model_id}/{endpoint}')[2]
            id_ = call('POST', f'/admin/api/plugin/{model_id}/save', {'data': {'title': 'Native post'}})['id']
            assert call('GET', f'/api/plugin/{model_id}/detail?id={id_}')['data']['data']['score'] == 4
            failed_write = call('POST', f'/admin/api/plugin/{model_id}/save', {'data': {'title': 'reject'}}, success=False)
            assert failed_write['message'] == 'deliberate package rejection'
            with closing(sqlite3.connect(site / 'data/db/plugin' / model_id / 'plugin.db')) as db:
                assert db.execute('SELECT id,title FROM content_item').fetchall() == [(id_, 'Native post')]
                assert db.execute('SELECT content_id FROM comment_changes').fetchall() == [(id_,)]
            call('POST', f'/admin/api/plugin/{model_id}/comment/direct-save', {})
            with closing(sqlite3.connect(site / 'data/db/plugin' / model_id / 'plugin.db')) as db:
                assert db.execute('SELECT title FROM content_item ORDER BY id').fetchall() == [('Native post',), ('external write',)]
                assert db.execute('SELECT count(*) FROM comment_changes').fetchone()[0] == 2
            proof = f'/api/plugin/{model_id}/comment/proof'
            assert request(port, 'GET', proof)[::2] == (200, b'comment.c')
            comment = target / prefix / 'code/comment.c'
            comment.write_text('#error deliberate group failure\n', encoding='utf-8')
            call('POST', '/admin/plugin/reload', {'name': model_id}, success=False)
            assert request(port, 'GET', proof)[::2] == (200, b'comment.c')
            comment.write_bytes((package / 'code/comment.c').read_bytes())
            call('POST', '/admin/plugin/reload', {'name': model_id})
            assert request(port, 'GET', proof)[0] == 200

            model['capabilities'].append({'key': failure_pack})
            call('POST', '/admin/content/save', model)
            build()
            call('POST', '/admin/plugin/reload', {'name': model_id}, success=False)
            assert request(port, 'GET', proof)[0] == 200
            with closing(sqlite3.connect(site / 'data/db/plugin' / model_id / 'plugin.db')) as db:
                assert db.execute("SELECT name FROM sqlite_schema WHERE name='failed_start_probe'").fetchone() is None
                assert db.execute('SELECT pack_id FROM content_pack_migration').fetchall() == [(code_pack,)]
            model['capabilities'].pop()
            call('POST', '/admin/content/save', model)

            schema.write_text('CREATE TABLE replaced_migration(id INTEGER PRIMARY KEY);', encoding='utf-8')
            build()
            call('POST', '/admin/plugin/reload', {'name': model_id}, success=False)
            assert request(port, 'GET', proof)[0] == 200

            previous = manifest.read_bytes()
            header.unlink()
            failed = build(success=False)
            assert 'comment.h' in failed['message']
            assert manifest.read_bytes() == previous and request(port, 'GET', proof)[0] == 200

            model['capabilities'] = [{'key': code_pack}]
            call('POST', '/admin/content/save', model)
            assert 'requires native package' in build(success=False)['message']

            model['capabilities'] = [{'key': field_pack}]
            call('POST', '/admin/content/save', model)
            build()
            call('POST', '/admin/plugin/reload', {'name': model_id})
            assert not (target / 'static' / css).exists()
            assert not any((target / prefix / path).exists() for path in private_files)
            assert request(port, 'GET', proof)[0] == 404
            assert call('GET', f'/api/plugin/{model_id}/detail?id={id_}')['data']['data']['score'] == 4
    except Exception:
        print(log.read_text(encoding='utf-8', errors='replace')[-6500:])
        raise
    print('PASS native package field, external header/source/assets, direct C route and atomic publication')


if __name__ == '__main__':
    main()
