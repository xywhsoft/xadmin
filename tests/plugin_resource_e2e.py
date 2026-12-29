# -*- coding: utf-8 -*-
"""插件资源体系 e2e：/plugin-static/ 静态服务 + page/template/option ABI + 编译期约定目录。

正例：MIME/ETag/版本化缓存策略、HEAD、LoadPluginPage、RenderPluginTemplate、
OptionLoad/Save（数据目录覆盖落盘）、PluginResourcePath、inc/src 约定目录头文件。
负例：未知插件、路径穿越（%2e 编码与 .. 明文）、sourcemap 门控、白名单外扩展名、
禁用后 404。回归：reload 后静态服务仍可用。
"""
import sys, time, os, json, sqlite3, shutil
from contextlib import closing
from pathlib import Path
import smoke
from mainline_recovery_e2e import server, spare_port

PORT = spare_port()
target = smoke.fixture(PORT)
# libraries 实链预置：manifest 注入 define + libraries/libraryDirs，System32 的
# iphlpapi.dll 拷入 lib/ 约定目录（同时覆盖 tcc_add_library_path 约定目录与显式
# libraryDirs 两条路径 + tcc_add_library 按名解析 DLL）
if os.name == 'nt':
    lib = target / 'plugin/hello-sdk/lib'
    lib.mkdir(exist_ok=True)
    shutil.copy(Path(os.environ.get('WINDIR', r'C:\Windows')) / 'System32/iphlpapi.dll', lib)
    manifest = target / 'plugin/hello-sdk/plugin.json'
    config = json.loads(manifest.read_text(encoding='utf-8'))
    config['build']['defines'].append('HELLO_SDK_LINK_IPHLPAPI=1')
    config['build']['libraries'].append('iphlpapi')
    config['build']['libraryDirs'].append('lib')
    manifest.write_text(json.dumps(config, ensure_ascii=False, indent=2), encoding='utf-8')
_stamp = 1767225600  # 2026-01-01 00:00:00 UTC
os.utime(target / 'plugin/hello-sdk/static/hello.css', (_stamp, _stamp))
ok = fail = 0
def check(name, cond, detail=''):
    global ok, fail
    if cond: ok += 1; print('PASS', name)
    else: fail += 1; print('FAIL', name, '|', detail)

