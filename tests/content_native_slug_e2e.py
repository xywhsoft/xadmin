"""Exercise the native fixed-link package in a disposable generated site."""

from contextlib import closing
import json
import sqlite3

from mainline_recovery_e2e import server, spare_port
from smoke import CONTENT_COMPAT_PACK, PASSWORD, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port, legacy_static_pack=True)
    xid = 'qa.native_slug'
    folder = site / 'plugin' / xid
    db_path = site / 'data/db/plugin' / xid / 'plugin.db'
    admin, public = f'/admin/api/plugin/{xid}', f'/api/plugin/{xid}'
    rules = admin + '/route-rule'
    workbench = f'/admin/view/plugin/{xid}/pack/content_slug'
    prefix = f'/read/{xid}'
    model = {'xid': xid, 'title': 'Fixed links',
             'fields': [{'name': 'title', 'type': 'text'},
                        {'name': 'permalink', 'type': 'text', 'semantic': {'role': 'slug'},
                         'storage': {'key': 'path_key', 'type': 'text'}}],
             'capabilities': [{'key': 'content.slug', 'config': {'slugRoutePrefix': '/read/{pluginXid}',
                                                               'maxRepairRows': 5, 'maxHistoryRows': 10}},
                              {'key': 'content.seo'}, {'key': 'content.access'}, {'key': 'content.audit-log'},
                              {'key': CONTENT_COMPAT_PACK}]}

    def keys():
        with closing(sqlite3.connect(db_path)) as db:
            return db.execute('SELECT id,f_path_key FROM content_item ORDER BY id').fetchall()

    try:
        with server(site, port):
            def login(user):
                _, headers, raw = request(port, 'POST', '/admin/login',
                    {'username': user, 'password': client_hash(user, PASSWORD)})
                assert json.loads(raw)['result'], raw
                return headers['Set-Cookie'].split(';')[0]

            cookie = login(USER)

            def api(method, path, body=None, *, who=cookie, ok=True):
                status, _, raw = request(port, method, path, body, who)
                data = json.loads(raw)
                assert status == 200 and data['result'] is ok, (path, status, data)
                return data

            def build(engine):
                api('POST', '/admin/content/save', model)
                api('POST', '/admin/content/generate', {'xid': xid})
                manifest = json.loads((folder / 'plugin.json').read_bytes())
                assert manifest['runtime']['contentEngine'] == engine
                return manifest

            def article(title, slug, *, id=0, draft=False, ok=True):
                return api('POST', admin + '/save', {'id': id, 'isDraft': draft,
                    'data': {'title': title, 'permalink': slug}}, ok=ok)

            def resolve(key, *, ok=True):
                result = api('GET', public + '/slug/resolve?slug=' + key, who=None, ok=ok)
                return result.get('data')

            build('managed-compat')
            api('POST', '/admin/plugin/enable', {'name': xid})
            original = article('Original content', 'origin')['id']
            article('Original content', 'stable', id=original)
            private = article('Private content', 'private')['id']
            draft = article('Draft content', 'draft', draft=True)['id']
            api('POST', admin + '/access/rule/save', {'contentId': private, 'accessMode': 'private', 'status': 1})
            with closing(sqlite3.connect(db_path)) as db, db:
                # Older saves can omit history when a custom field provides the slug role.
                db.execute("INSERT INTO content_slug_history(content_id,old_slug,new_slug) "
                           "SELECT ?,'origin','stable' WHERE NOT EXISTS(SELECT 1 FROM content_slug_history WHERE content_id=?)",
                           (original, original))
                physical = db.execute("INSERT INTO content_item(title,status,slug_value,create_time) "
                                      "VALUES('Physical only',1,'physical',1) RETURNING id").fetchone()[0]
                payload = db.execute("INSERT INTO content_item(title,status,payload_json,create_time) "
                                     "VALUES('Payload only',1,?,1) RETURNING id",
                                     (json.dumps({'permalink': 'payload-only'}),)).fetchone()[0]
                row = db.execute("INSERT INTO content_item(title,status,create_time) VALUES('Missing key',1,1) RETURNING id")
                missing = row.fetchone()[0]
                row.close()
                archived_rule = db.execute("INSERT INTO content_route_rule(pack_id,rule_type,rule_key,source_pack,match_pattern,managed_flag,priority) "
                                           "VALUES('content.slug','slug','archive','content.slug','^/archive/([^/]+)$',1,12)").lastrowid
                for key, pattern in [('invalid-regex', '^/bad/[a-z]+$'), ('legacy-collision', prefix + '/{slug}')]:
                    db.execute("INSERT INTO content_route_rule(pack_id,rule_type,rule_key,source_pack,match_pattern,managed_flag,priority) "
                               "VALUES('content.slug','slug',?,'content.slug',?,1,14)", (key, pattern))
            legacy_history = api('GET', admin + f'/slug/history?contentId={original}')['data']
            assert [(row['oldSlug'], row['newSlug']) for row in legacy_history] == [('origin', 'stable')], legacy_history
            with closing(sqlite3.connect(site / 'data/db/main.db')) as db, db:
                view_id = db.execute('SELECT id FROM auth WHERE plugin_xid=? AND name=? AND isDelete=0',
                    (xid, xid + '.slug.view')).fetchone()[0]
                db.execute("UPDATE role SET authList=? WHERE name='smoke-denied'", (json.dumps([1, view_id]),))
            observer = login(USER + '_denied')
            assert request(port, 'GET', workbench, cookie=observer)[0] == 200

            model['capabilities'].pop()
            manifest = build('native-core')
            path = 'generated/packs/content.slug/native'
            assert {f'{path}/{name}' for name in ('slug_store.c', 'slug_routes.c', 'slug_repair.c')} <= set(manifest['build']['sources'])
            assert (folder / path / 'slug.h').is_file()
            assert {'generated/route_rules.c', 'generated/route_rules_admin.c'} <= set(manifest['build']['sources'])
            api('POST', '/admin/plugin/reload', {'name': xid})
            status, _, body = request(port, 'GET', workbench, cookie=observer)
            assert status == 200 and b'data-route-rule-panel' in body
            status, _, body = request(port, 'GET', f'/plugin-static/{xid}/content-packs/route-rules.js')
            assert status == 200 and b'data-route-rule-panel' in body
            assert request(port, 'GET', admin + '/slug/history')[0] == 302
            assert api('GET', admin + f'/slug/history?limit=100&contentId={original}', who=observer)['limit'] == 10
            history = api('GET', admin + '/slug/history?oldSlug=orig&newSlug=tab&status=1')['data']
            assert history[0]['id'] == legacy_history[0]['id']
            assert resolve('stable') == {'id': original, 'title': 'Original content', 'slug': 'stable', 'url': prefix + '/stable'}
            assert api('GET', '/archive/stable', who=None)['data']['id'] == original
            api('GET', '/archive/private', who=None, ok=False)
            assert request(port, 'GET', rules + '/list')[0] == 302
            plan = api('GET', rules + '/plan', who=observer)['data']
            assert plan['runtimeRouteCount'] == 1 and plan['packsMounted'] == {'slug': True, 'redirect': False, 'static': False}
            assert plan['slug']['dynamicPattern'] == prefix + '/{slug}'
            diagnostics = api('GET', rules + '/validate', who=observer)['data']
            assert diagnostics['runtimeValid']
            assert {warning['ruleKey'] for warning in diagnostics['warnings']} == {'invalid-regex', 'legacy-collision'}
            invalid = api('GET', rules + '/list?sourcePack=content.slug&warningOnly=1&keyword=legacy-collision')['data']
            assert len(invalid) == 1 and invalid[0]['status'] == 1 and invalid[0]['compileStatus'] == 0
            snapshot = api('GET', rules + '/list?ruleType=dynamic-prefix')['data'][0]
            assert not snapshot['managedFlag']
            stats = api('GET', rules + '/stats')['data']
            assert stats['totalCount'] == 4 and stats['warningCount'] == 2 and stats['packStats'][0]['packId'] == 'content.slug'

            edit = {'ruleType': 'slug', 'sourcePack': 'content.slug', 'ruleKey': 'stories', 'matchPattern': '/stories/{slug}',
                    'targetPath': '/published', 'priority': 30, 'status': 1}
            api('POST', rules + '/save', dict(edit, id=snapshot['id']), ok=False)
            saved = api('POST', rules + '/save', edit)
            rule_id = saved['id']
            assert saved['runtimeRefreshed'] and saved['runtimeRouteCount'] == 2
            assert api('POST', rules + '/save', edit)['id'] == rule_id
            assert api('GET', '/stories/stable', who=None)['data']['id'] == original
            api('GET', '/stories/private', who=None, ok=False)
            with closing(sqlite3.connect(db_path)) as db, db:
                assert db.execute("SELECT count(*) FROM content_audit_log WHERE target_type='content_route_rule' AND target_id=?",
                                  (rule_id,)).fetchone() == (2,)
                db.execute("CREATE TRIGGER reject_rule_audit BEFORE INSERT ON content_audit_log "
                           "WHEN new.action='route-rule.update' BEGIN SELECT raise(ABORT,'audit failed'); END")
            api('POST', rules + '/save', dict(edit, id=rule_id, matchPattern='/aborted-stories/{slug}'), ok=False)
            assert api('GET', '/stories/stable', who=None)['data']['id'] == original
            assert request(port, 'GET', '/aborted-stories/stable')[0] == 404
            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute('DROP TRIGGER reject_rule_audit')
            refused = api('POST', rules + '/save', dict(edit, id=rule_id, matchPattern=prefix + '/{slug}'), ok=False)
            assert refused['compileStatus'] == 0 and not refused['runtimeRefreshed']
            assert api('GET', '/stories/stable', who=None)['data']['id'] == original
            unsupported = api('POST', rules + '/save', dict(edit, matchPattern='^/stories/[0-9]+$'), ok=False)
            assert unsupported['compileStatus'] == 0 and unsupported['compileMessage']
            other_rule = api('POST', rules + '/save',
                             dict(edit, ruleKey='overlap', matchPattern='/stories/{other}', priority=31))['id']
            api('POST', rules + '/sort', {'items': [{'id': rule_id, 'priority': 31}]}, ok=False)
            assert api('GET', rules + '/list?keyword=stories')['data'][0]['priority'] == 30
            sorted_ = api('POST', rules + '/sort', {'items': [{'id': rule_id, 'priority': 29}, {'id': other_rule, 'priority': 28}]})
            assert sorted_['updatedCount'] == 2 and sorted_['runtimeRouteCount'] == 3
            api('POST', rules + '/status', {'id': other_rule, 'status': 0})
            api('POST', rules + '/status', {'id': rule_id, 'status': 0})
            assert request(port, 'GET', '/stories/stable')[0] == 404
            refreshed = api('POST', rules + '/refresh', {})
            assert refreshed['beforeCount'] == refreshed['afterCount'] == 6 and refreshed['syncedRouteRules'] == 1
            assert refreshed['runtimeRefreshed'] and refreshed['runtimeRouteCount'] == 1
            assert api('GET', '/archive/stable', who=None)['data']['id'] == original
            assert resolve('physical')['id'] == physical and resolve('payload-only')['id'] == payload
            assert resolve('private', ok=False) is None and resolve('draft', ok=False) is None
            assert request(port, 'GET', prefix + '/private')[0] == 404
            assert request(port, 'GET', prefix + f'/stable?id={private}&slug=private')[0] == 200
            html = request(port, 'GET', prefix + '/stable')[2]
            assert b'<h1>Original content</h1>' in html
            assert b'<h1>Original content</h1>' in request(port, 'GET', f'/plugin/{xid}?slug=stable')[2]
            keyed = api('GET', public + '/detail?slug=stable', who=None)['data']
            assert keyed['slug'] == 'stable' and keyed['data']['permalink'] == 'stable'
            assert api('GET', public + '/seo/meta?slug=stable', who=None)['data'] == keyed['seoMeta']
            api('GET', public + '/seo/meta?slug=private', who=None, ok=False)
            assert api('GET', admin + '/get?slug=draft')['data']['id'] == draft

            duplicate = api('GET', admin + '/slug/check?slug=stable')['data']
            assert not duplicate['available'] and duplicate['conflictId'] == original
            assert api('GET', admin + f'/slug/check?slug=stable&id={original}')['data']['available']
            assert api('GET', admin + '/slug/preview?slug=api')['data']['warning']
            article('Duplicate refused', 'stable', ok=False)

            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute('CREATE TRIGGER reject_slug_history BEFORE INSERT ON content_slug_history '
                           'BEGIN SELECT raise(IGNORE); END')
            article('Rejected title', 'will-rollback', id=original, ok=False)
            assert resolve('stable')['title'] == 'Original content'
            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute('DROP TRIGGER reject_slug_history')
            article('Revised content', 'new-key', id=original)
            assert resolve('new-key')['id'] == original
            assert resolve('stable', ok=False) is None
            assert api('GET', public + '/seo/meta?slug=new-key', who=None)['data']['title'] == 'Original content'

            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute("UPDATE content_item SET f_path_key='new-key' WHERE id=?", (physical,))
                db.execute("CREATE TRIGGER reject_slug_repair BEFORE UPDATE OF f_path_key ON content_item "
                           f"WHEN old.id={physical} BEGIN SELECT raise(IGNORE); END")
            before = keys()
            plan = api('POST', admin + '/slug/repair', {'limit': 2, 'afterId': physical - 1})['data']
            assert plan['rows'][0]['action'] == 'dedupe' and keys() == before
            api('POST', admin + '/slug/repair', {'confirm': True, 'limit': 5, 'afterId': physical - 1}, ok=False)
            assert keys() == before
            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute('DROP TRIGGER reject_slug_repair')
                db.execute("CREATE TRIGGER reject_rule_snapshot BEFORE UPDATE ON content_route_rule "
                           "WHEN old.managed_flag=0 BEGIN SELECT raise(IGNORE); END")
            api('POST', admin + '/slug/repair', {'confirm': True, 'limit': 5, 'afterId': physical - 1}, ok=False)
            assert keys() == before
            assert api('GET', '/archive/new-key', who=None)['data']['id'] == original
            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute('DROP TRIGGER reject_rule_snapshot')
                conflict_rule = db.execute("INSERT INTO content_route_rule(pack_id,rule_type,rule_key,source_pack,match_pattern,managed_flag) "
                                           "VALUES('content.slug','slug','duplicate-pretty','content.slug',?,1)",
                                           (prefix + '/{slug}',)).lastrowid
            api('POST', admin + '/slug/repair', {'confirm': True, 'limit': 5, 'afterId': physical - 1}, ok=False)
            assert keys() == before
            assert api('GET', '/archive/new-key', who=None)['data']['id'] == original
            with closing(sqlite3.connect(db_path)) as db, db:
                db.execute('DELETE FROM content_route_rule WHERE id=?', (conflict_rule,))
            with closing(sqlite3.connect(site / 'data/db/main.db')) as main:
                main.execute("CREATE TRIGGER reject_repair BEFORE INSERT ON plugin_resource "
                             "WHEN NEW.resource_ref LIKE '/archive/%' BEGIN SELECT RAISE(IGNORE); END")
                api('POST', admin + '/slug/repair', {'confirm': True, 'limit': 5, 'afterId': physical - 1}, ok=False)
                main.execute('DROP TRIGGER reject_repair')
            assert keys() == before
            repair = api('POST', admin + '/slug/repair', {'confirm': True, 'limit': 100, 'afterId': physical - 1})['data']
            assert repair['saved'] == 2 and repair['limit'] == 5 and repair['taskId'] > 0
            assert repair['syncedRouteRules'] == 1 and repair['runtimeRefreshed'] and repair['runtimeRouteCount'] == 1
            assert resolve(repair['rows'][0]['newSlug'])['id'] == physical
            assert resolve(f'item-{missing}')['id'] == missing
            assert api('GET', admin + '/task/list?taskType=slug.repair')['data'][0]['id'] == repair['taskId']

            other = 'qa.slug_other'
            api('POST', '/admin/content/save', {'xid': other, 'title': 'Other',
                'fields': [{'name': 'title', 'type': 'text'}], 'capabilities': [
                    {'key': 'content.slug', 'config': {'slugRoutePrefix': prefix}}]})
            api('POST', '/admin/content/generate', {'xid': other})
            api('POST', '/admin/plugin/enable', {'name': other}, ok=False)
            assert b'<h1>Revised content</h1>' in request(port, 'GET', prefix + '/new-key')[2]

            slug_pack = model['capabilities'][0]
            model['capabilities'].append({'key': CONTENT_COMPAT_PACK})
            build('managed-compat')
            api('POST', '/admin/plugin/reload', {'name': xid})
            assert resolve('new-key')['id'] == original
            assert resolve('stable', ok=False) is None
            article('Compatibility edit', 'compat-key', id=original)
            model['capabilities'].pop()
            build('native-core')
            api('POST', '/admin/plugin/reload', {'name': xid})
            assert resolve('compat-key')['id'] == original
            assert api('GET', '/archive/compat-key', who=None)['data']['id'] == original
            with closing(sqlite3.connect(db_path)) as db:
                assert db.execute('SELECT match_pattern FROM content_route_rule WHERE id=?', (archived_rule,)).fetchone() == (
                    '^/archive/([^/]+)$',)
            assert resolve('new-key', ok=False) is None
            model['capabilities'].pop(0)
            build('native-core')
            api('POST', '/admin/plugin/reload', {'name': xid})
            assert api('GET', admin + f'/get?id={original}')['data']['data']['permalink'] == 'compat-key'
            article('Disabled pack edit', '', id=original)
            model['capabilities'].insert(0, slug_pack)
            build('native-core')
            api('POST', '/admin/plugin/reload', {'name': xid})
            assert resolve('compat-key', ok=False) is None
            assert api('GET', admin + f'/get?id={original}')['data']['data']['permalink'] == ''

            moving = 'qa.slug_existing_field'
            existing = {'xid': moving, 'title': 'Existing model', 'fields': [
                {'name': 'title', 'type': 'text'}, {'name': 'slug', 'type': 'text'}]}
            api('POST', '/admin/content/save', existing)
            api('POST', '/admin/content/generate', {'xid': moving})
            api('POST', '/admin/plugin/enable', {'name': moving})
            moving_admin, moving_public = f'/admin/api/plugin/{moving}', f'/api/plugin/{moving}'
            item = api('POST', moving_admin + '/save', {'data': {'title': 'Stored typed slug', 'slug': 'nested/path'}})['id']
            existing['capabilities'] = [{'key': 'content.slug', 'config': {'enablePrettySlugRoute': False}}]
            api('POST', '/admin/content/save', existing)
            api('POST', '/admin/content/generate', {'xid': moving})
            api('POST', '/admin/plugin/reload', {'name': moving})
            row = api('GET', moving_public + '/slug/resolve?slug=nested%2Fpath', who=None)['data']
            assert row['id'] == item and row['url'] == f'/plugin/{moving}/detail?slug=nested%2Fpath'
            assert b'<h1>Stored typed slug</h1>' in request(port, 'GET', row['url'])[2]

            implicit = 'qa.slug_implicit_field'
            implicit_model = {'xid': implicit, 'title': 'Pack provided field', 'fields': [{'name': 'title', 'type': 'text'}],
                              'capabilities': [{'key': 'content.slug'}]}
            implicit_admin, implicit_public = f'/admin/api/plugin/{implicit}', f'/api/plugin/{implicit}'
            api('POST', '/admin/content/save', implicit_model)
            api('POST', '/admin/content/generate', {'xid': implicit})
            api('POST', '/admin/plugin/enable', {'name': implicit})
            item = api('POST', implicit_admin + '/save', {'data': {'title': 'Pack field', 'slug': 'default-slug'}})['id']
            for engine in ('managed-compat', 'native-core'):
                if engine == 'managed-compat':
                    implicit_model['capabilities'].append({'key': CONTENT_COMPAT_PACK})
                else:
                    implicit_model['capabilities'].pop()
                api('POST', '/admin/content/save', implicit_model)
                api('POST', '/admin/content/generate', {'xid': implicit})
                api('POST', '/admin/plugin/reload', {'name': implicit})
                assert api('GET', implicit_public + '/slug/resolve?slug=default-slug', who=None)['data']['id'] == item
    except Exception:
        log = site / 'mainline-recovery.log'
        if log.exists():
            print(log.read_text(encoding='utf-8', errors='replace')[-9000:])
        raise

    print('native slug upgrade, indexed aliases, SEO, permissions, route ownership and repair rollback passed')


if __name__ == '__main__':
    main()
