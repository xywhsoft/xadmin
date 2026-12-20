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
    rows = int(os.getenv('XADMIN_BENCH_ROWS','10000'))
    with server(site, port):
        _, headers, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = headers['Set-Cookie'].split(';')[0]

        def call(path, data=None):
            status, _, body = request(port, 'GET' if data is None else 'POST', path, data, cookie if data else None)
            value = json.loads(body)
            assert status == 200 and value['result'], (path, body[:250])
            return value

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
        print(f'PASS two models, {rows} rows each, 8 clients, mixed operations p50 {elapsed[54]:.1f} ms p95 {elapsed[102]:.1f} ms')


if __name__ == '__main__':
    main()
