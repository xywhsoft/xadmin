"""Exercise the file manager against a disposable root with the UI's JSON flags."""
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime
import json
import os
import time
from tempfile import TemporaryDirectory
from unittest.mock import patch

from mainline_recovery_e2e import server, spare_port
from probe_sched import login
from smoke import fixture, request


def exercise(site, port):
    root = site / 'temp' / 'files'
    source = root / 'source'
    source.mkdir(parents=True)
    (source / 'marker').write_bytes(b'filemanager-fixture')
    config = dict(rootPath=str(root), toolPath=str(site / 'temp'))
    (site / 'plugin/filemanager/config.defaults.json').write_text(json.dumps(config), encoding='utf-8')
    # Pause enumeration in the disposable plugin after it has opened the directory.
    hold, entered = site / 'hold-list', site / 'entered-list'
    plugin = site / 'plugin/filemanager/main.c'
    code = plugin.read_text(encoding='utf8')
    marker = 'xdir dir = xrtDirOpen(path, XDIR_STAT);'
    assert code.count(marker) == 1
    plugin.write_text(code.replace(marker, marker + f"""
    if (dir && xrtFileExists("{hold.as_posix()}")) {{
        xrtFileWriteAtomic("{entered.as_posix()}", (xbytesview){{(cbytes)"1", 1}});
        for (int i=0; i<1000 && xrtFileExists("{hold.as_posix()}"); i++) xrtSleep(10);
    }}"""), encoding='utf8')
    with server(site, port):
        cookie = login(port)

        def api(action, payload=None):
            path = action if action.startswith('/') else '/admin/api/plugin/filemanager/' + action
            status, _, raw = request(port, 'GET' if payload is None else 'POST', path, payload, cookie)
            data = json.loads(raw)
            assert status == 200 or (status in (400, 500) and data['result'] is False), (path, status, data)
            return data

        if not (api('/admin/plugin/settings', dict(name='filemanager', config=config))['result'] and
                api('/admin/plugin/enable', dict(name='filemanager'))['result'] and
                api('content?path=source/marker')['content'] == 'filemanager-fixture'):
            raise RuntimeError('File manager fixture root was not activated')

        with ThreadPoolExecutor(2) as pool:
            hold.touch()
            pending = pool.submit(api, 'list?path=source')
            try:
                deadline = time.monotonic() + 4
                while not entered.exists():
                    assert time.monotonic() < deadline and not pending.done()
                    time.sleep(.01)
                assert api('content?path=source/marker')['content'] == 'filemanager-fixture'
                for action in ('disable', 'reload', 'settings'):
                    assert not api('/admin/plugin/' + action, dict(name='filemanager', config=config))['result']
                assert not pending.done()
                write = pool.submit(api, 'create', dict(folderPath='source', fileName='later', isfile=True))
                time.sleep(.1)
                assert not write.done() and not (source / 'later').exists()
            finally:
                hold.unlink()
            assert pending.result()['count'] == 1 and write.result()['result']
            assert (source / 'later').is_file()
        assert api('/admin/plugin/reload', dict(name='filemanager'))['result']
        print('PASS unrelated reads and plugin lifetime during directory enumeration')

        def create(name, flag):
            return api('create', dict(folderPath='source', fileName=name, isfile=flag))['result']

        for i, flag in enumerate((1, '1', True, 0, '0', False)):
            name = f'item{i}'
            assert create(name, flag)
            item = source / name
            assert item.is_file() if i < 3 else item.is_dir()
            assert not create('marker', flag)
            assert (source / 'marker').read_bytes() == b'filemanager-fixture'
        with ThreadPoolExecutor(4) as pool:
            assert sum(pool.map(lambda _: create('same.txt', 1), range(12))) == 1
        assert (source / 'same.txt').read_bytes() == b''
        print('PASS file and folder flags, exclusive creation and concurrent duplicate names')

        # The last block is partial and the file exceeds the dynamic response buffer.
        image = source / 'sample.png'
        data = bytes(range(256)) * (128 * 1024) + b'end'
        image.write_bytes(data)
        for route in ('image', 'download'):
            url = '/admin/api/plugin/filemanager/' + route + '?path=source/'
            assert request(port, 'GET', url + 'absent', cookie=cookie)[0] == 404
            for name, expected in [('same.txt', b''), ('marker', b'filemanager-fixture'), (image.name, data)]:
                for method in ('HEAD', 'GET'):
                    status, headers, body = request(port, method, url + name, cookie=cookie)
                    assert status == 200 and int(headers['Content-Length']) == len(expected)
                    assert body == (expected if method == 'GET' else b'')
                    assert headers['Content-Type'] == ('image/png' if name == image.name else 'application/octet-stream')
                    if route == 'download':
                        assert headers['Content-Disposition'] == f'attachment; filename="{name}"'
                    else:
                        assert headers['Cache-Control'] == 'max-age=86400'
        del data, expected, body
        image.unlink()
        print('PASS download and preview headers, HEAD and complete streamed files')

        original = source / '.config'
        original.write_bytes(b'short')
        os.link(original, source / '文件.tar.gz')
        original.write_bytes(b'updated' * 123)
        listing = api('list?path=source')
        entries = {r['name']: r for r in listing['data']}
        assert listing['count'] == len(entries) == len(list(source.iterdir()))
        assert [r['id'] for r in listing['data']] == list(range(listing['count']))
        assert entries['.config']['ext'] == '' and entries['文件.tar.gz']['ext'] == 'gz'
        assert entries['.config']['size'] == entries['文件.tar.gz']['size'] == 861
        assert entries['.config']['time'] == entries['文件.tar.gz']['time']
        assert entries['item3']['isdir'] and not api('list?path=source/item3')['data']
        assert not api('list?path=source/missing')['result']
        print('PASS directory metadata, hard links, empty and missing paths')

        batch = root / 'batch'
        batch.mkdir()
        expected = {}
        for i in range(128):
            item = batch / f'条目 & {i:03}.txt'
            item.write_bytes(b'x' * i)
            ns = 1700000000000000000 + i * 10000000
            os.utime(item, ns=(ns, ns))
            expected[item.name] = (i, datetime.fromtimestamp(ns // 10**9).strftime('%Y-%m-%d %H:%M:%S'))
        listing = api('list?path=batch')
        assert listing['count'] == len(listing['data']) == len(expected)
        for i, row in enumerate(listing['data']):
            assert row['id'] == i and row['ext'] == 'txt'
            assert expected.pop(row['name']) == (row['size'], row['time'])
        assert not expected

        path = 'source/same.txt'
        for text in ('\n开头\r\nA\0B & </textarea> 末尾\0', '\0\0', ''):
            assert api('save', dict(path=path, content=text))['result']
            assert (root / path).read_bytes() == text.encode()
            assert api('content?path=' + path)['content'] == text
        (root / path).write_bytes(b'not UTF-8\xff')
        assert not api('content?path=' + path)['result']
        assert not api('save', dict(path=path, content=None))['result']
        assert (root / path).read_bytes() == b'not UTF-8\xff'
        print('PASS editor byte lengths, empty file and non-text errors')

        target = root / 'target'
        target.mkdir()
        assert not create('new\0suffix', 1) and not (source / 'new').exists()
        assert not api('create', dict(folderPath='source\0suffix', fileName='new', isfile=1))['result']
        assert not (source / 'new').exists()
        assert not api('save', dict(path='source/marker\0suffix', content='changed'))['result']
        assert not api('copy', dict(targetPath='target\0suffix', items=[dict(sourcePath='source/marker')]))['result']
        assert not api('copy', dict(targetPath='target', items=[
            dict(sourcePath='source/marker\0suffix'), dict(sourcePath='source/item0')]))['result']
        assert [f.name for f in target.iterdir()] == ['item0']
        assert not api('delete', dict(folderPath='source\0suffix', items=[dict(name='marker')]))['result']
        assert not api('delete', dict(folderPath='source', items=[dict(name='marker\0suffix'), dict(name='item0')]))['result']
        assert not (source / 'item0').exists() and (source / 'marker').read_bytes() == b'filemanager-fixture'
        (target / 'item0').unlink()
        print('PASS complete path fields and independent valid batch items')

        (source / 'item3/child').write_bytes(b'child')
        directory = dict(sourcePath='source/item3', isdir=1)
        entry = dict(sourcePath='source/marker', isdir=0)
        assert api('copy', dict(targetPath='target', isCut=0, items=[directory, entry]))['result']
        assert (target / 'item3/child').read_bytes() == b'child' and (source / 'item3/child').exists()
        assert (target / 'marker').read_bytes() == (source / 'marker').read_bytes()
        if os.name == 'nt':
            with (target / 'marker').open('rb'):
                assert not api('delete', dict(folderPath='target', items=[dict(name='marker', isdir=0)]))['result']
        assert api('delete', dict(folderPath='target', items=[
            dict(name='item3', isdir=1), dict(name='marker', isdir='0')]))['result']
        assert not list(target.iterdir())
        missing = dict(sourcePath='source/absent', isdir=0)
        assert not api('copy', dict(targetPath='target', isCut=1, items=[entry, missing, directory]))['result']
        assert (target / 'marker').read_bytes() == b'filemanager-fixture' and not (source / 'marker').exists()
        assert (target / 'item3/child').read_bytes() == b'child' and not (source / 'item3').exists()
        assert not api('delete', dict(folderPath='target', items=[None, dict(name='item3', isdir=True)]))['result']
        assert not (target / 'item3').exists()
        print('PASS mixed file/directory copy, cut, delete and partial failures')


if __name__ == '__main__':
    with TemporaryDirectory(prefix='xadmin-files-') as base, patch.dict(os.environ, XADMIN_TEST_RUNTIME_ROOT=base):
        port = spare_port()
        exercise(fixture(port), port)