with server(target, PORT) as log_path:
    st, hd, _ = smoke.request(PORT, 'POST', '/admin/login',
                              {'username': smoke.USER, 'password': smoke.client_hash(smoke.USER, smoke.PASSWORD)})
    cookie = hd['Set-Cookie'].split(';')[0]

    st, _, body = smoke.request(PORT, 'POST', '/admin/plugin/enable', {'name': 'hello-sdk'}, cookie=cookie)
    check('enable hello-sdk', json.loads(body).get('result') is True, body[:200])

    # ---- /plugin-static/ 基础 ----
    st, hd, body = smoke.request(PORT, 'GET', '/plugin-static/hello-sdk/hello.css')
    check('static css 200', st == 200, 'status=%d' % st)
    check('static css body', b'.hello-sdk-static' in body, body[:100])
    check('static css content-type', 'text/css' in hd.get('Content-Type', ''), hd.get('Content-Type'))
    check('static etag present', 'ETag' in hd and hd['ETag'].startswith('"p-'), str(hd.get('ETag')))
    check('static last-modified is the file time in GMT',
          hd.get('Last-Modified') == 'Thu, 01 Jan 2026 00:00:00 GMT', str(hd.get('Last-Modified')))
    check('static no-cache (unversioned)', 'no-cache' in hd.get('Cache-Control', ''), hd.get('Cache-Control'))

    # 版本化文件名 → immutable 长缓存
    st, hd, _ = smoke.request(PORT, 'GET', '/plugin-static/hello-sdk/hello.4f3a2b1c9d8e.css')
    check('versioned static 200', st == 200, 'status=%d' % st)
    check('versioned immutable cache', 'immutable' in hd.get('Cache-Control', '') and '31536000' in hd.get('Cache-Control', ''),
          hd.get('Cache-Control'))

    # HEAD：头齐全、无正文
    st, hd, body = smoke.request(PORT, 'HEAD', '/plugin-static/hello-sdk/hello.css')
    check('static HEAD 200 empty', st == 200 and body == b'', 'status=%d len=%d' % (st, len(body)))

    # ---- 负例 ----
    st, _, _ = smoke.request(PORT, 'GET', '/plugin-static/unknown-plugin/hello.css')
    check('unknown plugin 404', st == 404, 'status=%d' % st)
    st, _, _ = smoke.request(PORT, 'GET', '/plugin-static/hello-sdk/no-such-file.css')
    check('missing file 404', st == 404, 'status=%d' % st)
    st, _, _ = smoke.request(PORT, 'GET', '/plugin-static/hello-sdk/hello.css.map')
    check('sourcemap gated 404', st == 404, 'status=%d' % st)
    st, _, _ = smoke.request(PORT, 'GET', '/plugin-static/hello-sdk/plugin.json')
    check('non-whitelist ext 404', st == 404, 'status=%d' % st)
    st, _, _ = smoke.request(PORT, 'GET', '/plugin-static/hello-sdk/%2e%2e/main.c')
    check('encoded traversal 404', st == 404, 'status=%d' % st)
    st, _, _ = smoke.request(PORT, 'GET', '/plugin-static/hello-sdk/..%5cplugin.json')
    check('backslash traversal 404', st == 404, 'status=%d' % st)
    st, _, _ = smoke.request(PORT, 'POST', '/plugin-static/hello-sdk/hello.css', {'x': 1})
    check('non-GET rejected 404', st == 404, 'status=%d' % st)

    # ---- page ABI ----
    st, hd, body = smoke.request(PORT, 'GET', '/api/plugin/hello-sdk/page')
    check('LoadPluginPage 200 html', st == 200 and b'hello-sdk page resource' in body,
          'status=%d body=%s' % (st, body[:120]))

    temp = '/api/plugin/hello-sdk/temp'
    check('temporary route starts registered', smoke.request(PORT, 'GET', temp)[0] == 200)
    st, _, body = smoke.request(PORT, 'GET', '/api/plugin/hello-sdk/unregister')
    check('route token unregisters', st == 200 and json.loads(body)['result'])
    check('unregistered route returns 404', smoke.request(PORT, 'GET', temp)[0] == 404)
    with closing(sqlite3.connect(target / 'data/db/main.db')) as db:
        ledger = db.execute("SELECT status FROM plugin_resource WHERE xid='hello-sdk' AND resource_ref=?", (temp,)).fetchall()
    check('unregistered route ledger is closed', ledger == [('removed',)], ledger)

    # ---- template ABI ----
    st, _, body = smoke.request(PORT, 'GET', '/api/plugin/hello-sdk/template')
    check('RenderPluginTemplate rendered', st == 200 and b'Hello hello-sdk from plugin template!' in body,
          'status=%d body=%s' % (st, body[:150]))

    # ---- option ABI：装载（包内默认值）+ 约定目录宏 ----
    st, _, body = smoke.request(PORT, 'GET', '/api/plugin/hello-sdk/option')
    r = json.loads(body)
    check('OptionLoad default value', r.get('value') == 'hello-option-default', body[:150])
    check('inc/src convention dirs compiled', r.get('conv') == 49, body[:150])

    # Every activated generation, including a restored image, owns its resource layout.
    root = target / 'plugin/hello-sdk'
    manifest = root / 'plugin.json'
    original = json.loads(manifest.read_bytes())
    layout = {key: key + '-v2' for key in ('page', 'static', 'option', 'template')}
    for folder in layout.values():
        (root / folder).mkdir()
    for folder, name in [('page', 'admin.html'), ('static', 'hello.css'), ('template', 'hello.tpl')]:
        (root / layout[folder] / name).write_bytes(b'generation-two')
    (root / layout['option'] / 'runtime.json').write_bytes(
        (root / 'option/runtime.json').read_bytes().replace(b'hello-option-default', b'generation-two'))

    def reload_with(data):
        manifest.write_text(json.dumps(data), encoding='utf-8')
        status, _, raw = smoke.request(PORT, 'POST', '/admin/plugin/reload', {'name': 'hello-sdk'}, cookie)
        assert status == 200, raw
        return json.loads(raw)['result']

    def read_layout():
        values = []
        for url in ('/api/plugin/hello-sdk/page', '/plugin-static/hello-sdk/hello.css',
                    '/api/plugin/hello-sdk/template', '/api/plugin/hello-sdk/option'):
            status, _, raw = smoke.request(PORT, 'GET', url)
            assert status == 200, (url, status)
            values.append(raw)
        return values

    baseline = read_layout()
    source_map = '/plugin-static/hello-sdk/hello.css.map'
    (root / layout['static'] / 'hello.css.map').write_bytes(b'{}')
    assert reload_with(dict(original, resources=dict(layout, allowSourceMap=True)))
    assert smoke.request(PORT, 'GET', source_map)[::2] == (200, b'{}')
    updated = read_layout()
    check('reload uses new resource directories', all(b'generation-two' in value for value in updated))
    with closing(sqlite3.connect(target / 'data/db/main.db')) as db:
        db.execute("CREATE TRIGGER skip_layout BEFORE INSERT ON plugin_generation "
                   "WHEN NEW.package_version='rejected-layout' BEGIN SELECT RAISE(IGNORE); END")
        assert not reload_with(dict(original, version='rejected-layout'))
        db.execute('DROP TRIGGER skip_layout')
    check('failed start restores the previous layout', read_layout() == updated)
    assert smoke.request(PORT, 'GET', source_map)[::2] == (200, b'{}')
    assert reload_with(dict(original, resources={k: v + '\\0tail' for k, v in layout.items()}))
    check('invalid resource directories use defaults', read_layout() == baseline)
    assert smoke.request(PORT, 'GET', source_map)[0] == 404
    assert reload_with(original)

    # ---- option save：写入数据目录覆盖 ----
    st, _, body = smoke.request(PORT, 'POST', '/api/plugin/hello-sdk/option-save',
                                {'welcome_message': 'saved-by-e2e'})
    r = json.loads(body)
    check('OptionSave ok + reload new value', r.get('result') is True and r.get('value') == 'saved-by-e2e', body[:150])
    override = target / 'data/plugin_data/hello-sdk/option/runtime.json'
    check('option override file on disk', override.exists())
    if override.exists():
        st, _, _ = smoke.request(PORT, 'GET', '/' + override.relative_to(target).as_posix(), cookie=cookie)
        check('plugin override not served as a static file', st in (400, 403, 404), 'status=%d' % st)
        data = json.loads(override.read_text(encoding='utf-8'))
        check('override file structure classList', data.get('classList', [{}])[0].get('options', [{}])[0].get('value') == 'saved-by-e2e')
    # 包内 option 文件必须保持原值（不被污染）
    pkg = json.loads((target / 'plugin/hello-sdk/option/runtime.json').read_text(encoding='utf-8'))
    check('package option untouched', pkg['classList'][0]['options'][0]['value'] == 'hello-option-default')

    # ---- resource path ABI ----
    st, _, body = smoke.request(PORT, 'GET', '/api/plugin/hello-sdk/resource-path')
    r = json.loads(body)
    check('PluginResourcePath ok', r.get('result') is True and r.get('endsWithHelloCss') is True, body[:150])

    # ---- libraries 实链（iphlpapi.dll 经 lib/ 约定目录 + tcc_add_library 解析） ----
    if os.name == 'nt':
        st, _, body = smoke.request(PORT, 'GET', '/api/plugin/hello-sdk/link-probe')
        r = json.loads(body)
        check('iphlpapi real link + call', r.get('result') is True and r.get('interfaces', 0) >= 1,
              'status=%d body=%s' % (st, body[:200]))
    else:
        print('SKIP iphlpapi real link (Windows only)')

    # ---- reload 后静态与资源仍可用 ----
    st, _, body = smoke.request(PORT, 'POST', '/admin/plugin/reload', {'name': 'hello-sdk'}, cookie=cookie)
    check('reload ok', json.loads(body).get('result') is True, body[:200])
    time.sleep(0.3)
    st, _, _ = smoke.request(PORT, 'GET', '/plugin-static/hello-sdk/hello.css')
    check('static alive after reload', st == 200, 'status=%d' % st)
    st, _, body = smoke.request(PORT, 'GET', '/api/plugin/hello-sdk/option')
    check('option override survives reload', json.loads(body).get('value') == 'saved-by-e2e', body[:150])

    # ---- 禁用后静态 404（v1 仅 ACTIVE 包可访问） ----
    st, _, body = smoke.request(PORT, 'POST', '/admin/plugin/disable', {'name': 'hello-sdk'}, cookie=cookie)
    check('disable ok', json.loads(body).get('result') is True, body[:200])
    time.sleep(0.3)
    st, _, _ = smoke.request(PORT, 'GET', '/plugin-static/hello-sdk/hello.css')
    check('static 404 after disable', st == 404, 'status=%d' % st)

log = log_path.read_text(encoding='utf-8', errors='replace')
warn = [l for l in log.splitlines() if 'warning' in l.lower() or 'error' in l.lower()]
print('=' * 60)
print('compile warnings/errors:', warn if warn else 'NONE')
print('RESULT: %d pass / %d fail' % (ok, fail))
sys.exit(1 if fail else 0)
