"""Exercise real HTTP writes and inject failures only into the smoke database."""
from contextlib import closing, contextmanager
from datetime import datetime
import hashlib
import json
import sqlite3


@contextmanager
def db_transaction(database, **options):
    # sqlite3's transaction context alone leaves the handle open while a traceback retains the frame.
    with closing(sqlite3.connect(database, **options)) as db, db:
        yield db


@contextmanager
def without_audit(port, database, cookie, request, uri):
    # Let a held reader reach the business commit instead of blocking the audit first.
    with db_transaction(database) as db:
        db.row_factory = sqlite3.Row
        original = dict(db.execute('SELECT * FROM uris WHERE uri=?', (uri,)).fetchone())

    def apply(row):
        status, _, body = request(port, 'PUT', '/admin/auth/uris', row, cookie)
        assert status == 200 and json.loads(body)['result'], body

    apply(dict(original, needLog=0))
    try:
        yield
    finally:
        apply(original)


def checks(port, target, cookie, login_path, request, client_hash, admin, password):
    database = target / 'data/db/main.db'

    def query(sql, params=()):
        with db_transaction(database) as db:
            return db.execute(sql, params).fetchall()

    def execute(sql, params=()):
        with db_transaction(database) as db:
            return db.execute(sql, params).lastrowid

    def call(method, path, data=None, auth=cookie, success=True):
        status, headers, body = request(port, method, path, data, auth)
        result = json.loads(body)
        assert (status == 200 if success else status in (200,400)) and result.get('result') is success, (method, path, status, result)
        if not success:
            assert 'data' not in result, (path, 'failed write returned an ID', result)
        return headers, result

    def api(method, path, data=None, auth=None, code=0):
        status, _, body = request(port, method, path, data, auth)
        result = json.loads(body)
        assert (200 <= status < 300 if code == 0 else status == code) and result.get('code') == code, (path, status, result)
        return result

    @contextmanager
    def fail(table, event='UPDATE', ignore=False):
        # All identifiers are fixed test cases, never values from HTTP input.
        action = 'IGNORE' if ignore else "ABORT, 'injected write failure'"
        execute(f'CREATE TRIGGER smoke_write_failure BEFORE {event} ON "{table}" '
                f'BEGIN SELECT RAISE({action}); END')
        try:
            yield
        finally:
            execute('DROP TRIGGER smoke_write_failure')

    def snapshot(table):
        return query(f'SELECT * FROM "{table}" ORDER BY id')

    def login(username, member=False, secret=password):
        path = '/api/v1/login' if member else login_path
        status, headers, body = request(port, 'POST', path, {
            ('identifier' if member else 'username'): username, 'password': secret if member else client_hash(username, secret)})
        result = json.loads(body)
        assert status == 200 and (result.get('code') == 0 if member else result.get('result')), result
        return headers['Set-Cookie'].split(';')[0]

    def access(session, member=False):
        path = '/api/v1/profile' if member else '/admin/auth/user'
        return request(port, 'GET', path, cookie=session)[0]

    def revoked_status(member=False):
        return 401 if member else (302 if login_path == '/admin/login' else 404)

    # Cover every connected management family. Aborted INSERTs must not return
    # stale last_insert_rowid; ignored UPDATEs must not count as successful writes.
    families = (
        ('user', '/admin/auth/user', 'user', {'username': 'write_admin', 'role': 1}),
        ('member', '/admin/member/user', 'username', {'username': 'write_member', 'groupId': 1, 'status': 1}),
        ('role', '/admin/auth/role', 'name', {'name': 'write_role'}),
        ('authGroup', '/admin/auth/group', 'name', {'name': 'write_auth_group'}),
        ('auth', '/admin/auth/auth', 'name', {'name': 'write_auth', 'groupID': 1}),
        ('memberGroup', '/admin/member/group', 'name', {'name': 'write_member_group'}),
        ('memberAuthGroup', '/admin/member/authgroup', 'name', {'name': 'write_member_auth_group'}),
        ('memberAuth', '/admin/member/auth', 'name', {'name': 'write_member_auth', 'groupID': 1}),
        ('menu', '/admin/option/menu', 'title', {'title': 'write_menu', 'parent': 0, 'type': 1}),
    )
    for table, path, key, fields in families:
        payload = {'desc': '', 'authList': '[]', 'authLevel': 0, 'sort': 0, **fields}
        if table in ('authGroup', 'auth', 'memberAuthGroup', 'memberAuth', 'role', 'memberGroup'):
            del payload['desc']  # The two editors persist different defaults.
        if 'username' in payload:
            payload['password'] = password if table == 'member' else client_hash(payload['username'], password)
        before = snapshot(table)
        for ignore in (False, True):
            with fail(table, 'INSERT', ignore=ignore):
                call('POST', path, payload, success=False)
            assert snapshot(table) == before, table
        call('POST', path, payload)
        value = fields.get(key, fields.get('username'))
        row_id = query(f'SELECT id FROM "{table}" WHERE "{key}"=? AND isDelete=0', (value,))[0][0]
        if table != 'menu':
            search = f'{path}?search={value}&limit=1'
            _, page = call('GET', search)
            assert page['count'] == 1 and page['data'][0]['id'] == row_id, page
            if table == 'user':
                assert page['data'][0]['user'] == value and page['data'][0]['role'] == fields['role']
            elif table != 'member':
                desc = '中文\0tail\n"test"'
                execute(f'UPDATE {table} SET desc=? WHERE id=?', (desc, row_id))
                assert call('GET', search)[1]['data'][0]['desc'] == desc
                if 'desc' not in payload:
                    # Preserve the JSON value, but never offer a truncated HTML field for resubmission.
                    editor = path.replace('/admin/', '/admin/view/') + '/edit?id='
                    view = editor + str(row_id)
                    assert request(port, 'GET', view, cookie=cookie)[0] == 500
                execute(f'UPDATE {table} SET desc=? WHERE id=?', (page['data'][0]['desc'], row_id))
            # The distinguishing suffix must survive a long URL-encoded LIKE pattern.
            pattern = path + '?search=' + '%25' * 130
            assert call('GET', pattern + value)[1]['data'][0]['id'] == row_id
            assert call('GET', pattern + 'missing_suffix')[1]['count'] == 0
            for number, limit in ((2, 1), (9223372036854775807, 100), ('1'.zfill(23) + '0', 1)):
                _, empty = call('GET', f'{path}?search={value}&limit={limit}&page={number}')
                assert empty['count'] == 1 and empty['data'] == [], empty
            if table == 'role':
                execute("UPDATE role SET authList='broken' WHERE id=?", (row_id,))
                _, page = call('GET', search)
                assert page['data'][0]['authCount'] == 0 and page['data'][0]['authList'] == 'broken'
                execute("UPDATE role SET authList='[]' WHERE id=?", (row_id,))
            elif table == 'memberGroup':
                assert page['data'][0]['authCount'] == page['data'][0]['userCount'] == 0
            elif table == 'memberAuthGroup':
                assert page['data'][0]['authCount'] == 0
            elif table == 'memberAuth':
                assert page['data'][0]['groupName'] == query('SELECT name FROM memberAuthGroup WHERE id=1')[0][0]
            elif table == 'member':
                execute("INSERT INTO member(username,isDelete) VALUES('hidden_legacy',NULL),('hidden_other',2),('visible_after',0)")
                expected = query('SELECT id FROM member WHERE isDelete=0 ORDER BY id DESC')
                _, listing = call('GET', path + '?limit=100')
                assert listing['count'] == len(expected)
                assert [row['id'] for row in listing['data']] == [row[0] for row in expected[:100]]
                for search in ('', '&search=%25'):
                    _, second = call('GET', path + '?limit=1&page=2' + search)
                    assert [row['id'] for row in second['data']] == [row_id]
                assert call('GET', path + '?search=hidden%25')[1]['count'] == 0
        update = {**payload, 'id': row_id, 'authLevel': 12, 'sort': 12, 'nickname': 'after_write'}
        before = snapshot(table)
        for ignore in (False, True):
            with fail(table, ignore=ignore):
                call('PUT', path, update, success=False)
            assert snapshot(table) == before, table
        call('PUT', path, update)
        if table in ('role', 'memberGroup'):
            form = '/admin/view/' + ('auth' if table == 'role' else 'member') + '/user/add'
            execute(f'ALTER TABLE {table} RENAME TO offline_choices')
            try:
                assert request(port, 'GET', form, cookie=cookie)[0] == 500
                if table == 'role':
                    overview = call('GET', '/admin/trace')[1]['data']['auth']
                    active = query('SELECT count(*) FROM offline_choices WHERE isDelete=0')[0][0]
                    assert overview['role_count'] == overview['roleAuth_count'] == active
                    assert request(port, 'GET', '/admin/trace/auth?type=role', cookie=cookie)[0] == 500
            finally:
                execute(f'ALTER TABLE offline_choices RENAME TO {table}')
            status, _, html = request(port, 'GET', form, cookie=cookie)
            assert status == 200 and value.encode() in html
        if 'desc' not in payload:
            expected = '' if table.startswith('member') else None
            subject = table in ('role', 'memberGroup')
            number = 'authLevel' if subject else 'sort'
            assert query(f'SELECT "desc",{number} FROM "{table}" WHERE id=?', (row_id,)) == [(expected, 12)]
            bad = [('name', 'short\0suffix'), ('desc', '前\0后'), ('desc', 'x' * 1024 + '\0')]
            if subject:
                bad.append(('authList', '[]\0more'))
                execute(f'UPDATE {table} SET authList=? WHERE id=?', ('[]\0more', row_id))
                assert request(port, 'GET', view, cookie=cookie)[0] == 500
                execute(f'UPDATE {table} SET authList=? WHERE id=?', ('[]', row_id))
            before = snapshot(table)
            for field, text in bad:
                call('POST', path, {**payload, field: text}, success=False)
                call('PUT', path, {**update, field: text}, success=False)
            assert snapshot(table) == before, table
            assert request(port, 'GET', editor + '2147483647', cookie=cookie)[0] == 404
            execute(f'ALTER TABLE {table} RENAME TO offline_editor')
            try:
                assert request(port, 'GET', view, cookie=cookie)[0] == 500
            finally:
                execute(f'ALTER TABLE offline_editor RENAME TO {table}')
            status, _, body = request(port, 'GET', view, cookie=cookie)
            assert status == 200 and value.encode() in body and f'name="{number}" value="12"'.encode() in body, table
        call('PUT', path, {**update, 'id': 2147483647}, success=False)
        sessions = [login(fields['username'], table == 'member') for _ in range(2)] if table in ('user', 'member') else []
        if sessions:
            parent, link = ('role', 'role') if table == 'user' else ('memberGroup', 'groupId')
            gone = execute(f"INSERT INTO {parent}(name,isDelete) VALUES('deleted_parent',1)")
            before = snapshot(table)
            for invalid in (gone, 2147483647):
                call('PUT', path, {**update, link: invalid}, success=False)
            username = 'stale_' + table
            secret = password if table == 'member' else client_hash(username, password)
            call('POST', path, {'username': username, 'password': secret, link: gone}, success=False)
            assert snapshot(table) == before
        for session in sessions:
            assert access(session, table == 'member') == 200
        # Password reset is a separate management write endpoint.
        if sessions:
            reset = {'id': row_id, 'username': fields['username'], 'password': payload['password']}
            before = snapshot(table)
            with fail(table):
                call('POST', path + '/repwd', reset, success=False)
            assert snapshot(table) == before, table
            call('POST', path + '/repwd', reset)
            for session in sessions:
                assert access(session, table == 'member') == revoked_status(table == 'member'), 'repwd kept stale sessions'
            sessions = [login(fields['username'], table == 'member') for _ in range(2)]
            call('POST', path + '/repwd', {**reset, 'id': 2147483647}, success=False)
        before = snapshot(table)
        # A 23-byte prefix used to select the existing row and discard the suffix.
        call('DELETE', path + f'?id={row_id:023d}%39invalid', success=False)
        assert snapshot(table) == before, table
        if table in ('role', 'memberGroup'):
            child, name, link = ('user', 'user', 'role') if table == 'role' else ('member', 'username', 'groupId')
            linked = execute(f"INSERT INTO {child}({name},{link},isDelete) VALUES('linked_account',?,0)", (row_id,))
            _, denied = call('DELETE', f'{path}?id={row_id}', success=False)
            assert '关联' in denied['message'] and snapshot(table) == before
            execute(f'ALTER TABLE {child} RENAME TO offline_accounts')
            try:
                call('DELETE', f'{path}?id={row_id}', success=False)
                assert snapshot(table) == before, table
            finally:
                execute(f'ALTER TABLE offline_accounts RENAME TO {child}')
            execute(f'UPDATE {child} SET isDelete=1 WHERE id=?', (linked,))
        for ignore in (False, True):
            with fail(table, ignore=ignore):
                call('DELETE', path + '?id=' + str(row_id), success=False)
            assert snapshot(table) == before, table
            for session in sessions:
                assert access(session, table == 'member') == 200, 'failed deletion revoked a session'
        call('DELETE', path + '?id=' + str(row_id))
        assert query(f'SELECT isDelete FROM "{table}" WHERE id=?', (row_id,)) == [(1,)]
        if table in ('role', 'memberGroup'):
            status, _, html = request(port, 'GET', form, cookie=cookie)
            assert status == 200 and value.encode() not in html
        if table != 'menu':
            deleted = snapshot(table)
            view = path.replace('/admin/', '/admin/view/') + f'/edit?id={row_id}'
            assert request(port, 'GET', view, cookie=cookie)[0] == 404
            call('PUT', path, dict(update, name='stale_edit'), success=False)
            call('DELETE', f'{path}?id={row_id}', success=False)
            if sessions:
                call('POST', path + '/repwd', reset, success=False)
            assert snapshot(table) == deleted
        if table == 'member':
            reserved = {'username': fields['username'].upper(), 'password': password}
            _, duplicate = call('POST', path, reserved, success=False)
            assert duplicate['message'] == '用户名已存在！', duplicate
            api('POST', '/api/v1/register', reserved, code=409)
        for session in sessions:
            assert access(session, table == 'member') == revoked_status(table == 'member'), 'deleted account session still accepted'
        call('DELETE', path + '?id=2147483647', success=False)
        assert request(port, 'GET', '/admin/auth/user', cookie=cookie)[0] == 200, 'unrelated session revoked'
    print('PASS management writes: SQL failures, ignored/missing rows, retries and account session revocation')

    # Creation must bind levels and timestamps to their matching SQL columns.
    auth_id = query("SELECT authID FROM uris WHERE uri='/admin/option' AND isBackend=1")[0][0]
    role = {'name': 'level_regression', 'desc': '', 'authList': json.dumps([auth_id]), 'authLevel': 500}
    _, created = call('POST', '/admin/auth/role', role)
    role_id = created['data']['id']
    level, created_at, updated_at = query('SELECT authLevel,createTime,updateTime FROM role WHERE id=?', (role_id,))[0]
    assert level == 500 and created_at == updated_at and created_at > 1_500_000_000_000_000
    _, created = call('POST', '/admin/auth/user', {'username': 'level_admin', 'role': role_id,
        'authLevel': 300, 'password': client_hash('level_admin', password)})
    user_id = created['data']['id']
    assert query('SELECT authLevel FROM user WHERE id=?', (user_id,)) == [(300,)]
    level_file = target / 'data/options/level-regression.json'
    level_file.write_text(json.dumps({'title': 'Test only', 'authLevel': 400, 'classList': []}), encoding='utf-8')
    try:
        session = login('level_admin')
        path = '/admin/option?file=level-regression.json'
        call('GET', path, auth=session)
        # Keep the session and level. Only the role's actual grants change.
        for grants in ('[]', 'broken', json.dumps([auth_id + 2**32])):
            call('PUT', '/admin/auth/role', dict(role, id=role_id, authList=grants))
            assert request(port, 'GET', path, cookie=session)[0] == 403
        execute('UPDATE role SET authList=? WHERE id=?', (role['authList'], role_id))
        call('GET', path, auth=session)  # a cache miss still consults the current row
        call('PUT', '/admin/auth/role', dict(role, id=role_id, authList=json.dumps([auth_id, auth_id])))
        call('GET', path, auth=session)
        lower = {**role, 'id': role_id, 'authLevel': 0}
        with fail('role'):
            call('PUT', '/admin/auth/role', lower, success=False)
        call('GET', path, auth=session)
        call('PUT', '/admin/auth/role', lower)
        assert request(port, 'GET', path, cookie=session)[0] == revoked_status()
        call('GET', path, auth=login('level_admin'), success=False)
        assert access(cookie) == 200, 'role update revoked an unrelated role'
    finally:
        level_file.unlink()
    call('DELETE', '/admin/auth/user?id=' + str(user_id))
    call('DELETE', '/admin/auth/role?id=' + str(role_id))
    print('PASS role/admin creation levels, timestamps and role downgrade session revocation')

    attachment_file = target / 'data/uploads/write-regression.txt'
    attachment_file.parent.mkdir(parents=True, exist_ok=True)
    attachment_file.write_bytes(b'attachment failure regression')
    execute("INSERT INTO attachment(xid,filename,ext,mime,path,size) VALUES(?,?,?,?,?,?)",
            ('write-regression', 'write-regression.txt', 'txt', 'text/plain', 'write-regression.txt', attachment_file.stat().st_size))
    def attachments(query):
        return call('GET', '/admin/attachment/list?' + query)[1]

    # Identical timestamps must retain rowid order across pages and filters.
    execute("INSERT INTO attachment(xid,modelName,accessType,createTime,isDelete) VALUES "
            "('tie-a','write-ties',2,123,0),('tie-b','write-ties',0,123,0),"
            "('tie-hidden','write-ties',2,123,1),('tie-c','write-ties',2,123,0)")
    for query_string, expected in [('limit=2', ['tie-a', 'tie-b']), ('limit=2&page=2', ['tie-c']),
                                   ('accessType=2&limit=1&page=2', ['tie-c'])]:
        assert [r['xid'] for r in attachments('modelName=write-ties&' + query_string)['data']] == expected
    execute("DELETE FROM attachment WHERE xid IN ('tie-a','tie-b','tie-hidden','tie-c')")
    model = 'm' * 130
    key = 'x' * 47
    execute('UPDATE attachment SET xid=?, modelName=? WHERE xid=?', (key, model, 'write-regression'))
    call('GET', '/admin/attachment/get?xid=' + key + 'x', success=False)
    call('POST', '/admin/attachment/delete?xid=' + key + 'x', success=False)
    assert attachment_file.exists()
    assert not attachments('accessType=00000001')['count']
    assert not attachments('modelName=' + model[:63])['count']
    listing = attachments('modelName=' + model)['data']
    detail = call('GET', '/admin/attachment/get?xid=' + '%78' * 47)[1]['data']
    assert detail.pop('path') == attachment_file.name and detail.pop('remark') == ''
    assert listing == [detail]
    execute('UPDATE attachment SET xid=? WHERE xid=?', ('x' * 63, key))
    assert request(port, 'GET', '/attachment?xid=' + 'x' * 64)[0] == 404
    execute('UPDATE attachment SET xid=? WHERE xid=?', ('x' * 64, 'x' * 63))
    assert request(port, 'GET', '/attachment?xid=' + 'x' * 64)[2] == attachment_file.read_bytes()
    execute('UPDATE attachment SET xid=? WHERE xid=?', ('write-regression', 'x' * 64))
    execute('UPDATE attachment SET modelName=? WHERE xid=?', ("Sam's files", 'write-regression'))
    filters = 'modelName=Sam%27s+files&ext=txt&accessType=0&filename=%25regress%25'
    page = attachments(filters)
    assert page['count'] == 1 and [r['xid'] for r in page['data']] == ['write-regression']
    assert attachments('filename=%25write-regression%25')['count'] == 1
    assert attachments('filename=%25no-such-file%25')['count'] == 0
    assert attachments(filters.replace('accessType=0', 'accessType=1'))['count'] == 0
    page = attachments(filters + '&page=21474838&limit=100')
    assert page['count'] == 1 and not page['data']
    save = {'xid': 'write-regression', 'remark': 'updated', 'allowHotlink': True, 'accessType': 0, 'price': 0}
    for ignore in (False, True):
        with fail('attachment', ignore=ignore):
            call('POST', '/admin/attachment/save', save, success=False)
            call('POST', '/admin/attachment/delete?xid=write-regression', success=False)
        assert attachment_file.read_bytes() == b'attachment failure regression'
        assert query("SELECT isDelete,remark FROM attachment WHERE xid='write-regression'") == [(0, '')]
    call('POST', '/admin/attachment/save', save)
    call('POST', '/admin/attachment/save', {**save, 'xid': 'missing-attachment'}, success=False)
    call('POST', '/admin/attachment/delete?xid=missing-attachment', success=False)
    call('POST', '/admin/attachment/delete?xid=write-regression')
    assert not attachment_file.exists()
    assert not attachments(filters)['count']
    call('POST', '/admin/attachment/save', save, success=False)
    call('POST', '/admin/attachment/delete?xid=write-regression', success=False)
    assert query("SELECT isDelete,remark FROM attachment WHERE xid='write-regression'") == [(1, 'updated')]
    print('PASS attachment save/delete: missing and deleted rows, SQL failures preserve file, successful cleanup')

    # Admin passwords keep both SHA-256 stages, exact UTF-8 bytes and hex case.
    username = 'hash_admin_\u6d4b\u8bd5'
    initial_password = '  Old-\u5bc6\u7801-\U0001f511  '
    new_password = '  New-\u5bc6\u7801-\U0001f512  '
    payload = {'username': username, 'password': client_hash(username, initial_password), 'role': 1}
    _, created = call('POST', '/admin/auth/user', payload)
    account_id = created['data']['id']

    def stored_hash(secret):
        salt, stored = query('SELECT salt,pwd FROM user WHERE id=?', (account_id,))[0]
        assert len(salt) == 32 and set(salt) <= set('0123456789ABCDEF'), 'invalid random salt'
        expected = hashlib.sha256((username + salt + client_hash(username, secret)).encode()).hexdigest().upper()
        assert stored == expected, 'incomplete or inconsistent password hashing'
        return salt

    old_salt = stored_hash(initial_password)
    old_session = login(username, secret=initial_password)
    reset = {'id': account_id, 'username': username, 'password': client_hash(username, new_password)}
    before = snapshot('user')
    for invalid in ('plaintext-password', 'a' * 63, 'a' * 65, 'g' * 64, 'A' * 64):
        call('POST', '/admin/auth/user', {**payload, 'username': 'invalid_hash_admin', 'password': invalid}, success=False)
        call('POST', '/admin/auth/user/repwd', {**reset, 'password': invalid}, success=False)
        assert snapshot('user') == before, 'malformed client hash modified an account'
    wrong_name = 'another_admin'
    call('POST', '/admin/auth/user/repwd', {
        **reset, 'username': wrong_name, 'password': client_hash(wrong_name, new_password)}, success=False)
    assert snapshot('user') == before, 'mismatched ID/username changed the password'
    assert access(old_session) == 200, 'rejected reset revoked an existing session'
    call('POST', '/admin/auth/user/repwd', reset)
    assert stored_hash(new_password) != old_salt, 'password reset reused the old salt'
    assert access(old_session) == revoked_status(), 'password reset kept the old session'
    call('POST', login_path, payload, auth=None, success=False)
    login(username, secret=new_password)
    call('DELETE', '/admin/auth/user?id=' + str(account_id))
    before = snapshot('user')
    call('POST', '/admin/auth/user/repwd', reset, success=False)
    assert snapshot('user') == before, 'reset modified a deleted account'
    print('PASS admin password add/reset/login: UTF-8 double hash, new salt, invalid hash and target rejection')

    # Removing the account that owns the current request must not free that
    # request's retained session before the response has finished.
    username = 'write_self_delete'
    _, created = call('POST', '/admin/auth/user', {
        'username': username, 'password': client_hash(username,password), 'role': 1})
    own_cookie = login(username)
    call('DELETE', '/admin/auth/user?id=' + str(created['data']['id']), auth=own_cookie)
    assert access(own_cookie) == revoked_status()
    assert request(port, 'GET', '/admin/auth/user', cookie=cookie)[0] == 200
    print('PASS self-deletion safely completes and revokes the current account session')

    # Moving a category's children and deleting the category is one operation.
    # A failure in either SQL statement must leave both tables unchanged.
    links = (
        ('authGroup', '/admin/auth/group', 'auth', '/admin/auth/auth', 'groupID', {}),
        ('memberAuthGroup', '/admin/member/authgroup', 'memberAuth', '/admin/member/auth', 'groupID', {}),
        ('auth', '/admin/auth/auth', 'uris', None, 'authID', {'groupID': 1}),
        ('memberAuth', '/admin/member/auth', 'uris', None, 'authID', {'groupID': 1}),
    )
    for parent, path, child, child_path, field, extra in links:
        _, created = call('POST', path, {'name': 'write_parent_' + parent, 'desc': '', 'sort': 0, **extra})
        parent_id = created['data']['id']
        if child_path:
            _, created = call('POST', child_path, {'name': 'write_child_' + parent, 'desc': '', 'sort': 0, field: parent_id})
            child_id = created['data']['id']
            _, listing = call('GET', path + '?search=write_parent_' + parent)
            assert listing['count'] == 1 and listing['data'][0]['authCount'] == 1, listing
            # Category selectors work independently. A failed full load must not
            # publish an empty checklist or prevent a retry after recovery.
            editor = 'auth/role' if child == 'auth' else 'member/group'
            choices = f'/admin/view/{editor}/add'
            execute(f'ALTER TABLE "{child}" RENAME TO saved_permissions')
            try:
                selector = child_path.replace('/admin/', '/admin/view/') + '/add'
                status, _, body = request(port, 'GET', selector, cookie=cookie)
                assert status == 200 and ('write_parent_' + parent).encode() in body
                assert request(port, 'GET', choices, cookie=cookie)[0] == 500
                if child == 'auth':
                    assert request(port, 'GET', '/admin/trace/auth?type=group', cookie=cookie)[0] == 500
            finally:
                execute(f'ALTER TABLE saved_permissions RENAME TO "{child}"')
            status, _, body = request(port, 'GET', choices, cookie=cookie)
            assert status == 200 and body.count(('write_child_' + parent).encode()) == 1
            execute(f'UPDATE "{parent}" SET isDelete=1 WHERE id=1')
            try:
                call('DELETE', path + '?id=' + str(parent_id), success=False)
                assert query(f'SELECT groupID FROM "{child}" WHERE id=?', (child_id,)) == [(parent_id,)]
            finally:
                execute(f'UPDATE "{parent}" SET isDelete=0 WHERE id=1')
        else:
            backend = int(parent == 'auth')
            uri = '/admin/view/tool/reload' if backend else '/api/v1/notify/list'
            child_id = query('SELECT id FROM uris WHERE uri=?', (uri,))[0][0]
            call('PUT', '/admin/auth/uris', dict(id=child_id, authID=parent_id, desc='test', needAuth=1,
                                                 isBackend=backend, isPersistent=1))
            other = execute('INSERT INTO uris(authID,uri,isBackend,isPersistent) VALUES(?,?,?,1)',
                            (parent_id, '/__write/other_' + parent, 1 - backend))

            def live_grant():
                _, routes = call('GET', '/admin/trace/route')
                return next(row['authId'] for row in routes['data'] if row['uri'] == uri)

            assert live_grant() == parent_id
        for failing_table, ignore in ((child, True), (child, False), (parent, False)):
            before_parent, before_child = snapshot(parent), snapshot(child)
            with fail(failing_table, ignore=ignore):
                call('DELETE', path + '?id=' + str(parent_id), success=False)
            assert snapshot(parent) == before_parent and snapshot(child) == before_child, (parent, 'partial write')
            if not child_path:
                assert live_grant() == parent_id
        call('DELETE', path + '?id=' + str(parent_id))
        if not child_path:
            assert live_grant() == 1
            assert query('SELECT authID FROM uris WHERE id=?', (other,)) == [(parent_id,)]
        assert query(f'SELECT "{field}" FROM "{child}" WHERE id=?', (child_id,)) == [(1,)]
        if child_path:
            before = snapshot(child)
            for invalid in (parent_id, 2147483647):
                stale = dict(name='stale', desc='', sort=0, groupID=invalid)
                call('POST', child_path, stale, success=False)
                call('PUT', child_path, dict(stale, id=child_id), success=False)
            assert snapshot(child) == before
            status, _, body = request(port, 'GET', f'/admin/view/{editor}/edit?id=1', cookie=cookie)
            assert status == 200 and body.count(('write_child_' + parent).encode()) == 1
            assert ('write_parent_' + parent).encode() not in body
            # A checked item belongs only to the current editor. Reopen the
            # same subject after changing the selection without reloading the catalog.
            subjects = 'role' if child == 'auth' else 'memberGroup'
            sid = execute(f"INSERT INTO {subjects}(name,authList,isDelete) VALUES('editor_check',?,0)",
                          (json.dumps([child_id, child_id]),))
            url = f'/admin/view/{editor}/edit?id={sid}'
            try:
                for checked in (True, False):
                    status, _, html = request(port, 'GET', url, cookie=cookie)
                    item, = [line for line in html.splitlines() if ('write_child_' + parent).encode() in line]
                    assert status == 200 and (b' checked>' in item) == checked
                    if checked:
                        execute(f"UPDATE {subjects} SET authList='[]' WHERE id=?", (sid,))
            finally:
                execute(f'DELETE FROM {subjects} WHERE id=?', (sid,))
            assert request(port, 'GET', url, cookie=cookie)[0] == 404
    print('PASS permission reassignment/deletion rollback and retry')

    plan = query('EXPLAIN QUERY PLAN SELECT count(*) FROM memberAuth WHERE groupID=? AND isDelete=0', (1,))
    assert any('SEARCH' in row[3] and 'idx_member_auth_group' in row[3] for row in plan), plan
    plan = query('EXPLAIN QUERY PLAN SELECT id,name FROM memberAuth WHERE isDelete=0 ORDER BY sort,id LIMIT 20')
    assert 'idx_member_auth_sort' in str(plan) and 'TEMP B-TREE' not in str(plan), plan

    # The count must include the same join and plugin filter as the page.
    orphan = execute("INSERT INTO auth(groupID,name,isDelete) VALUES(-1,'write_orphan',0)")
    _, listing = call('GET', '/admin/auth/auth?search=write_orphan')
    assert listing['count'] == 0 and not listing['data']
    execute('DELETE FROM auth WHERE id=?', (orphan,))
    uri_id = execute("INSERT INTO uris(uri,plugin_xid,namespace,isPersistent) VALUES('/__write/plugin','write_demo','write_ns',1)")
    path = '/admin/auth/uris?plugin=write_demo&search=write_ns'
    owners = ['2', '10', '', None, '10', 'test\0plugin']
    for i, owner in enumerate(owners):
        execute('INSERT INTO uris(uri,plugin_xid) VALUES(?,?)', (f'/__write/owner/{i}', owner))
    expected = query("SELECT DISTINCT plugin_xid FROM uris WHERE plugin_xid<>'' ORDER BY plugin_xid")
    assert call('GET', path)[1]['plugins'] == [name for name, in expected]
    execute("DELETE FROM uris WHERE uri GLOB '/__write/owner/*'")
    _, listing = call('GET', path)
    assert listing['count'] == 1 and listing['data'][0]['id'] == uri_id and 'write_demo' in listing['plugins']
    assert listing['data'][0]['routeActive'] is True
    _, empty = call('GET', path + '&limit=100&page=9223372036854775807')
    assert empty['count'] == 1 and not empty['data'] and empty['plugins'] == listing['plugins']
    assert call('GET', '/admin/auth/uris?plugin=__core__&search=write_ns')[1]['count'] == 0
    assert call('GET', '/admin/auth/uris?plugin=__all__&search=write_ns')[1]['count'] == 1
    # The stock editor sends neither ownership field. Saving an unloaded
    # route must not turn it into an auto-discovered row and delete it.
    form = dict(id=uri_id, authID=1, desc='edited', sort=3, isBackend=0, needAuth=1, needLog=0, keepActive=1)
    meta = 'SELECT desc,isPersistent,namespace FROM uris WHERE id=?'
    call('PUT', '/admin/auth/uris', form)
    assert query(meta, (uri_id,)) == [('edited', 1, 'write_ns')]
    call('PUT', '/admin/auth/uris', dict(form, namespace=''))
    assert query(meta, (uri_id,)) == [('edited', 1, 'auto')]
    execute("UPDATE uris SET namespace='changed' WHERE id=?", (uri_id,))
    call('PUT', '/admin/auth/uris', dict(form, isPersistent=1))
    assert query(meta, (uri_id,)) == [('edited', 1, 'changed')]
    prefix = 'p' * 95
    execute('UPDATE uris SET plugin_xid=? WHERE id=?', (prefix, uri_id))
    _, renamed = call('GET', '/admin/auth/uris?plugin=' + prefix)
    assert renamed['count'] == 1 and prefix in renamed['plugins'] and 'write_demo' not in renamed['plugins']
    assert call('GET', '/admin/auth/uris?plugin=' + prefix + 'x')[1]['count'] == 0
    execute(f'CREATE TRIGGER remove_uri AFTER UPDATE ON uris WHEN NEW.id={uri_id} '
            'BEGIN DELETE FROM uris WHERE id=NEW.id; END')
    try:
        call('PUT', '/admin/auth/uris', dict(form, desc='removed'), success=False)
        assert query(meta, (uri_id,)) == [('edited', 1, 'changed')]
    finally:
        execute('DROP TRIGGER remove_uri')
    for ignore in (True, False):
        with fail('uris', 'DELETE', ignore=ignore):
            call('PUT', '/admin/auth/uris', dict(form, desc='rollback', isPersistent=0), success=False)
        assert query(meta, (uri_id,)) == [('edited', 1, 'changed')]
    call('PUT', '/admin/auth/uris', dict(form, isPersistent=0))
    assert not query(meta, (uri_id,))

    # Both plugin plans must agree on sort ties, NULL sort keys and search.
    with db_transaction(database) as db:
        db.executemany("INSERT INTO uris(uri,plugin_xid,sort,desc) VALUES(?,'write_many',?,?)",
                       [(f'/__write/ordered/{i}', i % 5 if i % 9 else None, 'first' if i < 256 else 'last')
                        for i in range(257)])
    for term, expected in (('first', 256), ('%', 257)):
        _, page = call('GET', '/admin/auth/uris?plugin=write_many&limit=10&page=26&search=' + term.replace('%', '%25'))
        ids = query("SELECT id FROM uris WHERE plugin_xid='write_many' AND desc LIKE ? ORDER BY sort,id LIMIT 10 OFFSET 250", (term,))
        assert page['count'] == expected and [r['id'] for r in page['data']] == [i for i, in ids]
    execute("DELETE FROM uris WHERE plugin_xid='write_many'")

    # URI edits must not mutate in-memory authorization on a failed SQL write.
    uri = query('SELECT id,authID,uri,desc,isBackend,needAuth,needLog,keepActive,sort FROM uris WHERE uri=?', ('/admin/auth/user',))[0]
    payload = dict(zip(('id', 'authID', 'uri', 'desc', 'isBackend', 'needAuth', 'needLog', 'keepActive', 'sort'), uri))
    before = snapshot('uris')
    with fail('uris'):
        call('PUT', '/admin/auth/uris', {**payload, 'authID': 2147483647}, success=False)
    assert snapshot('uris') == before
    assert access(cookie) == 200
    call('PUT', '/admin/auth/uris', {**payload, 'authID': 2147483647})
    assert access(cookie) == 403, 'successful URI write did not update authorization'
    with fail('logs', 'INSERT'):
        assert access(cookie) == 403
    call('PUT', '/admin/auth/uris', payload)
    assert access(cookie) == 200
    call('PUT', '/admin/auth/uris', {**payload, 'id': 2147483647}, success=False)

    # Member APIs keep their existing code/msg response contract, including
    # failure cases, and update the session only after a successful SQL write.
    username = 'write_api'
    registration = {'username': username, 'password': password}
    before = snapshot('member')
    for ignore in (False, True):
        with fail('member', 'INSERT', ignore=ignore):
            result = api('POST', '/api/v1/register', registration, code=500)
            assert result.get('data') is None
        assert snapshot('member') == before
    member_id = api('POST', '/api/v1/register', registration)['data']['id']
    member_cookie = login(username.upper(), member=True)
    for avatar in ('/legacy\0suffix', None, ''):
        execute('UPDATE member SET avatar=? WHERE id=?', (avatar, member_id))
        profile = api('GET', '/api/v1/profile', auth=member_cookie)['data']
        assert profile['avatar'] == (avatar or '') and profile['balance_micros'] == 0
        assert profile['balance_available'] and profile['phone_verified_at'] == profile['email_verified_at'] == 0
    before = snapshot('member')
    with fail('member'):
        api('PUT', '/api/v1/profile', {'nickname': 'write_api_after'}, member_cookie, code=500)
    assert snapshot('member') == before
    api('PUT', '/api/v1/profile', {'nickname': 'write_api_after'}, member_cookie)
    assert query('SELECT nickname FROM member WHERE id=?', (member_id,)) == [('write_api_after',)]
    new_password = password + '-changed'
    reset = {'oldPassword': registration['password'], 'newPassword': new_password}
    before = snapshot('member')
    with fail('member'):
        api('POST', '/api/v1/profile/password', reset, member_cookie, code=500)
    assert snapshot('member') == before
    api('POST', '/api/v1/profile/password', reset, member_cookie)
    api('POST', '/api/v1/login', {'identifier': username, 'password': new_password})
    print('PASS member API registration/profile/password failures and recovery')

    username = 'write_balance'
    _, created = call('POST', '/admin/member/user', {'username': username, 'password': password, 'groupId': 1, 'status': 1})
    member_id = created['data']['id']
    payload = {'id': member_id, 'type': 0, 'amount': 100, 'remark': 'write regression'}
    before_member, before_logs = snapshot('member'), snapshot('memberBalanceLog')
    balance_path = '/admin/member/user/balance'
    credentials = {'username': admin, 'password': client_hash(admin, password)}
    for ignore in (False, True):
        with fail('logs', 'INSERT', ignore=ignore):
            for path, data, auth in ((login_path, credentials, None), (balance_path, payload, cookie)):
                status, headers, body = request(port, 'POST', path, data, auth)
                assert status == 503 and json.loads(body)['result'] is False and 'Set-Cookie' not in headers
            assert access(None) == revoked_status()
            assert access(cookie) == 503
            assert request(port, 'GET', '/admin/menu', cookie=cookie)[0] == 200
        assert snapshot('member') == before_member and snapshot('memberBalanceLog') == before_logs
    # No zero-value ledger entries, truncated reasons or wrapped debit codes.
    for fields in (dict(amount=0), dict(amount=1.8), dict(amount='3'), dict(type='2'),
                   dict(type=2**32+2), dict(type=2-2**32), dict(remark='a\0b')):
        call('POST', balance_path, dict(payload, **fields), success=False)
    call('POST', balance_path, {'id': member_id}, success=False)
    assert snapshot('member') == before_member and snapshot('memberBalanceLog') == before_logs
    # A failed balance ledger insert must roll back the preceding balance update.
    with fail('memberBalanceLog', 'INSERT'):
        call('POST', balance_path, payload, success=False)
    # An outer savepoint can fail to commit while another connection holds a reader.
    with without_audit(port, database, cookie, request, balance_path), db_transaction(database, timeout=0.5) as reader:
        reader.execute('BEGIN')
        reader.execute('SELECT id FROM member LIMIT 1').fetchone()
        status, _, waits = request(port, 'POST', '/__test/write-scope')
        assert (status, waits) == (200, b'1'), (status, waits)
        status, _, body = request(port, 'POST', balance_path, payload, cookie, timeout=60)
        assert status == 200 and not json.loads(body)['result'], body
        reader.rollback()
        reader.execute('BEGIN IMMEDIATE')
        reader.rollback()
    assert snapshot('member') == before_member and snapshot('memberBalanceLog') == before_logs
    call('POST', balance_path, payload)
    assert query('SELECT balance FROM member WHERE id=?', (member_id,)) == [(100,)]

    balance_cookie = login(username, member=True)
    # Only the full editor needs security questions. Neither balance lookup needs recovery state.
    editor = f'/admin/view/member/user/edit?id={member_id}'
    wallet = f'/admin/view/member/user/balance?id={member_id}'
    for table, status in (('member_security_question', 500), ('member_security_recovery', 200)):
        execute(f'ALTER TABLE {table} RENAME TO offline_details')
        try:
            assert api('GET', '/api/v1/balance', auth=balance_cookie)['data']['balance'] == 100
            code, _, body = request(port, 'GET', wallet, cookie=cookie)
            assert code == 200 and '1.00 元'.encode() in body
            assert request(port, 'GET', editor, cookie=cookie)[0] == status
        finally:
            execute(f'ALTER TABLE offline_details RENAME TO {table}')
    assert request(port, 'GET', editor, cookie=cookie)[0] == 200
    # Group 1 and role 1 both hold grant 1. They must remain independent.
    name, desc, grants, level = query('SELECT name,desc,authList,authLevel FROM memberGroup WHERE id=1')[0]
    group = dict(id=1, name=name, desc=desc, authLevel=level)
    for ids, expected in [('[]', 403), (grants, 200)]:
        call('PUT', '/admin/member/group', dict(group, authList=ids))
        assert request(port, 'GET', '/api/v1/notify/list', cookie=balance_cookie)[0] == expected
        assert request(port, 'GET', '/admin/view/tool/reload', cookie=cookie)[0] == 200
    print('PASS independent member grants and live role grants on existing sessions')
    execute("INSERT INTO memberBalanceLog(memberId,amount) SELECT id,42 FROM member WHERE username='write_api'")
    history = '/api/v1/balance/log?limit=100&page='
    rows = api('GET', history + '1', auth=balance_cookie)['data']
    assert len(rows) == 1 and rows[0]['amount'] == rows[0]['balance'] == 100
    assert rows[0]['remark'] == payload['remark'] and rows[0]['createTime'] > 0
    update = "UPDATE memberBalanceLog SET remark=?,operator=? WHERE memberId=?"
    for remark, actor in ((None, None), ('left\0right', 'op\0name')):
        execute(update, (remark, actor, member_id))
        assert api('GET', history + '1', auth=balance_cookie)['data'] == [
            dict(rows[0], remark=remark or '', operator=actor or '')]
    execute("UPDATE memberBalanceLog SET remark=CAST(x'FF' AS TEXT) WHERE memberId=?", (member_id,))
    try:
        status, headers, body = request(port, 'GET', history + '1', cookie=balance_cookie)
        assert status == 500 and headers['Content-Type'].startswith('application/json')
        assert headers['Cache-Control'] == 'no-store' and headers['X-Content-Type-Options'] == 'nosniff'
        assert json.loads(body)['code'] == 500 and json.loads(body)['data'] is None
    finally:
        execute(update, (payload['remark'], rows[0]['operator'], member_id))
    assert api('GET', history + '1', auth=balance_cookie)['data'] == rows
    assert api('GET', history + '9223372036854775807', auth=balance_cookie)['data'] == []
    maximum = 100_000_000_000  # XBILL_MAX_AMOUNT converted from micro-units to cents
    call('POST', balance_path, dict(payload, amount=maximum - 100))
    assert api('GET', history + '1', auth=balance_cookie)['data'][0]['balance'] == maximum
    before_member, before_logs = snapshot('member'), snapshot('memberBalanceLog')
    for amount in (1, 2**63 - 1, -(2**63), -maximum - 1):
        call('POST', balance_path, dict(payload, amount=amount), success=False)
    assert snapshot('member') == before_member and snapshot('memberBalanceLog') == before_logs
    call('POST', balance_path, dict(payload, amount=-maximum))
    assert api('GET', history + '1', auth=balance_cookie)['data'][0]['balance'] == 0
    for kind, amount, expected in [(1, 100, 100), (2, 30, 70), (2, -10, 60)]:
        call('POST', balance_path, dict(payload, type=kind, amount=amount))
        assert query('SELECT balance FROM member WHERE id=?', (member_id,)) == [(expected,)]
    call('POST', balance_path, dict(payload, type=2, amount=61), success=False)
    rows = api('GET', history + '1', auth=balance_cookie)['data']
    assert [(r['type'], r['amount'], r['balance']) for r in rows[:3]] == [(2, -10, 60), (2, -30, 70), (1, 100, 100)]
    assert query('SELECT balance FROM member WHERE id=?', (member_id,)) == [(60,)]
    print('PASS legacy balance range, signed and unsigned debits, overdraft and ledger consistency')

    # F1: a failed disable must not revoke sessions; a successful one must.
    username = 'write_disable'
    _, created = call('POST', '/admin/member/user', {
        'username': username, 'password': password,
        'groupId': 1, 'status': 1})
    disable_id = created['data']['id']
    disable = {'id': disable_id, 'groupId': 1, 'authLevel': 0, 'nickname': 'n',
               'avatar': '', 'status': 0}
    session = login(username, member=True)
    # The admin form never sends avatar. A profile edit made after opening it must survive.
    assert request(port, 'GET', f'/admin/view/member/user/edit?id={disable_id}', cookie=cookie)[0] == 200
    api('PUT', '/api/v1/profile', {'avatar': '/头像.png'}, auth=session)
    edit = dict(id=disable_id, groupId=1, authLevel=0, nickname='changed', status=1)
    call('PUT', '/admin/member/user', edit)
    assert api('GET', '/api/v1/profile', auth=session)['data']['avatar'] == '/头像.png'
    for invalid in ('broken\0url', 42):
        call('PUT', '/admin/member/user', dict(edit, avatar=invalid), success=False)
    assert query('SELECT avatar FROM member WHERE id=?', (disable_id,)) == [('/头像.png',)]
    for avatar in ('/' + 'x' * 511, '', '/next.png', None):
        call('PUT', '/admin/member/user', dict(edit, avatar=avatar))
        assert api('GET', '/api/v1/profile', auth=session)['data']['avatar'] == (avatar or '')
    with fail('member'):
        call('PUT', '/admin/member/user', disable, success=False)
    assert access(session, member=True) == 200, 'failed disable revoked a session'
    call('PUT', '/admin/member/user', disable)
    assert access(session, member=True) == 401, 'disable did not revoke the session'
    print('PASS member disable revocation and failed-disable no-op (F1)')

    # Clearing an empty log set is legitimately successful (zero affected rows).
    text = '中文\x00tail\n"ok"'
    execute("INSERT INTO logs(user,ip,uri,method,param,body,createTime) VALUES(?,NULL,'/__write/log','POST',?,?,1)",
            ('smoke\0user', text, text))
    log_url = '/admin/logs?search=%25write/log&limit=100'
    _, page = call('GET', log_url)
    assert page['count'] == 1 and page['data'][0]['uri'] == '/__write/log'
    assert page['data'][0]['createTime'] == datetime.fromtimestamp(0).strftime('%Y-%m-%d %H:%M:%S')
    assert page['data'][0]['body'] == text and 'bodyEncoding' not in page['data'][0]
    assert page['data'][0]['user'] == 'smoke\0user' and page['data'][0]['ip'] == ''
    assert page['data'][0]['param'] == text and 'paramEncoding' not in page['data'][0]
    execute("UPDATE logs SET param=CAST(x'8081' AS TEXT),body=CAST(x'FF0061' AS TEXT) WHERE uri='/__write/log'")
    binary, = call('GET', log_url)[1]['data']
    assert (binary['paramEncoding'], binary['param']) == ('base64', 'gIE=')
    assert (binary['bodyEncoding'], binary['body']) == ('base64', '/wBh')
    _, empty = call('GET', log_url + '&page=9223372036854775807')
    assert empty['count'] == 1 and not empty['data'] and empty['retentionDays'] == page['retentionDays']
    assert call('GET', '/admin/logs?search=nosuchlog')[1]['count'] == 0
    with fail('logs', 'DELETE'):
        call('POST', '/admin/logs/clear', success=False)
    assert query("SELECT count(*) FROM logs WHERE uri='/__write/log'") == [(1,)]
    call('POST', '/admin/logs/clear')
    assert query("SELECT count(*) FROM logs WHERE uri='/__write/log'") == [(0,)]
    call('POST', '/admin/logs/clear')
    print('PASS URI write isolation, balance/log atomicity and log-clear failures')

    # E1 (campaign finding): management writes reject oversized fields, while
    # values at exactly the cap stay accepted.
    def oversize_rejected(path, payload, table, tweak):
        before = snapshot(table)
        call('POST', path, {**payload, **tweak}, success=False)
        assert snapshot(table) == before, (path, 'oversize write accepted', list(tweak))

    admin_payload = lambda name: {'username': name, 'password': client_hash(name, password), 'role': 1}
    member_payload = lambda name: {'username': name, 'password': password, 'groupId': 1, 'status': 1}
    oversize_rejected('/admin/auth/user', admin_payload('write_e1_user'), 'user', {'username': 'x' * 65})
    oversize_rejected('/admin/auth/user', admin_payload('write_e1_user'), 'user', {'password': 'x' * 129})
    oversize_rejected('/admin/auth/role', {'name': 'write_e1_role', 'desc': ''}, 'role', {'name': 'x' * 65})
    oversize_rejected('/admin/auth/role', {'name': 'write_e1_role', 'desc': ''}, 'role', {'desc': 'x' * 1025})
    oversize_rejected('/admin/auth/role', {'name': 'write_e1_role', 'desc': ''}, 'role', {'authList': 'x' * 4097})
    oversize_rejected('/admin/auth/group', {'name': 'write_e1_group', 'desc': ''}, 'authGroup', {'name': 'x' * 65})
    oversize_rejected('/admin/member/user', member_payload('write_e1_member'), 'member', {'nickname': 'x' * 65})
    oversize_rejected('/admin/member/user', member_payload('write_e1_member'), 'member', {'nickname': 'first\0last'})
    oversize_rejected('/admin/member/group', {'name': 'write_e1_mgroup', 'desc': ''}, 'memberGroup', {'desc': 'x' * 1025})
    _, created = call('POST', '/admin/auth/role', {'name': 'y' * 64, 'desc': 'z' * 1024, 'authList': '[]', 'authLevel': 0})
    call('DELETE', '/admin/auth/role?id=' + str(created['data']['id']))
    _, created = call('POST', '/admin/auth/user', admin_payload('u' * 64))
    call('DELETE', '/admin/auth/user?id=' + str(created['data']['id']))
    _, created = call('POST', '/admin/member/user', member_payload('write_e1_put'))
    member_edit = dict(id=created['data']['id'], groupId=1, authLevel=0, status=1)
    boundary = '名' * 21 + 'x'
    call('PUT', '/admin/member/user', dict(member_edit, nickname=boundary))
    call('PUT', '/admin/member/user', dict(member_edit, nickname='first\0last'), success=False)
    assert query('SELECT nickname FROM member WHERE id=?', (member_edit['id'],)) == [(boundary,)]
    before = snapshot('member')
    call('PUT', '/admin/member/user', {'id': created['data']['id'], 'groupId': 1, 'authLevel': 0,
                                       'nickname': 'n', 'email': 'x' * 129, 'phone': '', 'avatar': '', 'status': 1}, success=False)
    assert snapshot('member') == before, 'oversize email accepted'
    call('PUT', '/admin/member/user', {'id': created['data']['id'], 'groupId': 1, 'authLevel': 0,
                                       'nickname': 'n', 'avatar': 'x' * 513, 'status': 1}, success=False)
    call('DELETE', '/admin/member/user?id=' + str(created['data']['id']))
    print('PASS E1 oversize field rejection on management writes')
