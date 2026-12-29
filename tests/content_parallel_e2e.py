"""Mixed projection read/write regression. XADMIN_BENCH_ROWS=1000000 for a larger local run."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import json
import os
import sqlite3
import time
from mainline_recovery_e2e import server, spare_port
from smoke import USER, PASSWORD, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port)
    # Pause only the disposable host at specific points in preview, activation and read paths.
    def pause_at(header, marker, name):
        path = site / 'modules' / header
        hold, entered = site / f'hold-{name}', site / f'entered-{name}'
        pause = f"""if (xrtFileExists("{hold.as_posix()}")) {{
            xrtFileWriteAtomic("{entered.as_posix()}", (xbytesview){{(cbytes)"1", 1}});
            for (int i=0; i<2000 && xrtFileExists("{hold.as_posix()}"); i++) xrtSleep(10);
        }}
        """
        code = path.read_text(encoding='utf8')
        assert code.count(marker) == 1
        path.write_text(code.replace(marker, pause + marker), encoding='utf8')
        return hold, entered

    def wait_for(path):
        deadline = time.monotonic() + 15
        while not path.exists():
            assert time.monotonic() < deadline, path
            time.sleep(.01)

    preview, assembling = pause_at('content_native_packs.h', 'xroot root = path ? xrtRootOpen(path) : NULL;', 'preview')
    snapshot, copying = pause_at('plugin_content_activation.h', 'if (ok && !xrtDirCopy(inst->rootPath, path, true))', 'copy')
    compiler, compiling = pause_at('plugin_host.h', 'const xvalue* build = ValueGet(inst->manifest, "build");', 'compile')
    reader, reading = pause_at('protocol.h', 'proc(req->raw->server, req->raw->host, req, req, snapshot);', 'read')
    rows = int(os.getenv('XADMIN_BENCH_ROWS','10000'))
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def call(path, data=None, ok=True):
            status, _, body = request(port, 'GET' if data is None else 'POST', path, data, cookie if data is not None else None)
            value = json.loads(body)
            assert status == 200 and value['result'] is ok, (path, body[:250])
            return value

        # A concurrent edit must neither block on package files nor change the in-flight preview.
        spec = dict(xid='qa.preview', title='Preview', fields=[dict(name='title', type='text')],
                    capabilities=[dict(key='content.tag')])
        options = '/admin/content/pack/options'
        advisor = '/admin/content/advisor'
        with ThreadPoolExecutor(max_workers=1) as pool:
            preview.touch()
            pending = pool.submit(call, advisor, spec)
            try:
                wait_for(assembling)
                call(options, dict(packId='content.tag', options=dict(maxDetailTags='invalid')))
                assert not pending.done()
            finally:
                preview.unlink()
            assert pending.result()['data']['status'] == 'ok'
        assert call(advisor, spec)['data']['status'] == 'error'
        call(options, dict(packId='content.tag', options={}))
        assert call(advisor, spec)['data']['status'] == 'ok'
        models = ['qa.counts', 'qa.labels']
        for xid, packs in zip(models + ['qa.guarded'], [('like','comment','view-stat'), ('tag','topic'), ('access','comment')]):
            call('/admin/content/save', dict(xid=xid, title='Items', pages={'readerPoolSize':2}, fields=[dict(name='title',type='text')],
                                             capabilities=[dict(key='content.' + p) for p in packs]))
            call('/admin/content/generate', dict(xid=xid))
            text = (site / 'plugin' / xid / 'generated/model.inc').read_text('utf8')
            for macro in ['LIST','DETAIL']:
                assert '#define CONTENT_PARALLEL_' + macro + (' 0' if 'access' in packs else ' 1') in text
            if 'access' in packs:
                continue
            call('/admin/plugin/enable', dict(name=xid))
            with closing(sqlite3.connect(site / 'data/db/plugin' / xid / 'plugin.db')) as db, db:
                db.execute("WITH RECURSIVE seq(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM seq WHERE i<?) "
                           "INSERT INTO content_item(title,status,create_time,update_time,publish_time) "
                           "SELECT 'row '||i,1,64000000000000,64000000000000,64000000000000 FROM seq", (rows,))

        def stats_for(xid):
            code, _, raw = request(port, 'GET', '/admin/api/plugin/' + xid + '/reader-stats', cookie=cookie)
            assert code == 200
            return json.loads(raw)

        for xid in models:
            assert not json.loads(request(port, 'GET', '/api/plugin/' + xid + '/detail?id=0')[2])['result']
            assert stats_for(xid)['borrowed'] == 0

        def exercise(i):
            xid = models[i % 2]
            api = '/api/plugin/' + xid
            start = time.perf_counter()
            if i % 9 == 0:
                call('/admin/api/plugin/' + xid + '/save', dict(data=dict(title='extra ' + str(i),status=1)))
            elif i % 3 == 0:
                value = call(api + '/list?limit=5&cursor=start&sortBy=id')
                assert len(value['data']) == 5 and value['hasMore']
                value = call(api + '/list?limit=5&cursor=' + value['nextCursor'] + '&sortBy=id')
                assert len(value['data']) == 5
            else:
                item = call(api + '/detail?id=' + str(i+1))['data']
                assert item['title'] == 'row ' + str(i+1)
                assert ('tagIds' if xid == models[1] else 'likeCount') in item, item.keys()
            return (time.perf_counter()-start)*1000

        with ThreadPoolExecutor(max_workers=8) as pool:
            elapsed = sorted(pool.map(exercise, range(108)))
        for xid in models:
            stats = stats_for(xid)
            assert stats['poolSize'] == 2 and stats['active'] == 0 and stats['borrowed'] >= 40, stats
            assert 1 <= stats['peak'] <= 2 and stats['waitMs'] >= 0
            with closing(sqlite3.connect(site / 'data/db/plugin' / xid / 'plugin.db')) as db:
                assert db.execute('SELECT count(*) FROM content_item').fetchone() == (rows+6,)
        # Reuse the same two readers while other responses serialize large, distinct rows.
        titles = {i: str(i) * 65536 for i in range(1, 9)}
        with closing(sqlite3.connect(site / 'data/db/plugin' / models[0] / 'plugin.db')) as db, db:
            db.executemany("UPDATE content_item SET title=? WHERE id=?", [(v, k) for k, v in titles.items()])

        def large(i):
            item = call(f'/api/plugin/{models[0]}/detail?id={i}')['data']
            assert item['id'] == i and item['title'] == item['data']['title'] == titles[i]

        with ThreadPoolExecutor(max_workers=8) as pool:
            list(pool.map(large, list(titles) * 4))
        assert stats_for(models[0])['active'] == 0
        xid = models[0]
        plugin = {'name': xid}
        with ThreadPoolExecutor(max_workers=2) as pool:
            snapshot.touch()
            failed = pool.submit(call, '/admin/plugin/reload', plugin, False)
            try:
                wait_for(copying)
                large(1)
                call('/admin/content/generate', {'xid': xid}, ok=False)
                assert not failed.done()
                # Remove the source after reading the manifest, before the directory copy.
                package = site / 'plugin' / xid
                moved = package.rename(site / 'offline-package')
            finally:
                snapshot.unlink()
            try:
                failed.result(timeout=10)
                large(1)
            finally:
                moved.rename(package)
            compiler.touch()
            reload = pool.submit(call, '/admin/plugin/reload', plugin, False)
            try:
                wait_for(compiling)
                large(1)  # The old generation still serves requests.
                for action in ('disable', 'reload', 'enable'):
                    call('/admin/plugin/' + action, plugin, ok=False)
                call('/admin/content/generate', {'xid': xid}, ok=False)
                for scope in ('host', 'server', 'xs'):
                    blocked = call('/admin/tool/reload/' + scope, {}, ok=False)
                    assert not blocked['data']['queued'] and ('reloadCount' in blocked['data']) == (scope != 'host')
                assert not reload.done()
                reader.touch()
                pinned = pool.submit(large, 2)
                wait_for(reading)
                compiler.unlink()
                reload.result(timeout=15)
                assert not pinned.done()
            finally:
                compiler.unlink(missing_ok=True)
                reader.unlink(missing_ok=True)
            pinned.result()
        call('/admin/plugin/reload?name=' + xid, {})
        large(3)
        print('PASS live reads during snapshot and compilation, failed copy, conflicting operations, pinned reader and retry')
        print(f'PASS two models, {rows} rows each, 8 clients, mixed operations p50 {elapsed[54]:.1f} ms p95 {elapsed[102]:.1f} ms')

    # Force the accept loop and all HTTP callbacks onto one network worker.
    config = site / 'xs.json'
    settings = json.loads(config.read_bytes())
    settings['engine'] = {'workers': 1}
    config.write_text(json.dumps(settings), encoding='utf8')
    jobs = site / 'src/net/plugin_async.c'
    jobs.write_text(jobs.read_text('utf8').replace('#define PLUGIN_ASYNC_MAX 16', '#define PLUGIN_ASYNC_MAX 1'), 'utf8')
    with server(site, port), ThreadPoolExecutor(max_workers=1) as pool:
        _, headers, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]
        for action, name, other in [('enable', 'qa.guarded', xid), ('reload', xid, 'qa.guarded')]:
            compiling.unlink(missing_ok=True)
            compiler.touch()
            pending = pool.submit(call, '/admin/plugin/' + action, {'name': name})
            try:
                wait_for(compiling)
                exercise(11)
                blocked = call('/admin/plugin/reload', {'name': other}, ok=False)
                assert '暂时无法编译' in blocked['message'] and not pending.done(), blocked
            finally:
                compiler.unlink()
            pending.result(timeout=15)
            large(6)
        print('PASS single-worker reads, bounded compile queue and retry')


if __name__ == '__main__':
    main()
