# -*- coding: utf-8 -*-
"""安装向导 e2e：全新部署（无 db、无 lock）→ 向导接管 → POST 建库建超管 → 登录成功。
负例：拒绝混合目录布局和非法安装请求；存量部署（db 在、lock 缺）不进向导。"""
import sys, time, subprocess, json, sqlite3, shutil, os, argparse, tempfile
from contextlib import closing
from http.client import BadStatusLine
sys.path.insert(0, str(__import__('pathlib').Path(__file__).parent))
from pathlib import Path
import importlib.util
spec = importlib.util.spec_from_file_location('smoke', Path(__file__).parent / 'smoke.py')
smoke = importlib.util.module_from_spec(spec)
spec.loader.exec_module(smoke)

ROOT = smoke.ROOT
parser = argparse.ArgumentParser()
parser.add_argument('--exe', type=Path, default=ROOT / ('xs.exe' if os.name == 'nt' else 'xs'))
parser.add_argument('--port', type=int, default=18240)
args = parser.parse_args()
ok = fail = 0
def check(name, cond, detail=''):
    global ok, fail
    if cond: ok += 1; print('PASS', name)
    else: fail += 1; print('FAIL', name, '|', detail)

def write_config(target, port):
    config = {'services': [{
        'enabled': True, 'class': 'http', 'name': 'xadmin-install-test',
        'ip': '127.0.0.1', 'port': port,
        'host_default': {'enabled': True, 'name': 'test', 'path': 'wwwroot',
                         'devlang': 'c', 'devfile': 'main.c',
                         'dev_inc': str(ROOT / 'includes'), 'dev_lib': str(ROOT / 'librarys')},
    }]}
    (target / 'xs.json').write_text(json.dumps(config), encoding='utf-8')


def fresh_fixture(target, port):
    # Copy only source/assets and shipped installation defaults, never a runtime database or config.
    for name in ('wwwroot', 'page', 'template', 'src', 'modules', 'include', 'route_http',
                 'plugin_sdk', 'content', 'site'):
        shutil.copytree(ROOT / name, target / name)
    (target / 'data/install').mkdir(parents=True)
    for name in ('options', 'forms'):
        shutil.copytree(ROOT / 'data/install' / name, target / 'data' / name)
    for name in ('main.c', 'route.h', 'data/install/init.sql'):
        shutil.copy2(ROOT / name, target / name)
    shutil.copytree(ROOT / 'tests/plugins/hello-sdk', target / 'plugin/hello-sdk')
    for name in ('data/db', 'data/plugin_data', 'logs', 'temp'):
        (target / name).mkdir()
    write_config(target, port)


def boot(target):
    with (target / 'server.log').open('ab') as output:
        return subprocess.Popen([str(args.exe.resolve()), str(target / 'xs.json')], cwd=target,
                                stdout=output, stderr=subprocess.STDOUT,
                                creationflags=subprocess.CREATE_NO_WINDOW if os.name == 'nt' else 0)

def stop(proc):
    proc.terminate()
    try:
        proc.wait(5)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(5)


def wait_up(proc, port, target):
    for _ in range(80):
        if proc.poll() is not None:
            raise RuntimeError('server exited early:\n' + (target / 'server.log').read_text(encoding='utf-8', errors='replace')[-1500:])
        try:
            if smoke.request(port, 'GET', '/', timeout=1)[0] in (200, 404, 302, 503):
                return
        except OSError:
            pass
        except BadStatusLine as error:
            # An ephemeral client port can equal the target port before xs binds.
            # Retry an echoed probe from that self-connection, not other bad responses.
            if error.line != 'GET / HTTP/1.1\r\n':
                raise
        time.sleep(0.3)
    raise RuntimeError('server never came up')

ADMIN = 'installer1'
PWD = 'Install#2026'
chash = smoke.client_hash(ADMIN, PWD)

# ---------- 夹具一：全新部署 ----------
PORT = args.port
with closing(sqlite3.connect(':memory:')) as seed:
    seed.executescript((ROOT / 'data/install/init.sql').read_text(encoding='utf-8-sig'))
    seed_counts = (seed.execute('SELECT COUNT(*) FROM user').fetchone()[0],
                   seed.execute('SELECT COUNT(*) FROM member').fetchone()[0])
check('SQL seed has no admin or member accounts', seed_counts == (0, 0), seed_counts)
if fail:
    sys.exit(1)

workspace = tempfile.TemporaryDirectory(prefix='xadmin-install-')
target = Path(workspace.name)
fresh_fixture(target, PORT + 1)

