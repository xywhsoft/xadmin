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
                        dict(siteModels=['qa.home']), dict(siteModels='library')]:
            data = dict(landing, pages=invalid)
            api('content/save', data, False)
            assert api('content/advisor', data)['status'] == 'error'
        item = build(dict(landing, pages=dict(siteModels=['library'], theme='ink')))
        for suffix in ['', f'/detail?id={item}']:
            code, _, raw = request(port, 'GET', '/plugin/qa.home' + suffix)
            html = raw.decode()
            assert code == 200 and 'data-content-theme="ink"' in html, (code, html[:400])
            assert 'href="/plugin/qa.books"' in html and 'data-detail="0"' in html
            assert '书 &amp; &lt;刊&gt; &#123;&#123;$title&#125;&#125;' in html, html[-1600:]
            assert ('class="content-feeds"' in html) == (not suffix)
        assert b'data-content-theme="grove"' in request(port, 'GET', '/plugin/qa.books')[2]
        print('PASS composed navigation, generated plugin mapping, escaped labels and themes')


if __name__ == '__main__':
    main()
