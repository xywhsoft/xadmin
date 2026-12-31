"""Compile and load the workflow pack and exercise migration and atomic publication."""

from contextlib import closing
import json
import sqlite3
import time
from urllib.parse import urlencode

from mainline_recovery_e2e import server, spare_port
from smoke import CONTENT_COMPAT_PACK, PASSWORD, ROOT, USER, client_hash, fixture, request


def native_time():
    return 62135596800000 + time.time_ns() // 1000000


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.native_workflow'
    folder = site / 'plugin' / xid
    dbfile = site / 'data/db/plugin' / xid / 'plugin.db'
    admin, public = f'/admin/api/plugin/{xid}', f'/api/plugin/{xid}'
    flow = admin + '/workflow'
    model = {
        'xid': xid, 'title': 'Workflow upgrade',
        'policies': {'statusFlow': 'draft-review-published'},
        'fields': [
            {'name': 'headline', 'type': 'text', 'required': True, 'semantic': {'role': 'title'}},
            {'name': 'status', 'type': 'number', 'storage': {'type': 'integer'}},
            {'name': 'content', 'type': 'textarea'},
            {'name': 'slug', 'type': 'text'},
            {'name': 'launchAt', 'type': 'number', 'storage': {'type': 'integer', 'key': 'launch_at'},
             'semantic': {'role': 'publishedAt'}},
        ],
        'capabilities': [
            {'key': 'content.category'}, {'key': 'content.search'}, {'key': 'content.sitemap'},
            {'key': 'content.slug'}, {'key': 'content.audit-log'}, {'key': 'content.revision'},
            {'key': 'content.sensitive', 'config': {'strategy': 'block', 'fields': ['headline']}},
            {'key': 'content.workflow', 'config': {'requiredApprovals': 2, 'requireDistinctApprovers': True,
                 'maxListRows': 20, 'defaultScheduledLimit': 2, 'maxReasonLength': 32, 'maxRequestBytes': 512,
                 'schedulePollSeconds': 0}},
            {'key': CONTENT_COMPAT_PACK},
        ],
    }

    def select(sql, args=()):
        with closing(sqlite3.connect(dbfile)) as db:
            return db.execute(sql, args).fetchall()

    def change(sql, args=()):
        with closing(sqlite3.connect(dbfile)) as db, db:
            db.execute(sql, args)

    with server(site, port):
        def login(user):
            _, headers, raw = request(port, 'POST', '/admin/login', {'username': user, 'password': client_hash(user, PASSWORD)})
            assert json.loads(raw)['result']
            return headers['Set-Cookie'].split(';')[0]

        cookie = login(USER)

        def api(method, path, data=None, *, ok=True, who=cookie):
            status, _, raw = request(port, method, path, data, who)
            assert status == 200, (status, path, raw[:800])
            result = json.loads(raw)
            assert result['result'] is ok, (path, result)
            return result

        def action(item, name, **fields):
            who = fields.pop('who', cookie)
            ok = fields.pop('ok', True)
            return api('POST', flow + '/action', {'id': item, 'action': name, **fields}, who=who, ok=ok)

        def generate(engine):
            api('POST', '/admin/content/save', model)
            api('POST', '/admin/content/generate', {'xid': xid})
            manifest = json.loads((folder / 'plugin.json').read_bytes())
            assert manifest['runtime']['contentEngine'] == engine
            return manifest

        def save(title, *, category=0):
            return api('POST', admin + '/save', {'categoryId': category, 'isDraft': True, 'data': {
                'headline': title, 'status': 0, 'content': title + ' workflow search phrase',
                'slug': title.lower().replace(' ', '-'),
            }})['id']

        def state(item):
            return select('SELECT status,is_draft FROM content_item WHERE id=?', (item,))[0]

        def history(item):
            return select('SELECT * FROM content_workflow_log WHERE content_id=? ORDER BY id', (item,))

        def notifications(item):
            return select('SELECT * FROM content_workflow_notification WHERE content_id=? ORDER BY id', (item,))

        def cards(item, *, who=cookie, **filters):
            return api('GET', flow + '/log/list?' + urlencode({'contentId': item, **filters}), who=who)['data']

        def search(title):
            return api('GET', public + '/search/query?' + urlencode({'q': title}), who=None)['data']

        def reject_bad_limits():
            for bad in ('1', 1.5, True, None, -1):
                api('POST', flow + '/scheduled-publish', {'limit': bad}, ok=False)
            api('POST', flow + '/scheduled-publish', b'{', ok=False)

        def reject_bad_actions(item):
            for bad in ({'action': 'submit\0extra'}, {'reason': 'prefix\0extra'}, {'reason': False},
                        {'assigneeId': '1', 'reviewerId': 9}, {'assigneeId': -1}, {'reviewerId': -1}):
                api('POST', flow + '/action', {'id': item, 'action': 'submit', **bad}, ok=False)
            assert state(item) == (0, 1) and not history(item) and not notifications(item)

        def expect_rollback(trigger, path, body):
            def snapshot():
                return [select('SELECT * FROM content_' + table + ' ORDER BY 1') for table in
                        ('item', 'workflow_log', 'workflow_notification', 'audit_log', 'search_index', 'sitemap_entry')] + [
                            select('SELECT * FROM static_' + table + ' ORDER BY 1') for table in ('task', 'artifact')]

            before = snapshot()
            change('CREATE TRIGGER stop_flow BEFORE ' + trigger)
            try:
                api('POST', flow + path, body, ok=False)
                assert snapshot() == before
            finally:
                change('DROP TRIGGER stop_flow')

        generate('managed-compat')
        api('POST', '/admin/plugin/enable', {'name': xid})
        legacy_item = save('Legacy item')
        reject_bad_actions(legacy_item)
        for table in ('workflow_log', 'workflow_notification'):
            expect_rollback(f"INSERT ON content_{table} BEGIN SELECT RAISE(IGNORE); END",
                            '/action', {'id': legacy_item, 'action': 'submit'})
        expect_rollback("UPDATE OF payload_json ON content_item BEGIN SELECT RAISE(ABORT,'schedule'); END",
                        '/action', {'id': legacy_item, 'action': 'schedule', 'publishAt': native_time() + 60000})
        action(legacy_item, 'submit', reason='legacy history', assigneeId=9)
        old_log, old_notifications = history(legacy_item), notifications(legacy_item)
        assert old_log and old_notifications and state(legacy_item) == (1, 0)
        pair = [save('Batch one'), save('Batch two')]
        change("UPDATE content_item SET payload_json=json_set(payload_json,'$.launchAt',?),update_time=id "
               "WHERE id IN (?,?)", (native_time() - 1000, *pair))
        for trigger in (f"INSERT ON content_search_index WHEN new.content_id={pair[1]} "
                        "BEGIN SELECT RAISE(ROLLBACK,'search'); END",
                        "INSERT ON content_audit_log WHEN new.action='workflow.scheduled-run' "
                        "BEGIN SELECT RAISE(ABORT,'audit'); END"):
            expect_rollback(trigger, '/scheduled-publish', {'limit': 2})
        assert api('POST', flow + '/scheduled-publish', {'limit': 2})['published'] == 2
        assert all(state(i) == (2, 0) and len(history(i)) == len(notifications(i)) == 1 for i in pair)
        assert select('SELECT target_id FROM static_artifact WHERE target_id IN (?,?) ORDER BY target_id', pair) == [(i,) for i in pair]
        old_due = save('Legacy schedule')
        original = select('SELECT payload_json FROM content_item WHERE id=?', (old_due,))[0][0]
        change("UPDATE content_item SET payload_json='{' WHERE id=?", (old_due,))
        action(old_due, 'schedule', publishAt=native_time() + 3600000, ok=False)
        assert select('SELECT payload_json FROM content_item WHERE id=?', (old_due,)) == [('{',)]
        assert api('GET', flow + '/stats')['data']['scheduledDue']['blockedTimestampCount'] == 1
        assert api('POST', flow + '/scheduled-publish', {})['blockedTimestampCount'] == 1
        change('UPDATE content_item SET payload_json=? WHERE id=?', (original, old_due))
        def check_time(row, name):
            seconds = (row[name] - 62135596800000) // 1000
            assert row[name + 'Text'] == time.strftime('%Y-%m-%d %H:%M:%S', time.localtime(seconds))

        check_time(action(old_due, 'schedule', publishAt=native_time() + 3600000), 'publishAt')
        check_time(cards(old_due)[0], 'createTime')
        check_time(api('GET', flow + '/notification/list')['data'][0], 'createTime')
        stats = api('GET', flow + '/stats')['data']
        check_time(stats, 'lastLogTime')
        check_time(stats, 'lastNotificationTime')
        check_time(stats['actionStats'][0], 'lastTime')
        check_time(api('GET', admin + '/audit-log/list')['data'][0], 'createTime')
        old_date = json.loads(select('SELECT payload_json FROM content_item WHERE id=?', (old_due,))[0][0])['launchAt']
        legacy_seconds = 62167219200 + int(time.time()) + 7200
        blocked = save('Legacy timestamp must stay private')
        invalid = save('Malformed timestamp must stay private')
        for item_id, timestamp in ((blocked, legacy_seconds), (invalid, str(native_time()) + 'bad')):
            change("UPDATE content_item SET payload_json=json_set(payload_json,'$.launchAt',?) WHERE id=?", (timestamp, item_id))
        compat_due = api('GET', flow + '/stats')['data']['scheduledDue']
        assert compat_due['dueCount'] == 0 and compat_due['blockedTimestampCount'] == 2
        reject_bad_limits()
        compat_run = api('POST', flow + '/scheduled-publish', {'limit': 2**32 + 1})
        assert compat_run['limit'] == 1000
        assert compat_run['published'] == 0 and compat_run['blockedTimestampCount'] == 2
        assert state(blocked) == state(invalid) == (0, 1)

        model['capabilities'].pop()
        manifest = generate('native-core')
        rel = 'generated/packs/content.workflow/native/'
        for name in ('workflow.h', 'workflow_internal.h', 'workflow_store.c', 'workflow_actions.c',
                     'workflow_admin.c', 'schedule.sql', 'notification_stats.sql', 'workbench.html.tpl'):
            assert (folder / (rel + name)).read_bytes() == (ROOT / 'content/capability-pack/content.workflow/native' / name).read_bytes()
            if name.endswith('.c'):
                assert rel + name in manifest['build']['sources']
        entry = (folder / 'generated/main.c').read_text(encoding='utf-8')
        assert '#include "packs/content.workflow/native/workflow.h"' in entry and 'INSERT INTO content_workflow_log' not in entry
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert history(legacy_item) == old_log and notifications(legacy_item) == old_notifications
        assert select('SELECT f_launch_at FROM content_item WHERE id=?', (old_due,)) == [(old_date,)]
        assert select("SELECT name FROM sqlite_master WHERE name='idx_content_due_f_launch_at'")
        assert select("SELECT name FROM sqlite_master WHERE name='idx_workflow_notification_stats'")
        native_due = api('GET', flow + '/stats')['data']['scheduledDue']
        assert native_due['dueCount'] == 0 and native_due['blockedTimestampCount'] == 2
        assert select('SELECT f_launch_at FROM content_item WHERE id=?', (blocked,)) == [(legacy_seconds,)]
        assert not search('Legacy timestamp must stay private')
        assert action(blocked, 'schedule', publishAt=10**17, ok=False)['message'].endswith('UTC milliseconds')
        action(blocked, 'schedule', publishAt=native_time() + 3600000)
        assert api('GET', flow + '/stats')['data']['scheduledDue']['blockedTimestampCount'] == 1

        with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
            grant_ids = [row[0] for row in db.execute('SELECT id FROM auth WHERE name IN (?,?) AND isDelete=0',
                (xid + '.workflow.view', xid + '.workflow.review'))]
            assert len(grant_ids) == 2
            db.execute("UPDATE role SET authList=? WHERE name='smoke-denied'", (json.dumps([1] + grant_ids),))
        reviewer = login(USER + '_denied')
        assert cards(legacy_item, who=reviewer)[0]['reason'] == 'legacy history'
        for path in ('/log/list?', '/notification/list?'):
            for name in ('a' * 48, 'b' * 46 + '中'):
                filtered = api('GET', flow + path + urlencode({'action': name}))
                assert filtered['actionFilter'] == name and filtered['data'] == []
        assert request(port, 'GET', flow + '/stats')[0] == 302
        assert request(port, 'GET', public + '/workflow/log/list')[0] == 404
        assert request(port, 'POST', flow + '/action', {'id': legacy_item, 'action': 'publish'}, reviewer)[0] == 403
        assert request(port, 'POST', flow + '/scheduled-publish', {}, reviewer)[0] == 403
        view = f'/admin/view/plugin/{xid}/pack/content_workflow'
        assert b'data-workflow-workbench' in request(port, 'GET', view, cookie=reviewer)[2]
        assets = f'/plugin-static/{xid}/content-packs/content.workflow/native/workbench.js'
        assert b'scheduled-publish' in request(port, 'GET', assets)[2]
        editor = f'/admin/view/plugin/{xid}/editor?id={legacy_item}'
        assert b'/workflow/action' in request(port, 'GET', editor, cookie=cookie)[2]

        category = api('POST', admin + '/category/save', {'title': 'Workflow category', 'slug': 'workflow-category', 'status': 1})['id']
        item = save('Amber quasar', category=category)
        reject_bad_actions(item)
        assert action(item, 'approve', ok=False)['message']
        assert action(item, 'submit', reason='x' * 33, ok=False)['message']
        assert action(item, 'submit', ignored='x' * 600, ok=False)['message']
        assert action(item, 'submit', reason='awaiting second review', reviewerId=42)['assigneeId'] == 42
        todo = api('GET', flow + '/todo/list?assigneeId=42&status=1', who=reviewer)['data']
        assert [row['id'] for row in todo] == [item]
        first = action(item, 'approve')
        assert first['approvalCount'] == 1 and first['approvalPending'] and not search('Amber')
        assert 'already approved' in action(item, 'approve', ok=False)['message']
        assert len(cards(item, action='approve')) == 1

        def records():
            return (select('SELECT * FROM content_item WHERE id=?', (item,)), history(item), notifications(item),
                    select('SELECT count(*) FROM content_audit_log'), select('SELECT count(*) FROM content_revision'))
        snapshot = records()
        change("CREATE TRIGGER reject_workflow_notice BEFORE INSERT ON content_workflow_notification "
               "WHEN new.action='approve' BEGIN SELECT RAISE(ABORT,'notice failed'); END")
        action(item, 'approve', who=reviewer, ok=False)
        assert records() == snapshot and not search('Amber')
        change('DROP TRIGGER reject_workflow_notice')
        second = action(item, 'approve', who=reviewer)
        assert second['approvalCount'] == 2 and not second['approvalPending'] and second['operatorId'] != first['operatorId']
        assert state(item) == (2, 0) and [row['id'] for row in search('Amber')] == [item]
        assert select('SELECT category_id FROM content_category_bind WHERE content_id=? AND delete_time=0', (item,)) == [(category,)]
        assert api('GET', public + f'/detail?id={item}', who=None)['data']['data']['content'].startswith('Amber')
        assert select("SELECT action FROM content_audit_log WHERE target_id=? AND action='workflow.approve'", (item,)) == [
            ('workflow.approve',), ('workflow.approve',)]
        assert action(item, 'offline')['status'] == 0 and not search('Amber')
        action(item, 'submit')
        assert action(item, 'approve')['approvalCount'] == 1
        assert action(item, 'reject', who=reviewer, reason='changes needed')['isDraft']
        assert action(item, 'schedule', publishAt=native_time() - 1, ok=False)['message']

        restricted = save('Blocked release')
        rule = api('POST', admin + '/sensitive/word/save', {'word': 'Blocked', 'scope': 'all', 'status': 1})['id']
        assert 'sensitive word hit' in action(restricted, 'submit', ok=False)['message']
        assert state(restricted) == (0, 1) and not history(restricted)
        api('POST', admin + '/sensitive/word/delete', {'id': rule})
        assert action(restricted, 'submit')['status'] == 1

        work = save('Pending release')
        future = native_time() + 3600000
        assert action(work, 'schedule', publishAt=future)['publishAt'] == future
        assert select('SELECT f_launch_at FROM content_item WHERE id=?', (work,)) == [(future,)]
        assert api('POST', flow + '/scheduled-publish', {})['published'] == 0
        change('UPDATE content_item SET f_launch_at=? WHERE id IN (?,?)', (native_time() - 10000, work, old_due))
        change('UPDATE content_workflow_notification SET read_status=1 WHERE content_id=?', (item,))
        stats = api('GET', flow + '/stats', who=reviewer)['data']
        assert stats['scheduledDue']['dueCount'] == 2 and stats['workflowPlan']['transitions']
        assert (stats['logCount'], stats['lastLogTime']) == select(
            'SELECT count(*),max(create_time) FROM content_workflow_log')[0]
        assert (stats['notificationCount'], stats['unreadNotificationCount'], stats['lastNotificationTime']) == select(
            'SELECT count(*),sum(read_status=0),max(create_time) FROM content_workflow_notification')[0]
        change("CREATE TRIGGER stop_workflow_task BEFORE INSERT ON content_background_task "
               "WHEN new.task_type='workflow.scheduledPublish' BEGIN SELECT RAISE(ABORT,'task failed'); END")
        api('POST', flow + '/scheduled-publish', {}, ok=False)
        assert state(work) == state(old_due) == (0, 1) and not cards(work, action='scheduled-publish')
        change('DROP TRIGGER stop_workflow_task')
        reject_bad_limits()
        assert state(work) == state(old_due) == (0, 1)
        run = api('POST', flow + '/scheduled-publish', {'limit': 1})
        assert run['published'] == run['limit'] == 1
        assert api('POST', flow + '/scheduled-publish', {'limit': 0})['published'] == 1
        assert state(work) == state(old_due) == (2, 0)
        assert state(blocked) == state(invalid) == (0, 1)
        assert cards(work, action='scheduled-publish')[0]['operatorId'] == 0
        assert [row['id'] for row in search('Pending')] == [work]
        notice = api('GET', flow + f'/notification/list?contentId={work}&readStatus=0&action=schedule&limit=500')
        assert notice['count'] == 1 and notice['limit'] == 20 and notice['data'][0]['readStatus'] == 0
        for kind in ('log', 'notification'):
            path = flow + f'/{kind}/list?action=scheduled-publish'
            recent = api('GET', path)['data']
            assert {row['contentId'] for row in recent} == {work, old_due, *pair}
            assert api('GET', path + f'&contentId={work}')['data'] == [row for row in recent if row['contentId'] == work]
        assert select("SELECT count(*) FROM content_background_task WHERE task_type='workflow.scheduledPublish' AND status=2") == [(3,)]

        preserved = history(item)
        model['capabilities'].append({'key': CONTENT_COMPAT_PACK})
        generate('managed-compat')
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert history(item) == preserved and state(work) == (2, 0)
        model['capabilities'].pop()
        generate('native-core')
        api('POST', '/admin/plugin/reload', {'name': xid})
        assert history(item) == preserved and state(work) == (2, 0)
        assert [row['id'] for row in search('Pending')] == [work]

        with closing(sqlite3.connect(site / 'data/db/main.db')) as db:
            ids = [db.execute('SELECT id FROM user WHERE user=?', (name,)).fetchone()[0]
                   for name in (USER, USER + '_denied')]
        config = model['capabilities'][-1]['config']
        config['reviewStages'] = f'{ids[0]},{ids[0]}'
        assert 'reviewStages' in api('POST', '/admin/content/save', model, ok=False)['message']
        config['reviewStages'] = '99999999'
        assert 'reviewStages' in api('POST', '/admin/content/save', model, ok=False)['message']
        config['reviewStages'] = f'{ids[0]}, {ids[1]}'
        generate('native-core')
        api('POST', '/admin/plugin/reload', {'name': xid})
        plan = api('GET', flow + '/stats')['data']['workflowPlan']
        assert plan['reviewStages'] == ids
        assert not any(t['action'] in ('publish', 'schedule') for t in plan['transitions'])
        ordered = save('Ordered approval')
        assert action(ordered, 'submit', reviewerId=9)['assigneeId'] == ids[0]
        action(ordered, 'publish', ok=False)
        action(ordered, 'schedule', publishAt=native_time() + 60000, ok=False)
        action(ordered, 'approve', who=reviewer, ok=False)
        action(ordered, 'reject', who=reviewer, ok=False)
        first = action(ordered, 'approve')
        assert first['assigneeId'] == ids[1] and first['approvalPending']
        action(ordered, 'approve', ok=False)
        api('POST', admin + '/save', {'id': ordered, 'data': {'headline': 'Changed', 'status': 2}}, ok=False)
        assert state(ordered) == (1, 0)
        assert action(ordered, 'remind')['assigneeId'] == ids[1]
        action(ordered, 'transfer', assigneeId=ids[0], reason='duplicate', ok=False)
        action(ordered, 'transfer', assigneeId=999999, reason='missing', ok=False)
        with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
            substitute = db.execute("INSERT INTO user(user,salt,pwd,role,authLevel,createTime,updateTime,isDelete) "
                "SELECT user||'_sub',salt,pwd,role,authLevel,createTime,updateTime,0 FROM user WHERE id=?", (ids[1],)).lastrowid
        moved = action(ordered, 'transfer', assigneeId=substitute, reason='leave')
        assert moved['approvalCount'] == 1 and moved['approvalPending'] and state(ordered) == (1, 0)
        action(ordered, 'approve', who=reviewer, ok=False)
        assert action(ordered, 'transfer', assigneeId=ids[1], reason='back')['assigneeId'] == ids[1]
        assert action(ordered, 'approve', who=reviewer)['status'] == 2
        assert state(ordered) == (2, 0)

        auto_xid = 'qa.workflow_queue'
        auto_db = site / 'data/db/plugin' / auto_xid / 'plugin.db'
        auto_admin = f'/admin/api/plugin/{auto_xid}'
        auto_model = {'xid': auto_xid, 'title': 'Workflow queue', 'fields': [{'name': 'title', 'type': 'text'}],
                      'capabilities': [{'key': 'content.workflow', 'config': {'schedulePollSeconds': 1}}]}
        api('POST', '/admin/content/save', auto_model)
        api('POST', '/admin/content/generate', {'xid': auto_xid})
        api('POST', '/admin/plugin/enable', {'name': auto_xid})
        auto_item = api('POST', auto_admin + '/save', {'isDraft': True, 'data': {'title': 'Automatic'}})['id']
        api('POST', auto_admin + '/workflow/action', {'id': auto_item, 'action': 'schedule', 'publishAt': native_time() + 60000})
        paused = api('POST', auto_admin + '/save', {'isDraft': True, 'data': {'title': 'Archived automatic'}})['id']
        api('POST', auto_admin + '/workflow/action', {'id': paused, 'action': 'schedule', 'publishAt': native_time() + 60000})
        api('POST', '/admin/plugin/disable', {'name': auto_xid})

        def queued():
            with closing(sqlite3.connect(auto_db)) as db:
                return db.execute('SELECT status,is_draft FROM content_item WHERE id=?', (auto_item,)).fetchone()

        with closing(sqlite3.connect(auto_db)) as db, db:
            db.execute('UPDATE content_workflow_schedule SET publish_at=? WHERE content_id=?', (native_time() - 3000, auto_item))
            db.execute('UPDATE content_workflow_schedule SET publish_at=? WHERE content_id=?', (legacy_seconds, paused))
        time.sleep(2.1)
        assert queued() == (0, 1)
        api('POST', '/admin/plugin/enable', {'name': auto_xid})
        deadline = time.monotonic() + 8
        while queued() != (1, 0) and time.monotonic() < deadline:
            time.sleep(.08)
        assert queued() == (1, 0)
        with closing(sqlite3.connect(auto_db)) as db:
            assert db.execute('SELECT content_id,publish_at FROM content_workflow_schedule').fetchall() == [(paused, legacy_seconds)]
            assert db.execute('SELECT is_draft FROM content_item WHERE id=?', (paused,)).fetchone() == (1,)
            assert db.execute("SELECT count(*) FROM content_workflow_log WHERE action='scheduled-publish'").fetchone() == (1,)
            assert db.execute("SELECT count(*) FROM content_background_task WHERE task_type='workflow.scheduledPublish'").fetchone() == (1,)

    print('native workflow migration, grants, multi-approval, scheduling, derived state and rollback passed')


if __name__ == '__main__':
    main()
