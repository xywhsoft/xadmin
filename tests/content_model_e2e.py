"""Validate model state transitions through the HTTP host on a disposable database."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import json
import sqlite3
import time
from mainline_recovery_e2e import server, spare_port
from smoke import USER, PASSWORD, client_hash, fixture, limited_json, request
from write_regression import without_audit


def main():
    port = spare_port()
    site = fixture(port)
    database = site / 'data/db/main.db'
    xid = 'qa.model'
    spec = dict(xid=xid, title='Book', fields=[dict(name='title', type='text')],
                capabilities=[dict(key='content.category')])

    def sql(stmt, params=()):
        with closing(sqlite3.connect(database)) as db, db:
            return db.execute(stmt, params).fetchall()

    def login():
        _, headers, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
        return headers['Set-Cookie'].split(';')[0]

    def call(path, data=None, ok=True):
        status, _, body = request(port, 'GET' if data is None else 'POST', '/admin/' + path, data, cookie, timeout=30)
        result = json.loads(body)
        assert status == 200 and result['result'] is ok, (path, status, result)
        return result.get('data')

    def ignored_write(event, data, path='content/save'):
        def snapshot():
            return [sql(f'SELECT * FROM {table} ORDER BY id') for table in
                    ('content_model', 'content_model_revision', 'content_model_pack')]
        before = snapshot()
        sql(f'CREATE TRIGGER skip_write BEFORE {event} BEGIN SELECT RAISE(IGNORE); END')
        try:
            call(path, data, False)
            assert snapshot() == before, event
        finally:
            sql('DROP TRIGGER skip_write')

    # Failed schema/menu writes must leave no partial tables or rewritten legacy links.
    sql("CREATE TABLE content_schema_version(module TEXT PRIMARY KEY,version INTEGER,description TEXT,update_time INTEGER)")
    sql("CREATE TRIGGER reject_schema BEFORE INSERT ON content_schema_version BEGIN SELECT RAISE(IGNORE); END")
    with server(site, port, ready_status=503):
        assert not sql("SELECT 1 FROM sqlite_master WHERE name='content_model'")
    sql("DROP TRIGGER reject_schema")
    member_parent = 2**32 + 5
    sql(f"UPDATE menu SET parent={member_parent} WHERE href='/admin/view/member/user'")
    sql("INSERT INTO menu(type,title) VALUES (0,'Content Model'),(0,'Content Model')")
    old = sql("SELECT id FROM menu WHERE title='Content Model' ORDER BY id")
    mail = "SELECT id,title,visible FROM menu WHERE href='/admin/view/member/mail' AND isDelete=0"
    sql("CREATE TRIGGER reject_menu BEFORE INSERT ON menu WHEN NEW.href='/admin/view/content/packs' "
        "BEGIN SELECT RAISE(IGNORE); END")
    with server(site, port, ready_status=503):
        assert sql("SELECT id FROM menu WHERE title='Content Model' AND isDelete=0 ORDER BY id") == old
        assert not sql("SELECT 1 FROM menu WHERE href LIKE '/admin/view/content%'")
        assert not sql(mail)
        assert not sql("SELECT 1 FROM menu WHERE href='/admin/view/member/notify'")
    sql("DROP TRIGGER reject_menu")
    sql("CREATE TRIGGER reject_legacy BEFORE UPDATE ON menu WHEN OLD.title='Content Model' AND NEW.isDelete=1 "
        "BEGIN SELECT RAISE(IGNORE); END")
    with server(site, port, ready_status=503):
        assert sql("SELECT id FROM menu WHERE title='Content Model' AND isDelete=0 ORDER BY id") == old
        assert not sql("SELECT 1 FROM menu WHERE href='/admin/view/member/notify'")
    sql("DROP TRIGGER reject_legacy")
    sql("INSERT INTO menu(parent,href,visible) VALUES (5,'/admin/view/member/notify',0)")
    sql("CREATE TRIGGER reject_notify BEFORE UPDATE ON menu WHEN NEW.href='/admin/view/member/notify' "
        "BEGIN SELECT RAISE(IGNORE); END")
    with server(site, port, ready_status=503):
        assert sql("SELECT parent,visible FROM menu WHERE href='/admin/view/member/notify'") == [(5, 0)]
    sql("DROP TRIGGER reject_notify")
    sql("CREATE TRIGGER reject_mail BEFORE INSERT ON menu WHEN NEW.href='/admin/view/member/mail' "
        "BEGIN SELECT RAISE(IGNORE); END")
    with server(site, port, ready_status=503):
        assert not sql(mail)
    sql("DROP TRIGGER reject_mail")
    with server(site, port):
        assert len(sql(mail)) == 1
        assert sql("SELECT parent,visible FROM menu WHERE href='/admin/view/member/notify'") == [(member_parent, 1)]
        assert sql("SELECT id FROM menu WHERE title='内容管理' AND isDelete=0") == old[:1]
        assert not sql("SELECT id FROM menu WHERE title='Content Model' AND isDelete=0")
        assert sql(f"SELECT count(*) FROM menu WHERE parent={old[0][0]} AND href LIKE '/admin/view/content%'") == [(4,)]
    # Simulate a previous installation with the raw target column index.
    sql("DROP INDEX idx_content_model_active_time")
    sql("DROP INDEX idx_content_model_target")
    sql("CREATE INDEX idx_content_model_generated_plugin ON content_model(generated_plugin_xid)")
    # A restored group can have a higher ID than its model link. Keep both IDs and skip unchanged writes.
    group = sql("SELECT max(id)+1 FROM menu")[0][0]
    sql(f"UPDATE menu SET id={group} WHERE id={old[0][0]}")
    sql(f"UPDATE menu SET parent={group} WHERE parent={old[0][0]}")
    sql("UPDATE menu SET id=4294967296,title='custom',visible=0 WHERE href='/admin/view/member/mail'")
    sql("CREATE TRIGGER unchanged BEFORE UPDATE ON menu WHEN OLD.href='/admin/view/member/notify' "
        f"OR OLD.id={group} OR OLD.parent={group} BEGIN SELECT RAISE(ABORT,'unexpected menu update'); END")
    with server(site, port):
        assert sql(mail) == [(2**32, 'custom', 0)]
        assert not sql("SELECT 1 FROM sqlite_master WHERE name='idx_content_model_generated_plugin'")
        plan = sql("EXPLAIN QUERY PLAN SELECT 1 FROM content_model WHERE status<>'deleted' AND xid<>'qa.other' "
                   "AND COALESCE(NULLIF(generated_plugin_xid,''),xid)='QA.MODEL' COLLATE NOCASE LIMIT 1")
        assert any('SEARCH' in row[3] and 'idx_content_model_target' in row[3] for row in plan), plan
        plan = sql("EXPLAIN QUERY PLAN SELECT id,spec_json FROM content_model WHERE status<>'deleted' "
                   "ORDER BY update_time DESC,id DESC LIMIT 20 OFFSET 100")
        assert 'idx_content_model_active_time' in str(plan) and 'TEMP B-TREE' not in str(plan), plan
        assert sql(f"SELECT count(*) FROM menu WHERE parent={group} AND href LIKE '/admin/view/content%'") == [(4,)]
        sql("DROP TRIGGER unchanged")
        cookie = login()
        # Inspect a restored private database before a candidate is discovered or enabled.
        restored_db = site / 'data/db/plugin/qa.restored/plugin.db'
        restored_db.parent.mkdir(parents=True)
        with closing(sqlite3.connect(restored_db)) as db:
            db.execute('CREATE TABLE content_item(id INTEGER PRIMARY KEY,f_stars INTEGER)')
        snapshot = dict(spec, xid='qa.restored', fields=spec['fields'] + [dict(name='stars',type='integer')])
        assert call('content/advisor', snapshot)['columns'][0]['action'] == 'keep'
        bad = dict(spec, fields=spec['fields'] + [dict(name='a', storage={'key': 'TITLE'})])
        assert call('content/advisor', bad)['status'] == 'error'
        call('content/save', bad, False)
        model_id = 2**32 + 1
        sql(f"INSERT INTO sqlite_sequence(name,seq) VALUES('content_model',{model_id-1})")
        ignored_write('INSERT ON content_model', spec)
        saved = call('content/save', dict(spec=spec, expectedRevision=0))
        assert saved['revision'] == 1 and saved['id'] == model_id and saved['appliedRevision'] == 0
        assert sql('SELECT update_time FROM content_model') == [(saved['updateTime'],)]
        sql('UPDATE content_model SET update_time=1710000000000000')
        assert call('content/save', spec) == dict(saved, unchanged=True, updateTime=1710000000000000)
        assert call('content/generations?xid=' + xid) == []
        listing = call('content/types?limit=1')
        assert listing['count'] == 1 and listing['items'] == [call('content/type?xid=' + xid)]

        def check_overview(full):
            summary = call('content/types?overview=1&limit=100')
            assert summary['count'] == 1
            item, = summary['items']
            full = full.copy()
            assert json.loads(item.pop('pagesJson')) == json.loads(full.pop('specJson')).get('pages', {})
            assert item == full

        check_overview(listing['items'][0])
        sql("UPDATE content_model SET title='A'||char(0)||'B'")
        try:
            model = call('content/type?xid=' + xid)
            assert model['title'] == 'A\0B'
            check_overview(model)
            sql("UPDATE content_model SET title=CAST(x'FF' AS TEXT)")
            for path in ('types?overview=1', 'type?xid=' + xid):
                status, _, raw = request(port, 'GET', '/admin/content/' + path, cookie=cookie)
                error = json.loads(raw)
                assert status == 500 and error['result'] is False and 'data' not in error
        finally:
            sql("UPDATE content_model SET title='Book'")
        check_overview(listing['items'][0])
        for page in (2, 21474838, 4294967297, 9223372036854775807):
            assert call(f'content/types?limit=100&page={page}') == {'count': 1, 'items': []}
        call('content/save', dict(spec=spec, expectedRevision=0), False)
        call('content/generate', dict(xid=xid, expectedRevision=2), False)
        assert not (site / 'plugin' / xid).exists()
        changed = dict(spec, title='Library')
        for event in ('UPDATE ON content_model', 'INSERT ON content_model_revision', 'INSERT ON content_model_pack'):
            ignored_write(event, changed)
        ignored_write('DELETE ON content_model_pack', dict(changed, capabilities=[]))
        sql("CREATE TRIGGER invalidate_save AFTER INSERT ON content_model_revision "
            "BEGIN UPDATE content_model SET status='deleted' WHERE id=NEW.model_id; END")
        try:
            call('content/save', changed, False)
            assert sql("SELECT status,current_revision FROM content_model") == [('active', 1)]
            assert sql("SELECT revision FROM content_model_revision") == [(1,)]
        finally:
            sql('DROP TRIGGER invalidate_save')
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
        check_overview(call('content/type?xid=' + xid))
        call('content/generate', {'xid': xid})
        assert '#define CONTENT_SORT 3' in (site / 'plugin' / xid / 'generated/model.inc').read_text('utf8')
        call('plugin/enable', dict(name=xid))
        assert sql("SELECT min(id) FROM menu WHERE plugin_xid='qa.model' AND isDelete=0")[0][0] > 2**32
        for path in ('/plugin/' + xid, '/plugin/' + xid + '/detail?id=1', '/admin/view/plugin/' + xid):
            assert request(port, 'GET', path, cookie=cookie)[0] == 404, path
        assert request(port, 'GET', '/api/plugin/' + xid + '/list')[0] == 200
        current = call('content/revisions?xid=' + xid + '&revision=2')
        assert current['title'] == 'Library'
        call('content/revisions?xid=' + xid + '&revision=' + '2'.zfill(31) + '9', ok=False)
        assert call('content/revisions?xid=' + xid + '&revision=%20' + '2'.zfill(64)) == current
        added = dict(spec, fields=spec['fields'] + [dict(name='stars',type='integer')])
        preview = call('content/advisor', added)
        assert preview['engine'] == 'native-core' and preview['columns'][0]['action'] == 'add', preview
        assert call('content/save', added)['revision'] == 4
        call('content/generate', dict(xid=xid, expectedRevision=4))
        call('plugin/reload', dict(name=xid))
        assert call('content/advisor', added)['columns'][0]['action'] == 'keep'
        added['fields'][1]['type'] = 'text'
        assert call('content/advisor', added)['columns'][0]['action'] == 'conflict'
        restore = dict(spec=dict(xid=xid), expectedRevision=3, restoreRevision=2)
        call('content/save', restore, False)
        restore['expectedRevision'] = 4
        saved = call('content/save', restore)
        assert (saved['revision'], saved['appliedRevision']) == (5, 4)
        restored = call('content/type?xid=' + xid)
        assert restored['title'] == 'Library' and restored['appliedRevision'] == 4
        assert restored['id'] == model_id
        for name, table, key, expected in (
            ('revisions', 'content_model_revision', 'revision', [5, 4, 3, 2, 1]),
            ('generations', 'content_generation', 'targetRevision', [4, 3, 2]),
        ):
            path = f'content/{name}?xid={xid}'
            rows = call(path)
            assert [row[key] for row in rows] == expected
            sql(f'ALTER TABLE {table} RENAME TO saved_history')
            try:
                assert call(path, ok=False) is None
                column = 'note' if name == 'revisions' else 'error_message'
                sql(f'CREATE VIEW {table} AS SELECT CASE WHEN id<>(SELECT min(id) FROM saved_history) '
                    f'THEN {column} END AS {column}, * FROM saved_history')
                assert call(path, ok=False) is None
                sql(f'DROP VIEW {table}')
                # Fail while stepping the oldest row, after newer rows have been read.
                sql(f'CREATE VIEW {table} AS SELECT * FROM saved_history WHERE '
                    'CASE WHEN id=(SELECT min(id) FROM saved_history) THEN abs(-9223372036854775808) ELSE 1 END')
                assert call(path, ok=False) is None
            finally:
                sql(f'DROP VIEW IF EXISTS {table}')
                sql(f'ALTER TABLE saved_history RENAME TO {table}')
            assert call(path) == rows
        for table in ('content_model_revision', 'content_model_pack', 'content_generation'):
            assert sql(f'SELECT DISTINCT model_id FROM {table}') == [(model_id,)]
        call('content/delete', {'xid': xid}, False)
        call('content/delete', {'xid': xid, 'expectedRevision': 4}, False)
        assert call('content/type?xid=' + xid)['currentRevision'] == 5
        sql("CREATE TRIGGER reject_cleanup BEFORE DELETE ON content_model_pack BEGIN SELECT RAISE(ABORT,'fixture'); END")
        call('content/delete', {'xid': xid, 'expectedRevision': 5}, False)
        assert sql('SELECT status FROM content_model') == [('active',)]
        sql('DROP TRIGGER reject_cleanup')
        ignored_write('DELETE ON content_model_pack', dict(xid=xid, expectedRevision=5), 'content/delete')
        # An unrelated model shares the low 32 bits and the expected revision.
        sql("INSERT INTO content_model(id,xid,name,title,current_revision,spec_json,create_time,update_time) "
            "VALUES(1,'qa.other','Other','Other',5,'{}',1,1)")
        call('content/delete', {'xid': xid, 'expectedRevision': 5})
        assert sql('SELECT status FROM content_model WHERE id=1') == [('active',)]
        assert not sql('SELECT * FROM content_model_pack')
        assert call('content/revisions?deleted=1') == [dict(xid=xid,revision=5)]
        call('content/save', dict(xid=xid,undeleteRevision=1),False)
        undelete = dict(xid=xid, undeleteRevision=5)
        ignored_write('UPDATE ON content_model', undelete)
        for change in ("status='deleted'", "current_revision=6"):
            sql("CREATE TRIGGER invalidate_restore AFTER INSERT ON content_model_pack "
                f"BEGIN UPDATE content_model SET {change} WHERE id=NEW.model_id; END")
            try:
                call('content/save', undelete, False)
                assert sql(f"SELECT status,current_revision FROM content_model WHERE id={model_id}") == [('deleted', 5)]
                assert not sql('SELECT * FROM content_model_pack')
            finally:
                sql('DROP TRIGGER invalidate_restore')
        assert call('content/save', undelete) == call('content/type?xid=' + xid)
        assert sql('SELECT model_id,pack_id FROM content_model_pack') == [(model_id,'content.category')]
        print('PASS schema preview, historical restore, undelete and stale revision rejection')
        with without_audit(port, database, cookie, request, '/admin/content/save'), \
                closing(sqlite3.connect(database)) as writer, ThreadPoolExecutor(1) as pool:
            for action, statement in (
                ('control', "UPDATE content_model SET title='Other title' WHERE id=1"),
                ('target', "UPDATE content_model SET generated_plugin_xid='QA.TARGET' WHERE id=1"),
                ('delete', "UPDATE content_model SET status='deleted' WHERE xid='qa.delete'"),
            ):
                item = dict(spec, xid='qa.' + action)
                assert call('content/save', item)['revision'] == 1
                with writer:
                    writer.execute(statement)
                    if action == 'control':
                        assert call('content/save', item)['unchanged']
                    change = dict(spec=dict(item, title='Changed'), expectedRevision=1)
                    pending = pool.submit(call, 'content/save', change, action == 'control')
                    time.sleep(.2)
                    assert not pending.done()
                pending.result()
                expected = 2 if action == 'control' else 1
                assert sql(f"SELECT current_revision FROM content_model WHERE xid='qa.{action}'") == [(expected,)]
        sql("UPDATE content_model SET current_revision=2147483647 WHERE xid='qa.control'")
        call('content/save', dict(spec=dict(spec, xid='qa.control', title='Overflow'), expectedRevision=2147483647), False)
        assert sql("SELECT current_revision FROM content_model WHERE xid='qa.control'") == [(2147483647,)]
        print('PASS saves recheck concurrent deletion and target changes, unchanged saves remain read-only')
        # Logical names are case-sensitive, physical column keys are not.
        key = 'A' * 96
        fields = [dict(name='f' + str(i)) for i in range(128)]
        fields[0]['storage'] = dict(key=key)
        wide = dict(spec, xid='qa.fields', fields=fields + [dict(name='F0', storage=dict(key='f0'))])
        assert call('content/save', wide)['fieldCount'] == 129
        for last in (dict(name='f0', storage=dict(key='different')), dict(name=key.lower()),
                     dict(name='end', storage=dict(key='F127')), dict(name='end', storage=dict(key=key + 'a'))):
            conflict = dict(wide, fields=fields + [last])
            call('content/save', conflict, False)
            assert call('content/advisor', conflict)['status'] == 'error'
        assert call('content/save', wide)['unchanged']
        # Display columns and revision notes must match the length-delimited JSON strings.
        for revision, text in enumerate(('甲\0乙', '新\0值'), 1):
            item = dict(spec, xid='qa.text', title=text, name='N' + text, namespace='S' + text,
                        note='R' + text, icon='I' + text, desc='D' + text, table_name='T' + text)
            if revision == 2:
                item.update(description='changed' + text, tableName='')
            assert call('content/save', item)['revision'] == revision
            assert call('content/save', item)['unchanged']
            row = call('content/type?xid=qa.text')
            assert json.loads(row['specJson']) == item
            assert all(row[key] == item[key] for key in ('name', 'namespace', 'title', 'icon'))
            assert row['description'] == item.get('description', item['desc'])
            assert row['tableName'] == item.get('tableName', item['table_name'])
            assert call('content/revisions?xid=qa.text')[0]['note'] == item['note']
        sql('UPDATE content_model SET update_time=123')
        visible = sql("SELECT id FROM content_model WHERE status<>'deleted' ORDER BY id DESC")
        for page, (expected_id,) in enumerate(visible, 1):
            listing = call(f'content/types?overview=1&limit=1&page={page}')
            assert listing['count'] == len(visible) and listing['items'][0]['id'] == expected_id
        # A missing required column on the last row must discard the entire page.
        sql("ALTER TABLE content_model RENAME TO models")
        try:
            sql("CREATE VIEW content_model AS SELECT CASE WHEN id<>1 THEN icon END AS icon, * FROM models")
            assert call('content/types?limit=100', ok=False) is None
            for name, message in (('qa.other', '读取模型失败'), ('qa.missing', '模型不存在')):
                status, _, raw = request(port, 'GET', '/admin/content/type?xid=' + name, cookie=cookie)
                assert status == 200 and json.loads(raw) == dict(result=False, message=message)
        finally:
            sql("DROP VIEW IF EXISTS content_model")
            sql("ALTER TABLE models RENAME TO content_model")
        assert len(call('content/types?limit=100')['items']) == len(visible)
        # Imported pack IDs can share the full prefix of the old query buffer.
        prefix = 'p' * 127
        for suffix in ('', 'b'):
            sql("INSERT INTO content_pack(pack_id,title,create_time,update_time) VALUES(?,?,0,0)",
                (prefix + suffix, 'Title\0' + suffix))
        for route in ('content/pack', 'content/pack/form'):
            path = route + '?packId=' + prefix
            assert call(path)['packId'] == prefix
            assert call(path + '%62')['title'] == 'Title\0b'
            assert call(path + 'c', ok=False) is None
        # A pack without a form may be blank. A declared form must render successfully.
        form_path = 'content/pack/form?packId=' + prefix
        set_form = 'UPDATE content_pack SET instance_form_json=? WHERE pack_id=?'
        sql(set_form, ('', prefix))
        assert call(form_path)['html'] == ''
        sql(set_form, (json.dumps(dict(source='form', file='missing-test-form.json')), prefix))
        assert call(form_path, ok=False) is None
        sql(set_form, (json.dumps(dict(source='form', file='demo_form.json')), prefix))
        assert 'xform-tpl-field' in call(form_path)['html']
        options = dict(packId=prefix, options=dict(value='first'))
        save = 'content/pack/options'
        call(save, options)
        call(save, dict(packId=prefix + '\0other', options={}), False)
        sql("CREATE TRIGGER skip_options BEFORE UPDATE ON content_pack_option BEGIN SELECT RAISE(IGNORE); END")
        try:
            call(save, dict(packId=prefix, options={}), False)
            assert json.loads(sql('SELECT options_json FROM content_pack_option WHERE pack_id=?', (prefix,))[0][0]) == options['options']
        finally:
            sql('DROP TRIGGER skip_options')
        # Pack list and detail must preserve byte-counted fields and reject incomplete reads.
        pack = 'content/pack?packId=qa.pack'
        text = '甲\0乙'
        manifest = json.dumps(dict(requires=dict(packs=['content.category']), storeSha256=text))
        sql("INSERT INTO content_pack(pack_id,description,manifest_json,sort,create_time,update_time) "
            "VALUES('qa.pack',?,?,999999,0,0)", (text, manifest))
        row = call('content/packs')[-1]
        assert row['packId'] == 'qa.pack' and row['description'] == row['storeSha256'] == text
        assert row['dependencies'] == ['content.category'] and 'manifestJson' not in row
        detail = call(pack)
        assert detail['description'] == text and detail['manifestJson'] == manifest
        sql("UPDATE content_pack SET manifest_json='{' WHERE pack_id='qa.pack'")
        row = call('content/packs')[-1]
        assert 'dependencies' not in row and 'storeSha256' not in row
        sql('ALTER TABLE content_pack RENAME TO packs')
        try:
            assert call('content/packs', ok=False) is None
            for expr in ('NULL', 'abs(-9223372036854775808)'):
                sql(f"CREATE VIEW content_pack AS SELECT CASE WHEN pack_id='qa.pack' THEN {expr} "
                    "ELSE title END AS title, * FROM packs")
                assert call('content/packs', ok=False) is None
                status, _, raw = request(port, 'GET', '/admin/' + pack, cookie=cookie)
                assert status == 200 and json.loads(raw) == dict(result=False, message='读取能力包失败')
                sql('DROP VIEW content_pack')
        finally:
            sql('DROP VIEW IF EXISTS content_pack')
            sql('ALTER TABLE packs RENAME TO content_pack')
    with limited_json(site, 65536), server(site, port):
        cookie = login()
        sql("DELETE FROM content_pack WHERE pack_id<>'qa.pack'")
        recycle = 'content/revisions?deleted=1'
        archived = 'qa.legacy\0old'
        sql("INSERT INTO content_model(xid,name,title,status,spec_json,create_time,update_time) "
            "VALUES(?,'test','test','deleted','{}',0,0)", (archived,))
        assert dict(xid=archived, revision=0) in call(recycle)
        for prefix in ('first', 'second'):
            sql("INSERT INTO content_model(xid,name,title,status,spec_json,create_time,update_time) "
                "VALUES(?,'test','test','deleted','{}',0,0)", (prefix + 'x' * 33000,))
        status, _, raw = request(port, 'GET', '/admin/' + recycle, cookie=cookie)
        assert status == 500 and json.loads(raw)['result'] is False and 'data' not in json.loads(raw)
        for path, table, field in (
            ('packs', 'content_pack', 'description'),
            ('pack?packId=qa.pack', 'content_pack', 'contracts_json'),
            ('types?limit=100', 'content_model', 'description'),
            ('revisions?xid=' + xid, 'content_model_revision', 'note'),
            ('generations?xid=' + xid, 'content_generation', 'output_json'),
        ):
            update = f'UPDATE {table} SET {field}=? WHERE id=(SELECT min(id) FROM {table})'
            for text in ('x' * 65536, '\t' * 33000):
                sql(update, (text,))
                status, _, raw = request(port, 'GET', '/admin/content/' + path, cookie=cookie)
                error = json.loads(raw)
                assert status == 500 and error['result'] is False and 'data' not in error, path
            sql(update, ('{}',))
            assert call('content/' + path)
    print('PASS model preflight, revision conflicts, busy commit rollback, deletion atomicity and retry')


if __name__ == '__main__':
    main()
