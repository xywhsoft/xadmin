"""Native site navigation and theme assets on a disposable site."""
import json
from mainline_recovery_e2e import server, spare_port
from smoke import USER, PASSWORD, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port)
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def api(path, data, ok=True):
            code, _, body = request(port, 'POST', '/admin/' + path, data, cookie)
            result = json.loads(body)
            assert code == 200 and result['result'] == ok, (path, code, result)
            return result.get('data') or result

        def build(model):
            xid = model['xid']
            saved = api('content/save', model)
            api('content/generate', dict(xid=xid, expectedRevision=saved['revision']))
            plugin = model.get('generatedPluginXid') or xid
            api('plugin/enable', dict(name=plugin))
            return api('api/plugin/' + plugin + '/save', dict(data=dict(title='Entry')))['id']

        fields = [dict(name='title', type='text')]
        build(dict(xid='library', generatedPluginXid='qa.books', title='书 & <刊> {{$title}}', fields=fields,
                   pages=dict(theme='grove', detail=False)))
        landing = dict(xid='qa.home', title='Home', fields=fields)
        for invalid in [dict(theme='other'), dict(siteModels=['missing']), dict(siteModels=['library', 'library']),
                        dict(siteModels=['qa.home']), dict(siteModels='library'), dict(siteLimit=13), dict(siteLayout='bad')]:
            data = dict(landing, pages=invalid)
            api('content/save', data, False)
            assert api('content/advisor', data)['status'] == 'error'
        api('api/plugin/qa.books/save', dict(data=dict(title='Newest & <story>')))
        api('api/plugin/qa.books/save', dict(data=dict(title='Draft article'), isDraft=True))
        item = build(dict(landing, pages=dict(siteModels=['library'], theme='ink', siteLimit=1, siteLayout='rows')))
        for suffix in ['', f'/detail?id={item}']:
            code, _, raw = request(port, 'GET', '/plugin/qa.home' + suffix)
            html = raw.decode()
            assert code == 200 and 'data-content-theme="ink"' in html, (code, html[:400])
            assert 'href="/plugin/qa.books"' in html and 'data-detail="0"' in html
            assert '书 &amp; &lt;刊&gt; &#123;&#123;$title&#125;&#125;' in html, html[-1600:]
            assert ('class="content-feeds"' in html) == (not suffix)
            if not suffix:
                assert 'data-layout="rows"' in html and 'Newest &amp; &lt;story&gt;' in html, html[-2600:]
                feed = html.split('<aside')[1].split('</aside>')[0]
                assert 'Draft article' not in feed and 'Entry' not in feed and 'qa.books/detail' not in feed
        api('plugin/disable', dict(name='qa.books'))
        assert b'data-fallback' in request(port, 'GET', '/plugin/qa.home')[2].split(b'</aside>')[0]
        api('plugin/enable', dict(name='qa.books'))
        assert b'Newest' in request(port, 'GET', '/plugin/qa.home')[2]
        assert b'data-content-theme="grove"' in request(port, 'GET', '/plugin/qa.books')[2]
        print('PASS composed navigation, generated plugin mapping, escaped labels and themes')


if __name__ == '__main__':
    main()
