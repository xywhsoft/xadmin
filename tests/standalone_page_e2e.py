"""Standalone page regressions on loopback with a disposable install-seed DB."""

from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import json
import shutil
import sqlite3
import time

from mainline_recovery_e2e import server as start, spare_port
from smoke import PASSWORD, USER, client_hash, fixture, limited_json, request


PAGES = '/admin/content/pages'
PAGE = '/admin/content/page'
SAVE = PAGE + '/save'
DELETE = PAGE + '/delete'
PRIMARY = '/standalone-test/page'
ALIAS = '/standalone-test/alias'
NEW = '/standalone-test/updated'
RAW = 'Standalone raw {{ unchanged }}\x00 页面'
EDITED = '\x00Saved as raw 页面\x00'


def checks(site, port):
    database = site / 'data/db/main.db'
    cookie = None

    def sql(statement, params=()):
        with closing(sqlite3.connect(database)) as db, db:
            return db.execute(statement, params).fetchall()

    def login():
        _, headers, body = request(port, 'POST', '/admin/login',
                                   {'username': USER, 'password': client_hash(USER, PASSWORD)})
        assert json.loads(body)['result'], body
        return headers['Set-Cookie'].split(';')[0]

    def api(method, path, body=None, ok=True):
        status, headers, raw = request(port, method, path, body, cookie)
        result = json.loads(raw)
        assert status == 200 and result['result'] is ok, (path, status, result)
        assert headers.get('Content-Type', '').startswith('application/json'), headers
        return result.get('data')

    def check_page(path, text, media='text/html; charset=utf-8'):
        status, headers, body = request(port, 'GET', path)
        assert (status, body) == (200, text.encode()), (path, status, body[:200])
        assert headers.get('Content-Type') == media, headers
        return headers

    base = {'title': 'Legacy page', 'status': 'enabled', 'content': RAW,
            'header': 'Content-Type: text/plain; charset=utf-8\nX-Standalone: regression',
            'uris': '\n ' + PRIMARY + '\t\r\n\n ' + ALIAS + '\n/features\n/plugin-static/standalone-test/readme.txt',
            'useTemplate': 1, 'cacheSeconds': 120}
    # Synthesize a legacy import with a nullable column, so we can exercise a
    # staged scan failing after it has already processed a valid enabled row.
    schema = sql("SELECT sql FROM sqlite_master WHERE name='standalone_page'")[0][0]
    legacy = schema.replace("header TEXT NOT NULL DEFAULT ''", "header TEXT DEFAULT ''")
    assert legacy != schema
    sql('DROP TABLE standalone_page')
    sql(legacy)
    poisoned = sql("INSERT INTO standalone_page (title,status,uris) VALUES ('Legacy row','enabled',?) RETURNING id",
                   ('/standalone-test/imported',))[0][0]
    with limited_json(site, 65536), start(site, port):
        cookie = login()
        assert request(port, 'GET', PAGES)[0] == 302
        status, _, editor = request(port, 'GET', '/admin/view/content/page', cookie=cookie)
        assert status == 200 and b'Standalone_Page_Editor' in editor
        assert all(name not in editor for name in (b'useTemplate', b'cacheSeconds', b'Tpl_Standalone_Page_Mode'))
        features = (site / 'site/features.html').read_bytes()
        for path in ('/', '/features', '/docs/plugin'):
            status, headers, body = request(port, 'GET', path)
            head, fields, empty = request(port, 'HEAD', path)
            assert status == head == 200 and not empty
            assert fields['Content-Length'] == headers['Content-Length'] == str(len(body))
            assert fields['Content-Type'] == headers['Content-Type'] == 'text/html; charset=utf-8'
        assert request(port, 'POST', '/features')[::2] == (404, (site / 'site/404.html').read_bytes())
        # Exceed the 32 MiB buffered reply limit with a file, then pick up a live replacement.
        with (site / 'site/index.html').open('wb') as page:
            page.seek(32 * 1024 * 1024)
            page.write(b'!')
        status, headers, body = request(port, 'GET', '/', timeout=30)
        assert status == 200 and len(body) == 32 * 1024 * 1024 + 1 and body[-1:] == b'!'
        del body
        home = site / 'site/index.html'
        pending = home.with_suffix('.next')
        home.rename(home.with_suffix('.previous'))
        assert request(port, 'GET', '/')[::2] == (404, b'<h1>404</h1>')
        versions = (b'updated', b'other' * 32768)
        home.write_bytes(versions[0])

        # Each response uses the length and bytes of one open file, even across replacements.
        def read_home(i):
            method = 'HEAD' if i % 3 == 0 else 'GET'
            status, headers, data = request(port, method, '/')
            length = int(headers['Content-Length'])
            assert status == 200 and any(length == len(v) and data == (b'' if method == 'HEAD' else v)
                                         for v in versions)

        with ThreadPoolExecutor(max_workers=8) as pool:
            for version in (versions[1], versions[0], versions[1]):
                pending.write_bytes(version)
                readers = pool.map(read_home, range(32))
                next(readers)
                # Windows can deny replacement until an active reader closes its handle.
                deadline = time.monotonic() + 3
                while True:
                    try:
                        pending.replace(home)
                        break
                    except PermissionError as error:
                        if time.monotonic() >= deadline or getattr(error, 'winerror', None) not in (5, 32):
                            raise
                        time.sleep(.005)
                list(readers)
        assert request(port, 'GET', '/')[::2] == (200, versions[1])
        page_id = api('POST', SAVE, base)['id']
        detail = api('GET', f'{PAGE}?id={page_id}')
        api('GET', f'{PAGE}?id={page_id:031d}9999', ok=False)
        assert (detail['useTemplate'], detail['cacheSeconds'], detail['content']) == (1, 120, RAW)
        assert check_page(PRIMARY, RAW, 'text/plain; charset=utf-8')['X-Standalone'] == 'regression'
        assert request(port, 'GET', '/features')[::2] == (200, features)
        assert request(port, 'GET', '/plugin-static/standalone-test/readme.txt')[0] == 404
        assert request(port, 'GET', PRIMARY + '/')[0] == 404
        draft_id = api('POST', SAVE, {'title': 'Draft', 'status': 'draft', 'uris': PRIMARY,
                                     'content': 'draft'})['id']
        api('GET', f'{PAGE}?id={draft_id}')
        pages = api('GET', PAGES)
        assert len(pages) == 3 and pages[1] == detail
        fields = ('id', 'title', 'status', 'uris', 'updateTime')
        summary = api('GET', PAGES + '?summary=1')
        assert summary == [{key: page[key] for key in fields} for page in pages]
        assert api('GET', f'{PAGES}?pageId={page_id}') == [detail]
        assert api('GET', f'{PAGES}?summary=1&pageId={draft_id}') == summary[:1]
        api('GET', PAGES + '?pageId=9223372036854775808', ok=False)

        # Metadata used for publication must not turn into a different C string.
        edit = dict(base, id=draft_id, uris='/standalone-test/preview')
        for key in ('status', 'uris', 'header'):
            api('POST', SAVE, dict(edit, **{key: edit[key] + '\0extra'}), ok=False)
            assert api('GET', f'{PAGE}?id={draft_id}') == pages[0]
            assert request(port, 'GET', edit['uris'])[0] == 404
        title = 'Name\0tail'
        api('POST', SAVE, dict(edit, title=title, status='draft'))
        assert api('GET', f'{PAGE}?id={draft_id}')['title'] == title
        assert api('GET', PAGES + '?summary=1')[0]['title'] == title
        api('POST', SAVE, pages[0])
        pages = api('GET', PAGES)
        summary = api('GET', PAGES + '?summary=1')

        # Never publish a prefix when all pages together or a single encoded row exceeds the budget.
        for content in ('a' * 65536, '\t' * 33000):
            sql("UPDATE standalone_page SET content=? WHERE id=?", (content, draft_id))
            for path in (PAGES, f'{PAGES}?pageId={draft_id}', f'{PAGE}?id={draft_id}'):
                code, h, raw = request(port, 'GET', path, cookie=cookie)
                assert code == 500 and h['Content-Type'].startswith('application/json')
                assert json.loads(raw) == {'result': False, 'message': 'encode page failed'}
            assert api('GET', PAGES + '?summary=1') == summary
            assert api('GET', f'{PAGES}?pageId={page_id}') == [detail]
        # Each list must retain its own bytes and unpaginated envelope during parallel encoding.
        large = {}
        for key, letter in ((draft_id, 'b'), (poisoned, 'c')):
            sql("UPDATE standalone_page SET content=? WHERE id=?", (letter * 33000 + '\0end', key))
            large[key] = api('GET', f'{PAGE}?id={key}')
            assert large[key]['content'] == letter * 33000 + '\0end'

        def read_one(key):
            code, _, data = request(port, 'GET', f'{PAGES}?pageId={key}', cookie=cookie)
            assert code == 200 and json.loads(data) == dict(result=True, data=[large[key]])

        with ThreadPoolExecutor(max_workers=8) as pool:
            list(pool.map(read_one, list(large) * 16))
        status, _, raw = request(port, 'GET', PAGES, cookie=cookie)
        assert status == 500 and json.loads(raw) == {'result': False, 'message': 'encode page failed'}
        sql("UPDATE standalone_page SET content='' WHERE id=?", (poisoned,))
        sql("UPDATE standalone_page SET content='draft' WHERE id=?", (draft_id,))
        assert api('GET', PAGES) == pages

        newer = api('POST', SAVE, {'title': 'Duplicate URI', 'status': 'enabled', 'uris': PRIMARY,
                                  'content': 'newest'})['id']
        check_page(PRIMARY, 'newest')
        check_page(ALIAS, RAW, 'text/plain; charset=utf-8')
        # Cover every standalone alias of the original, then edit it while hidden.
        hidden = dict(base, id=page_id, uris=PRIMARY + '\n' + ALIAS, content='hidden edit')
        api('POST', SAVE, dict(hidden, id=newer, content='both'))
        api('POST', SAVE, hidden)
        for path in (PRIMARY, ALIAS):
            check_page(path, 'both', 'text/plain; charset=utf-8')
        api('POST', DELETE, {'id': newer})
        check_page(ALIAS, 'hidden edit', 'text/plain; charset=utf-8')
        api('POST', SAVE, dict(base, id=page_id))
        detail = api('GET', f'{PAGE}?id={page_id}')
        assert api('GET', f'{PAGES}?pageId={newer}') == []
        check_page(PRIMARY, RAW, 'text/plain; charset=utf-8')

        # A second writer may change only bytes after NUL without touching updateTime.
        changed = RAW[:-1] + '\u754c'
        sql('UPDATE standalone_page SET content=? WHERE id=?', (changed, page_id))
        draft = {'id': draft_id, 'title': 'Draft', 'status': 'draft'}
        api('POST', SAVE, draft)
        check_page(ALIAS, changed, 'text/plain; charset=utf-8')
        sql('UPDATE standalone_page SET content=? WHERE id=?', (RAW, page_id))
        api('POST', SAVE, draft)

        # Keep an overlapping binding in the DB across restart. The admin
        # route must retain its own permission settings and still win.
        edited = {'id': page_id, 'title': 'Edited', 'status': 'enabled', 'uris': NEW + '\n' + PAGES,
                  'content': EDITED}
        permissions = sql('SELECT isBackend, needAuth FROM uris WHERE uri=?', (PAGES,))
        assert permissions == [(1, 1)]
        # A rejected write must not publish anything.
        sql("CREATE TRIGGER test_reject_delete BEFORE UPDATE ON standalone_page "
            "WHEN NEW.status='deleted' BEGIN SELECT RAISE(ABORT, 'fixture write error'); END")
        api('POST', DELETE, {'id': page_id}, ok=False)
        api('POST', SAVE, dict(edited, id=999999), ok=False)
        assert api('GET', f'{PAGE}?id={page_id}') == detail
        sql('DROP TRIGGER test_reject_delete')

        # The UPDATE can succeed, but a subsequent staged read cannot. Both
        # the committed row and all live bindings must keep their old values.
        sql('UPDATE standalone_page SET header=NULL WHERE id=?', (poisoned,))
        assert api('GET', f'{PAGE}?id={poisoned}')['header'] == ''
        api('POST', SAVE, edited, ok=False)
        api('POST', DELETE, {'id': page_id}, ok=False)
        assert api('GET', f'{PAGE}?id={page_id}') == detail
        assert request(port, 'GET', NEW)[0] == 404
        check_page(ALIAS, RAW, 'text/plain; charset=utf-8')
        check_page('/standalone-test/imported', '')
        sql("UPDATE standalone_page SET header='' WHERE id=?", (poisoned,))
        api('POST', SAVE, edited)
        detail = api('GET', f'{PAGE}?id={page_id}')
        assert (detail['useTemplate'], detail['cacheSeconds']) == (1, 120)
        assert detail['content'] == EDITED
        check_page(NEW, EDITED)
        assert request(port, 'GET', ALIAS)[0] == 404
        assert sql('SELECT isBackend, needAuth FROM uris WHERE uri=?', (PAGES,)) == permissions

    with start(site, port):
        assert request(port, 'GET', PAGES)[0] == 302
        check_page(NEW + '?preview=1', EDITED)
        status, headers, body = request(port, 'HEAD', NEW)
        assert status == 200 and not body and headers.get('Content-Length') == str(len(EDITED.encode()))
        assert request(port, 'GET', PRIMARY)[0] == 404  # draft and deleted only
        cookie = login()
        api('POST', DELETE, {'id': page_id})
        api('POST', DELETE, {'id': page_id}, ok=False)
        api('POST', SAVE, edited, ok=False)
        api('GET', f'{PAGE}?id={page_id}', ok=False)
        assert request(port, 'GET', NEW)[0] == 404

    with start(site, port):
        assert request(port, 'GET', NEW)[0] == 404
        check_page('/standalone-test/imported', '')


if __name__ == '__main__':
    port = spare_port()
    site = fixture(port)
    try:
        checks(site, port)
    finally:
        shutil.rmtree(site)
    print('PASS standalone CRUD, startup restore, exact aliases, route boundaries and rollback')
