# -*- coding: utf-8 -*-
"""Disposable blog acceptance: python tests/xleaves_blog_e2e.py.

All HTTP requests are loopback; installer SQL seeds temporary SQLite databases.
No production database, server, site or home workspace is used. The bundled
blog preset is adapted with tag/topic and Markdown release notes. A topic is
used as the project's taxonomy, not a separate project management system.
"""
import copy
import json
import os
from pathlib import Path
import shutil
import tempfile
from urllib.parse import urlencode

from mainline_recovery_e2e import server, spare_port
from smoke import USER, PASSWORD, client_hash, fixture, request


def main():
    port = spare_port()
    with tempfile.TemporaryDirectory(prefix='xadmin-blog-e2e-') as tmp:
        old = os.environ.get('XADMIN_TEST_RUNTIME_ROOT')
        os.environ['XADMIN_TEST_RUNTIME_ROOT'] = tmp
        try:
            site = fixture(port)
        finally:
            if old is None:
                os.environ.pop('XADMIN_TEST_RUNTIME_ROOT', None)
            else:
                os.environ['XADMIN_TEST_RUNTIME_ROOT'] = old
        # Do not load local, non-synthetic plugins copied by the shared fixture.
        shutil.rmtree(site / 'plugin')
        (site / 'plugin').mkdir()
        xid = 'test.blog_acceptance'
        admin, public = f'/admin/api/plugin/{xid}', f'/api/plugin/{xid}'
        log = site / 'mainline-recovery.log'
        try:
            with server(site, port):
                status, headers, raw = request(port, 'POST', '/admin/login',
                    {'username': USER, 'password': client_hash(USER, PASSWORD)})
                assert status == 200 and json.loads(raw)['result'], (status, raw)
                cookie = headers['Set-Cookie'].split(';')[0]

                def call(method, path, body=None, *, public_call=False, success=True):
                    status, _, raw = request(port, method, path, body,
                                              None if public_call else cookie, timeout=60)
                    assert status == 200, (method, path, status, raw[:1000])
                    result = json.loads(raw)
                    assert result.get('result') is success, (method, path, result)
                    return result

                presets = call('GET', '/admin/content/presets')['data']
                model = copy.deepcopy(next(p['model'] for p in presets if p['id'] == 'blog-v1'))
                model['xid'] = xid
                next(f for f in model['fields'] if f['name'] == 'content')['type'] = 'editor_md'
                model['fields'].append({'name': 'release_notes', 'title': '升级日志', 'type': 'editor_md'})
                model['capabilities'].extend([{'key': 'content.tag'}, {'key': 'content.topic'},
                                              {'key': 'content.revision'}])
                model['capabilities'] = [cap for cap in model['capabilities'] if cap['key'] != 'content.static'] + [
                    {'key': 'content.static', 'config': {'backgroundPublish': False}}]
                call('POST', '/admin/content/save', model)
                call('POST', '/admin/content/generate', {'xid': xid})
                manifest = json.loads((site / 'plugin' / xid / 'plugin.json').read_bytes())
                assert manifest['runtime']['contentEngine'] == 'native-core', manifest['runtime']
                call('POST', '/admin/plugin/enable', {'name': xid})
                print('PASS preset, model generation and native plugin enable', flush=True)

                category = call('POST', admin + '/category/save', {'title': 'Engineering', 'slug': 'engineering', 'status': 1})['id']
                project = call('POST', admin + '/topic/save', {'title': 'Project Orion', 'slug': 'orion', 'status': 1})['id']
                tag = call('POST', admin + '/tag/save', {'name': 'python', 'slug': 'python', 'status': 1})['id']
                other_tag = call('POST', admin + '/tag/save', {'name': 'other', 'slug': 'other', 'status': 1})['id']
                md = '## Heading\n\n**Bold** and `code`\n'
                notes = '## v1.1\n\n- Added feature\n'
                published = call('POST', admin + '/save', {'categoryId': category, 'data': {
                    'title': 'Public story', 'summary': 'Public summary', 'content': md,
                    'release_notes': notes, 'slug': 'public-story'}})['id']
                draft = call('POST', admin + '/save', {'isDraft': True, 'categoryId': category, 'data': {
                    'title': 'Secret draft', 'content': 'DRAFT SECRET', 'release_notes': 'DRAFT NOTES', 'slug': 'secret-draft'}})['id']
                call('POST', admin + '/tag/bind', {'contentId': published, 'tagIds': [tag]})
                call('POST', admin + '/tag/bind', {'contentId': draft, 'tagIds': [tag]})
                call('POST', admin + '/topic/bind', {'topicId': project, 'contentIds': [published, draft]})
                assert any(row['id'] == draft for row in call('GET', admin + '/drafts')['data'])
                all_rows = call('GET', public + '/list', public_call=True)
                assert [r['id'] for r in all_rows['data']] == [published], all_rows
                call('GET', public + f'/detail?id={draft}', public_call=True, success=False)
                assert request(port, 'GET', f'/plugin/{xid}/detail?id={draft}')[0] == 404
                detail = call('GET', public + f'/detail?id={published}', public_call=True)['data']
                assert detail['data']['content'] == md and detail['data']['release_notes'] == notes, detail
                query = urlencode({'categoryId': category, 'topicId': project, 'tagId': tag})
                filtered = call('GET', public + '/list?' + query, public_call=True)
                assert filtered['count'] == 1 and [r['id'] for r in filtered['data']] == [published], filtered
                assert call('GET', public + '/list?' + urlencode({'tagId': other_tag}), public_call=True)['count'] == 0
                assert call('GET', public + '/list?q=Secret', public_call=True)['count'] == 0
                for kind, key, value in [('tag', 'tagId', tag), ('topic', 'topicId', project)]:
                    rows = call('GET', public + f'/{kind}/contents?' + urlencode({key: value}), public_call=True)['data']
                    assert [row['id'] for row in rows] == [published], (kind, rows)
                print('PASS category, project/topic, tag, public filtering and draft isolation', flush=True)

                # Static pack expands editor_md fields to HTML; make the template
                # entirely inside the generated temporary plugin.
                template = site / 'plugin' / xid / 'template/static/blog.html'
                template.parent.mkdir(parents=True, exist_ok=True)
                template.write_text('<article>@@content_html@@<section>@@release_notes_html@@</section></article>', encoding='utf-8')
                call('POST', '/admin/plugin/reload', {'name': xid})
                rule = call('POST', admin + '/static/rule/save', {'name': 'Blog', 'pathPattern': '/blog/{id}.html',
                    'templateName': 'blog', 'status': 1})['id']
                generated = call('POST', admin + '/static/generate', {'targetId': published, 'ruleId': rule})
                status, _, html = request(port, 'GET', generated['path'])
                assert status == 200 and b'<h2>Heading</h2>' in html and b'<strong>Bold</strong>' in html, (status, html)
                assert b'<h2>v1.1</h2>' in html and b'<li>Added feature</li>' in html, html
                call('POST', admin + '/static/generate', {'targetId': draft, 'ruleId': rule}, success=False)
                assert request(port, 'GET', f'/plugin-static/{xid}/blog/{draft}.html')[0] == 404
                assert request(port, 'GET', admin + '/drafts')[0] in (302, 401, 403)
                print('PASS Markdown rendering and release notes; draft cannot be generated', flush=True)

                # Publication is explicit: save the existing draft with isDraft=false.
                call('POST', admin + '/save', {'id': draft, 'isDraft': False, 'categoryId': category,
                    'data': {'title': 'Published formerly draft', 'content': 'Now public',
                             'release_notes': 'Published', 'slug': 'secret-draft'}})
                assert call('GET', public + f'/detail?id={draft}', public_call=True)['data']['data']['title'] == 'Published formerly draft'
                assert {row['id'] for row in call('GET', public + '/list', public_call=True)['data']} == {published, draft}
                print('PASS explicit draft publication', flush=True)

                # Revision package records article updates; generation history
                # separately records a model upgrade.
                call('POST', admin + '/save', {'id': published, 'categoryId': category, 'data': {
                    'title': 'Public story', 'summary': 'Updated', 'content': md,
                    'release_notes': notes + '\n- Fixed bug\n', 'slug': 'public-story'}})
                history = call('GET', admin + '/revision/list?' + urlencode({'contentId': published}))
                assert len(history['data']) >= 2, history
                model['fields'].append({'name': 'version', 'type': 'text', 'title': 'Version'})
                call('POST', '/admin/content/save', model)
                call('POST', '/admin/content/generate', {'xid': xid})
                call('POST', '/admin/plugin/reload', {'name': xid})
                generations = call('GET', '/admin/content/generations?' + urlencode({'xid': xid}))['data']
                revisions = call('GET', '/admin/content/revisions?' + urlencode({'xid': xid}))['data']
                assert len(generations) >= 2 and all(g['status'] == 'success' for g in generations[:2]), generations
                assert len(revisions) >= 2 and revisions[0]['revision'] > revisions[-1]['revision'], revisions
                upgraded = call('GET', public + f'/detail?id={published}', public_call=True)['data']
                assert 'Fixed bug' in upgraded['data']['release_notes'], upgraded
                print('PASS article revision history and additive model upgrade', flush=True)
        except Exception:
            if log.exists():
                print('--- disposable server log tail ---\n' + log.read_text(encoding='utf-8', errors='replace')[-5000:], flush=True)
            raise
    print('PASS isolated blog acceptance; temporary site removed')


if __name__ == '__main__':
    main()