# A leftover flat settings directory must block startup, not trigger a new install.
legacy_options = target / 'options'
legacy_options.mkdir()
proc = boot(target)
try:
    wait_up(proc, PORT + 1, target)
    st, _, _ = smoke.request(PORT + 1, 'POST', '/', {'username': ADMIN, 'password': chash})
    check('mixed layout rejects installation', st == 503, 'status=%d' % st)
    check('mixed layout leaves the site uninstalled',
          not (target / 'data/db/main.db').exists() and not (target / 'install.lock').exists())
finally:
    stop(proc)
legacy_options.rmdir()
if fail:
    workspace.cleanup()
    sys.exit(1)

write_config(target, PORT)
proc = boot(target)
try:
    wait_up(proc, PORT, target)
    # 向导接管：任意路径 GET 都是 install.html
    st, _, body = smoke.request(PORT, 'GET', '/')
    check('wizard takes over /', st == 200 and b'install' in body.lower(), 'status=%d' % st)
    st, _, body = smoke.request(PORT, 'GET', '/admin/login')
    check('wizard takes over /admin/login', st == 200 and b'install' in body.lower(), 'status=%d' % st)
    for asset, content_type in (('/layui/layui.js', 'javascript'), ('/layui/css/layui.css', 'text/css'),
                                ('/layui/font/iconfont.woff2', 'font')):
        st, headers, body = smoke.request(PORT, 'GET', asset + '?v=install')
        check('wizard asset ' + asset, st == 200 and content_type in headers.get('Content-Type', '')
              and b'<html' not in body[:100].lower(), (st, headers.get('Content-Type')))
        st, headers, body = smoke.request(PORT, 'HEAD', asset)
        check('wizard HEAD ' + asset, st == 200 and not body and content_type in headers.get('Content-Type', ''))
    for private in ('/data/db/main.db', '/data/install/init.sql', '/data/options/global.json',
                    '/data/forms/demo_form.json', '/main.c',
                    '/layui/../data/db/main.db', '/layui/%2e%2e/data/db/main.db'):
        st, _, body = smoke.request(PORT, 'GET', private)
        check('wizard does not expose ' + private, st in (200,400,403,404) and
              (st != 200 or 'xAdmin 安装'.encode() in body))
    # 负例：非法用户名 / 非 64hex
    st, _, body = smoke.request(PORT, 'POST', '/', {'username': 'x!', 'password': 'a' * 64})
    check('bad username rejected', st == 400 and json.loads(body)['result'] is False, body[:150])
    st, _, body = smoke.request(PORT, 'POST', '/', {'username': ADMIN, 'password': 'zz'})
    check('bad hash rejected', st == 400 and json.loads(body)['result'] is False, body[:150])
    st, _, body = smoke.request(PORT, 'POST', '/', {'username': ADMIN, 'password': 'A' * 64})
    check('uppercase hash rejected consistently with login', st == 400 and not json.loads(body)['result'])
    # 正例：安装（客户端哈希 = sha256(user + "_xywhsoft_" + pwd)）
    st, _, body = smoke.request(PORT, 'POST', '/', {'username': ADMIN, 'password': chash})
    check('install succeeds', st == 200 and json.loads(body)['result'] is True, body[:200])
    check('install returns login destination', json.loads(body).get('loginPath') == '/admin/login')
    check('install.lock written', (target / 'install.lock').exists())
    check('main database published under data', (target / 'data/db/main.db').is_file())
    # 安装后立即可登录
    st, hd, body = smoke.request(PORT, 'POST', '/admin/login',
                                 {'username': ADMIN, 'password': chash})
    check('admin login after install', st == 200 and 'Set-Cookie' in hd, 'status=%d' % st)
    cookie = hd['Set-Cookie'].split(';')[0]
    st, _, _ = smoke.request(PORT, 'GET', '/admin', cookie=cookie)
    check('admin dashboard reachable', st == 200, 'status=%d' % st)
    st, _, body = smoke.request(PORT, 'GET', '/admin/menu', cookie=cookie)
    menu = json.loads(body) if st == 200 else []
    tools = [item for item in menu if item.get('title') == '工具' and item.get('type') == 0]
    logs = '/admin/view/logs'
    check('system logs appear once under Tools', len(tools) == 1 and
          sum(item.get('href') == logs for item in tools[0].get('children', [])) == 1 and
          all(item.get('href') != logs for item in menu))
    check('system logs page remains reachable', smoke.request(PORT, 'GET', logs, cookie=cookie)[0] == 200)
    # Check counts and role predicates only; never select stored account data.
    with closing(sqlite3.connect(target / 'data/db/main.db')) as db:
        admin_count = db.execute('SELECT COUNT(*) FROM user').fetchone()[0]
        installer_count = db.execute('SELECT COUNT(*) FROM user WHERE user=? AND role=1 AND authLevel=999 AND isDelete=0',
                                     (ADMIN,)).fetchone()[0]
        member_count = db.execute('SELECT COUNT(*) FROM member').fetchone()[0]
    check('wizard creates exactly one administrator and no members',
          (admin_count, installer_count, member_count) == (1, 1, 0),
          (admin_count, installer_count, member_count))

    # Check audit behavior independently of plugin configuration directory creation.
    (target / 'data/options/plugin').mkdir(exist_ok=True)
    settings_path = '/admin/plugin/settings'
    st, _, body = smoke.request(PORT, 'POST', settings_path + '?name=hello-sdk',
                                 {'name': 'hello-sdk', 'config': {'welcomeMessage': 'install audit fixture'}},
                                 cookie=cookie)
    check('plugin settings save succeeds', st == 200 and json.loads(body).get('result') is True, 'status=%d' % st)
    with closing(sqlite3.connect(target / 'data/db/main.db')) as db:
        settings_audit = db.execute('SELECT COUNT(*), COUNT(CASE WHEN user=? AND ip IS NOT NULL '
                                    "AND ip != '' AND createTime > 0 AND param='' AND body='' THEN 1 END) "
                                    "FROM logs WHERE uri=? AND method='POST'", (ADMIN, settings_path)).fetchone()
    check('plugin settings audit retains metadata but no query or body', settings_audit == (1, 1), settings_audit)
    # New installations exercise the same identity migrations and account API,
    # rather than relying only on a migrated copy of the developer database.
    st, _, body = smoke.request(PORT, 'POST', '/api/v1/register', {'username':'fresh_member','password':PWD})
    check('fresh member registers with raw password', st == 201 and json.loads(body)['code'] == 0, body[:150])
    st, hd, body = smoke.request(PORT, 'POST', '/api/v1/login', {'identifier':'fresh_member','password':PWD})
    check('fresh member login issues JWT and cookie', st == 200 and 'access_token' in json.loads(body).get('data',{}), 'status=%d' % st)
    member_cookie=hd.get('Set-Cookie','').split(';')[0]
    st, _, body = smoke.request(PORT, 'GET', '/api/v1/profile', cookie=member_cookie)
    check('fresh member can read own profile', st == 200 and json.loads(body).get('data',{}).get('username') == 'fresh_member', body[:150])
    st, _, body = smoke.request(PORT, 'GET', '/admin/trace/session', cookie=cookie)
    # Member API sessions are database-backed; only the legacy in-memory caches are counted.
    check('trace reports only session cache counts', st == 200 and json.loads(body) == {
        'result': True, 'data': {'admin': {'exists': True, 'count': 1}, 'member': {'exists': True, 'count': 0}},
    }, 'status=%d' % st)
    st, _, body = smoke.request(PORT, 'GET', '/api/v1/auth/providers')
    check('unconfigured third parties remain disabled', st == 200 and json.loads(body)['data']['providers'] == [], body[:150])
    flat = [name for name in ('db', 'forms', 'install', 'options', 'plugin_data') if (target / name).exists()]
    check('installation and requests leave no flat data directories', not flat, flat)
finally:
    stop(proc)

# ---------- 夹具二：存量部署（db 在、lock 缺）不进向导 ----------
PORT = args.port + 1
(target / 'install.lock').unlink()
write_config(target, PORT)
proc = boot(target)
try:
    wait_up(proc, PORT, target)
    st, _, body = smoke.request(PORT, 'GET', '/admin/login')
    check('existing db skips wizard', st in (200, 404) and 'xAdmin 安装'.encode() not in body, 'status=%d' % st)
    st, hd, _ = smoke.request(PORT, 'POST', '/admin/login',
                              {'username': ADMIN, 'password': chash})
    check('existing deployment logs in normally', st == 200 and 'Set-Cookie' in hd, 'status=%d' % st)
finally:
    stop(proc)
    workspace.cleanup()
print('=' * 60)
print('RESULT: %d pass / %d fail' % (ok, fail))
sys.exit(1 if fail else 0)
