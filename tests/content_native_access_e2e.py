"""Exercise the same stored access rules before and after a native upgrade."""

from contextlib import closing
import json
import sqlite3
from urllib.parse import urlencode

from mainline_recovery_e2e import server, spare_port
from smoke import CONTENT_COMPAT_PACK, PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.native_access'
    package = site / 'plugin' / xid
    database = site / 'data/db/plugin' / xid / 'plugin.db'
    admin = f'/admin/api/plugin/{xid}'
    public = f'/api/plugin/{xid}'
    rules = admin + '/access/rule'
    model = {
        'xid': xid, 'title': 'Access upgrade',
        'fields': [{'name': 'title', 'type': 'text'}, {'name': 'score', 'type': 'integer', 'filterable': True},
                   {'name': 'detailOnly', 'type': 'text', 'filterable': True}],
        'pages': {'publicListFields': ['score']},
        'capabilities': [{'key': 'content.category'}, {'key': 'content.audit-log'},
                         {'key': 'content.access', 'config': {'maxPasswordInputBytes': 32, 'maxListRows': 20}},
                         {'key': CONTENT_COMPAT_PACK}],
    }

    try:
        with server(site, port):
            _, headers, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
            cookie = headers['Set-Cookie'].split(';')[0]

            def call(method, path, body=None, *, who=cookie, success=True):
                status, headers, raw = request(port, method, path, body, who)
                response = json.loads(raw)
                assert status == 200 and response['result'] is success, (path, status, response)
                return response, headers

            def build(engine):
                call('POST', '/admin/content/save', model)
                call('POST', '/admin/content/generate', {'xid': xid})
                manifest = json.loads((package / 'plugin.json').read_bytes())
                assert manifest['runtime']['contentEngine'] == engine, manifest
                return manifest

            def create(title, cat, *, draft=False):
                return call('POST', admin + '/save', {'categoryId': cat, 'isDraft': draft,
                            'data': {'title': title, 'score': 9, 'detailOnly': 'unused'}})[0]['id']

            def save_rule(mode, *, target=None, category=None, **data):
                payload = {'accessMode': mode, 'status': 1, **data}
                payload.update({'contentId': target} if category is None else {'targetType': 'category', 'targetId': category})
                call('POST', rules + '/save', payload)

            def check(id_, who=None, **query):
                return call('GET', public + '/access/check?' + urlencode({'contentId': id_, **query}), who=who)[0]['data']

            def listing(extra='', who=None):
                return call('GET', public + '/list?sortBy=id&sortDir=asc' + extra, who=who)

            build('managed-compat')
            call('POST', '/admin/plugin/enable', {'name': xid})
            root = call('POST', admin + '/category/save', {'title': 'Subscribers', 'slug': 'subscribers', 'status': 1})[0]['id']
            child = call('POST', admin + '/category/save', {'title': 'Articles', 'slug': 'articles', 'parentId': root, 'status': 1})[0]['id']
            inherited = create('Inherited restriction', child)
            hidden = create('Hidden by direct rule', child)
            open1 = create('First visible article', child)
            password = create('Password protected', child)
            open2 = create('Second visible article', 0)
            group = create('Group-only article', 0)
            paid = create('Paid article', 0)
            draft = create('Unpublished draft', 0, draft=True)
            save_rule('level', category=root, requiredReadLevel=10)
            save_rule('private', target=hidden)
            save_rule('public', target=open1)
            save_rule('password', target=password, password='legacy test phrase')
            save_rule('paid', target=paid, price=880)
            assert check(password, accessPassword='legacy test phrase')['allowed']
            assert not check(inherited)['allowed']

            model['capabilities'].pop()
            manifest = build('native-core')
            assert 'generated/packs/content.access/native/access_password.c' in manifest['build']['sources']
            assert (package / 'generated/packs/content.access/native/access.h').is_file()
            call('POST', '/admin/plugin/reload', {'name': xid})
            status, _, page = request(port, 'GET', f'/admin/view/plugin/{xid}/pack/content_access', cookie=cookie)
            assert status == 200 and b'data-rules' in page and b'{{PLUGIN_' not in page
            assert request(port, 'GET', rules + '/list')[0] == 302
            assert request(port, 'GET', rules + '/delete', cookie=cookie)[0] == 405

            anonymous, headers = listing('&limit=1&f_score=9')
            assert anonymous['count'] == 3 and [row['id'] for row in anonymous['data']] == [open1]
            assert 'no-store' in headers.get('Cache-Control', '')
            assert listing('&limit=1&page=2')[0]['data'][0]['id'] == open2
            assert listing(f'&categoryId={child}&limit=1')[0]['count'] == 1
            cursor = listing('&limit=1&cursor=start')[0]
            assert cursor['hasMore'] and cursor['data'][0]['id'] == open1
            after = listing('&limit=1&count=1&cursor=' + cursor['nextCursor'])[0]
            assert after['count'] == 3 and after['data'][0]['id'] == open2
            category_page = listing(f'&categoryId={child}&cursor=start&count=1')[0]
            assert category_page['count'] == 1 and not category_page['hasMore']
            call('GET', public + f'/access/check?contentId={open1:031d}9&id={open1}', who=None, success=False)
            call('GET', public + f'/category/detail?id={child:031d}9', who=None, success=False)
            cat = call('GET', public + f'/category/detail?id={child}', who=None)[0]['data']
            assert cat['contentCount'] == 0 and cat['contentCountHiddenByAccess']
            cat_rows = call('GET', public + f'/category/contents?id={child}', who=None)[0]['data']
            assert [row['id'] for row in cat_rows] == [open1]
            detail, headers = call('GET', public + f'/detail?id={open1}', who=None)
            assert detail['data']['access']['ruleSource'] == 'content' and 'no-store' in headers.get('Cache-Control', '')
            denied, _ = call('GET', public + f'/detail?id={hidden}', who=None, success=False)
            assert denied['message'] == 'content access denied'
            assert call('GET', public + f'/detail?id={draft}', who=None, success=False)[0]['message'] == 'content item not found'
            assert request(port, 'GET', f'/plugin/{xid}/detail?id={hidden}')[0] == 403
            assert call('GET', admin + f'/get?id={hidden}')[0]['data']['access'] == {}
            assert request(port, 'GET', f'/plugin/{xid}?categoryId={child}')[2].count(b'First visible article') == 1
            assert request(port, 'GET', f'/plugin/{xid}?categoryId={child}')[2].count(b'Inherited restriction') == 0
            inherited_info = check(inherited, readLevel=100)
            assert not inherited_info['allowed'] and inherited_info['ruleSource'] == 'category' and inherited_info['inheritedCategoryId'] == root
            paid_info = check(paid)
            assert not paid_info['allowed'] and paid_info['payRequired'] and paid_info['price'] == 880 and not paid_info['orderValidated']
            password_query = urlencode({'accessPassword': 'legacy test phrase'})
            password_detail, _ = call('GET', public + f'/detail?id={password}&{password_query}', who=None)
            assert password_detail['data']['access']['allowed'] and 'password_hash' not in json.dumps(password_detail)
            assert listing('&' + password_query)[0]['count'] == 4
            assert not check(password, accessPassword='legacy test phrase' + 'x' * 50)['allowed']

            member = 'native_access_member'
            status, _, raw = request(port, 'POST', '/api/v1/register', {'username': member, 'password': PASSWORD})
            assert status == 201, raw
            with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
                db.execute('UPDATE member SET authLevel=12 WHERE username=?', (member,))
                group_id = db.execute('SELECT groupId FROM member WHERE username=?', (member,)).fetchone()[0]
            status, member_headers, raw = request(port, 'POST', '/api/v1/login', {'identifier': member, 'password': PASSWORD})
            assert status == 200, raw
            member_cookie = member_headers['Set-Cookie'].split(';')[0]
            save_rule('group', target=group, memberGroupIds=str(group_id))
            assert not check(group, memberGroupId=group_id)['allowed']
            assert check(group, who=member_cookie)['allowed']
            save_rule('group', target=group, memberGroupIds=str(group_id + 1))
            assert not check(group, who=member_cookie, memberGroupId=group_id + 1)['allowed']
            save_rule('group', target=group, memberGroupIds=str(group_id))
            assert check(inherited, who=member_cookie)['allowed']
            assert not check(hidden, who=member_cookie)['allowed']
            assert listing(f'&categoryId={child}', who=member_cookie)[0]['count'] == 2
            assert [row['id'] for row in call('GET', public + f'/category/contents?id={child}', who=member_cookie)[0]['data']] == [open1, inherited]

            old_rule = call('GET', rules + f'/list?targetType=content&targetId={password}')[0]['data'][0]
            save_rule('password', target=password, id=old_rule['id'])
            assert check(password, accessPassword='legacy test phrase')['allowed']
            save_rule('password', target=password, id=old_rule['id'], password='new test pass')
            assert check(password, accessPassword='new test pass')['allowed']
            assert not check(password, accessPassword='legacy test phrase')['allowed']
            with closing(sqlite3.connect(database)) as db, db:
                stored = db.execute('SELECT password_hash FROM content_access_rule WHERE id=?', (old_rule['id'],)).fetchone()[0]
                assert stored.startswith('xsha256i:') and 'new test pass' not in stored
                db.execute("CREATE TRIGGER reject_access_audit BEFORE INSERT ON content_audit_log WHEN new.action='access_rule.delete' "
                           "BEGIN SELECT raise(ABORT,'test rollback'); END")
            call('POST', rules + '/delete', {'id': old_rule['id']}, success=False)
            assert not check(password)['allowed']
            with closing(sqlite3.connect(database)) as db, db:
                db.execute('DROP TRIGGER reject_access_audit')
            call('POST', rules + '/delete', {'id': old_rule['id']})
            assert check(password, who=member_cookie)['ruleSource'] == 'category'
            stats = call('GET', rules + '/stats')[0]['data']
            assert stats['totalCount'] == 5 and stats['categoryRuleCount'] == 1 and stats['modeStats']

            standalone = {'xid': 'qa.access_only', 'title': 'Access only', 'fields': [{'name': 'title', 'type': 'text'}],
                          'capabilities': [{'key': 'content.access'}]}
            call('POST', '/admin/content/save', standalone)
            call('POST', '/admin/content/generate', {'xid': standalone['xid']})
            call('POST', '/admin/plugin/enable', {'name': standalone['xid']})
            call('GET', '/api/plugin/qa.access_only/list', who=None)
    except Exception:
        log = site / 'mainline-recovery.log'
        if log.exists():
            print(log.read_text(encoding='utf-8', errors='replace')[-6500:])
        raise

    print('native access upgrade, stored rules, publication queries, member claims and audit rollback passed')


if __name__ == '__main__':
    main()
