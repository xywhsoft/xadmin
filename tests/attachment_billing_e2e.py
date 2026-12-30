"""Attachment cash authority, atomic payouts and recovery; disposable fixtures only."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, contextmanager
import hashlib
import json
import os
import shutil
import sqlite3
import subprocess
import time
from smoke import DEFAULT_EXECUTABLE, ROOT, USER, PASSWORD, client_hash, fixture, request
from probe_attachment import multipart
from write_regression import without_audit


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--port', type=int, default=19360)
    args = parser.parse_args()
    original = hashlib.sha256((ROOT / 'data/db/main.db').read_bytes()).digest()
    target = fixture(args.port)
    shutil.copytree(ROOT / 'tests/plugins/billing-sdk', target / 'plugin/billing-sdk')
    # Force a real SQLITE_TOOBIG during filename binding, without limiting the audit log or other requests.
    route = target / 'route_http/attachment.h'
    code = route.read_text(encoding='utf8')
    call_upload = 'Attachment_HandleUpload(objReq, objResp, objSession, 1);'
    assert code.count(call_upload) == 1
    route.write_text(code.replace(call_upload, f'''
        int prior = sqlite3_limit(G_DB, SQLITE_LIMIT_LENGTH, XA_QueryInteger(objReq, "smallLimit") ? 512 : -1);
        {call_upload}
        sqlite3_limit(G_DB, SQLITE_LIMIT_LENGTH, prior);
    '''), encoding='utf8')
    main_db = target / 'data/db/main.db'
    wallet_db = target / 'data/db/plugin/billing/plugin.db'
    origin = f'http://127.0.0.1:{args.port}'
    (target / 'data/db/identity.json').write_text(json.dumps({'public_origin': origin}))
    log = target / 'attachment-billing.log'

    def sql(path, statement, params=()):
        with closing(sqlite3.connect(path)) as db:
            rows = db.execute(statement, params).fetchall()
            db.commit()
            return rows

    def launch():
        with log.open('ab') as output:
            return subprocess.Popen([str(DEFAULT_EXECUTABLE), str(target / 'xs.json')], cwd=ROOT,
                stdout=output, stderr=subprocess.STDOUT,
                creationflags=subprocess.CREATE_NO_WINDOW if os.name == 'nt' else 0)

    def ready():
        for _ in range(100):
            if process.poll() is not None:
                raise RuntimeError(log.read_text(errors='replace')[-2000:])
            try:
                if request(args.port, 'GET', '/admin/login')[0] == 200:
                    return
            except OSError:
                pass
            time.sleep(.2)
        raise RuntimeError('server readiness timeout')

    def call(method, path, data=None, cookie=None, headers=None, status=200):
        actual, response_headers, raw = request(args.port, method, path, data, cookie, headers)
        assert actual == status, (path, actual, raw)
        return json.loads(raw), response_headers

    def login():
        result, headers = call('POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
        assert result['result']
        return headers['Set-Cookie'].split(';')[0]

    def manage(action, name):
        result, _ = call('POST', '/admin/plugin/' + action, {'name': name}, cookie=admin)
        assert result['result'], result

    def asset(xid, price=100, seller_id=None):
        file = target / 'data/uploads' / (xid + '.txt')
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_bytes(b'paid attachment fixture')
        sql(main_db, 'INSERT INTO attachment(xid,filename,ext,mime,path,size,uploaderId,uploaderType,accessType,price,priceType) '
            'VALUES(?,?,?,?,?,?,?,2,2,?,0)', (xid, file.name, 'txt', 'text/plain', file.name, file.stat().st_size,
                                          seller if seller_id is None else seller_id, price))

    def buy(xid, status=200):
        result, _ = call('POST', '/api/v1/attachment/purchase', {'xid': xid}, headers=bearer, status=status)
        assert result['result'] is (status == 200), result
        return result

    def balances():
        return sql(wallet_db, 'SELECT member_id,cash,reserved FROM account ORDER BY member_id')

    def legacy():
        return sql(main_db, 'SELECT id,balance FROM member WHERE id IN (?,?) ORDER BY id', (buyer, seller))

    def while_writing(statement, action):
        with closing(sqlite3.connect(main_db)) as writer, ThreadPoolExecutor(1) as pool:
            with writer:
                writer.execute(statement)
                result = pool.submit(action)
                time.sleep(.2)
                assert not result.done()
            return result.result()

    def stale_quotes(managed):
        before = balances() if managed else legacy()
        for i, change in enumerate(('isDelete=1', 'accessType=0', 'price=1', 'priceType=1', 'uploaderType=1')):
            xid = f'quote-{int(managed)}-{i}'
            asset(xid)
            while_writing(f"UPDATE attachment SET {change} WHERE xid='{xid}'",
                          lambda: buy(xid, 503 if i == 0 else 409))
            assert not sql(main_db, 'SELECT 1 FROM attachmentOrder WHERE attachmentXid=?', (xid,))
            assert sql(main_db, 'SELECT salesCount FROM attachment WHERE xid=?', (xid,)) == [(0,)]
        assert (balances() if managed else legacy()) == before
        if managed:
            assert not sql(wallet_db, 'SELECT 1 FROM cash_payment')

    def member_balances(managed, expected):
        page, _ = call('GET', '/admin/member/user?search=attachment%25', cookie=admin)
        assert page['count'] == len(page['data']) == 2
        for row in page['data']:
            micros = expected[row['id']] if expected else None
            assert row['balance_managed'] is managed and row['balance_available'] is (micros is not None)
            assert row['balance_micros'] == micros and row['balance'] == (micros // 10000 if micros is not None else None)

    def account():
        return call('GET', '/api/v1/billing/account', headers=bearer)[0]['data']

    def mutate(path, data):
        result, _ = call('POST', '/admin/billing/' + path, data, cookie=admin, headers=admin_headers)
        assert result['code'] == 0, result

    @contextmanager
    def fail(path, table, event='INSERT', ignore=False):
        action = 'IGNORE' if ignore else "ABORT,'injected failure'"
        sql(path, f'CREATE TRIGGER payment_failure BEFORE {event} ON {table} BEGIN SELECT RAISE({action}); END')
        try:
            yield
        finally:
            sql(path, 'DROP TRIGGER payment_failure')

    # Pre-index installations can already have duplicate order history.
    sql(main_db, "INSERT INTO attachmentOrder(attachmentXid,memberId) VALUES('old',98),('old',98)")
    process = launch()
    try:
        ready()
        assert sql(main_db, "SELECT COUNT(*) FROM attachmentOrder WHERE attachmentXid='old' AND memberId=98") == [(2,)]
        assert [r[2] for r in sql(main_db, 'PRAGMA index_info(idx_attachment_order_item)')] == ['attachmentXid', 'memberId']
        assert [r[2] for r in sql(main_db, 'PRAGMA index_info(idx_attachment_usage)')] == ['uploaderId', 'uploaderType', 'size']
        assert sql(main_db, "SELECT partial FROM pragma_index_list('attachment') WHERE name='idx_attachment_active'") == [(1,)]
        assert [r[2] for r in sql(main_db, 'PRAGMA index_info(idx_attachment_groups)')] == ['modelName', 'ext', 'size']
        admin = login()
        stats = '/admin/attachment/stats'
        assert call('GET', stats, cookie=admin)[0]['data'] == {
            'total': {'count': 0, 'size': 0, 'sizeText': '0 B'}, 'byModel': [], 'byExt': []}
        mime, upload = multipart({}, 'file', '文' * 185 + '.zip', b'test')
        result, _ = call('POST', '/admin/attachment/upload?smallLimit=1', upload, admin, {'Content-Type': mime})
        assert not result['result'] and result['message'] == 'Failed to save record', result
        assert sql(main_db, 'SELECT COUNT(*) FROM attachment') == [(0,)]
        assert not list((target / 'data/uploads').rglob('*.zip'))
        sql(main_db, "INSERT INTO attachment(xid,modelName,ext,size,isDelete) VALUES "
                     "('a','one','txt',123,0),('b','','zip',901,0),('c','','txt',2000,1)")
        page = call('GET', '/admin/attachment/list?modelName=one&ext=txt', cookie=admin)[0]
        assert page['count'] == 1 and page['data'][0]['xid'] == 'a'
        summary = call('GET', stats, cookie=admin)[0]['data']
        assert summary['total'] == {'count': 2, 'size': 1024, 'sizeText': '1.00 KB'}
        assert {r['modelName']: r['size'] for r in summary['byModel']} == {'one': 123, '': 901}
        assert [(r['ext'], r['size']) for r in summary['byExt']] == [('zip', 901), ('txt', 123)]
        sql(main_db, "UPDATE attachment SET size=9223372036854775807 WHERE xid='b'")
        assert not call('GET', stats, cookie=admin, status=500)[0]['result']
        mime, upload = multipart({'modelName': 'quota'}, 'file', 'quota.zip', b'test')
        # Neither an overflowing SUM nor a single maximal usage may allow a write.
        sql(main_db, "UPDATE attachment SET uploaderId=(SELECT id FROM user WHERE user=?)", (USER,))
        for extra in (123, 0):
            sql(main_db, "UPDATE attachment SET size=? WHERE xid='a'", (extra,))
            result, _ = call('POST', '/admin/attachment/upload', upload, admin, {'Content-Type': mime})
            assert not result['result'] and not (target / 'data/uploads/quota').exists()
        assert sql(main_db, 'SELECT COUNT(*) FROM attachment') == [(3,)]
        settings = dict(allowHotlink='0', accessType='2', price='90', recordId='1'.zfill(23) + '9')
        mime, upload = multipart(settings, 'file', r'report\"draft.ZIP', b'report')
        upload_path = '/admin/attachment/upload'
        def post_file():
            return call('POST', upload_path, upload, admin, {'Content-Type': mime})[0]

        # Let the competing writer free exactly enough space, then consume it again.
        with without_audit(args.port, main_db, admin, request, upload_path):
            posted = while_writing("UPDATE attachment SET size=100*1048576-6 WHERE xid='b'", post_file)['data']
            sql(main_db, "UPDATE attachment SET size=0 WHERE xid='b'")
            denied = while_writing("UPDATE attachment SET size=100*1048576 WHERE xid='b'", post_file)
            assert not denied['result'] and denied['message'] == 'Storage quota exceeded'
        sql(main_db, "DELETE FROM attachment WHERE xid IN ('a','b','c')")
        assert posted['filename'] == 'report"draft.ZIP' and posted['ext'] == 'zip'
        detail = call('GET', '/admin/attachment/get?xid=' + posted['xid'], cookie=admin)[0]['data']
        assert not detail['allowHotlink'] and (detail['accessType'], detail['price'], detail['recordId']) == (2, 90, 19)
        assert request(args.port, 'GET', posted['url'])[0] == 401
        assert not call('POST', '/admin/attachment/save', dict(xid=posted['xid'], accessType=2**32), admin)[0]['result']
        for invalid in (dict(recordId='9' * 30), dict(accessLevel='2147483648'), dict(price='-1')):
            mime, upload = multipart(invalid, 'file', 'file.zip', b'test')
            assert not call('POST', '/admin/attachment/upload', upload, admin, {'Content-Type': mime})[0]['result']
        assert sql(main_db, 'SELECT accessType FROM attachment') == [(2,)]
        buyer = call('POST', '/api/v1/register', {'username': 'attachment_buyer', 'password': PASSWORD}, status=201)[0]['data']['id']
        seller = call('POST', '/api/v1/register', {'username': 'attachment_seller', 'password': PASSWORD}, status=201)[0]['data']['id']
        tokens = call('POST', '/api/v1/login', {'identifier': 'attachment_buyer', 'password': PASSWORD})[0]['data']
        bearer = {'Authorization': 'Bearer ' + tokens['access_token']}
        sql(main_db, 'UPDATE member SET balance=1000 WHERE id=?', (buyer,))
        sql(main_db, 'UPDATE member SET balance=200 WHERE id=?', (seller,))
        asset('legacy')
        # The editor submits a price in minor units but has no currency field.
        save = '/admin/attachment/save'
        fields = dict(xid='legacy', allowHotlink=True, accessType=2, accessLevel=0, price=100, remark='updated')
        with without_audit(args.port, main_db, admin, request, save):
            result, _ = while_writing("UPDATE attachment SET priceType=7 WHERE xid='legacy'",
                                      lambda: call('POST', save, fields, admin))
        assert result['result']
        for invalid in (None, 'cash', -1, 2**32):
            assert not call('POST', save, dict(fields, priceType=invalid), admin)[0]['result']
        for invalid in (dict(price=1.5), dict(price='100'), dict(price=None), dict(accessType='2'),
                        dict(accessLevel=2.5), dict(allowHotlink=1), dict(allowHotlink=None)):
            assert not call('POST', save, dict(fields, **invalid, remark='bad'), admin)[0]['result']
        assert sql(main_db, "SELECT price,priceType,accessType,accessLevel,allowHotlink,remark FROM attachment "
                            "WHERE xid='legacy'") == [(100, 7, 2, 0, 1, 'updated')]
        before = legacy()
        result, _ = call('POST', '/api/v1/attachment/purchase', {'xid': 'legacy'}, headers=bearer)
        assert not result['result'] and result['message'] == 'Currency type not supported' and legacy() == before
        note = '备注\0tail'
        assert call('POST', save, dict(fields, priceType=0, remark=note), admin)[0]['result']
        # No truncated selector may edit or purchase the existing item.
        partial = 'legacy\0other'
        assert not call('POST', save, dict(fields, xid=partial, price=1), admin)[0]['result']
        assert not call('POST', save, dict(fields, remark={}), admin)[0]['result']
        detail = call('GET', '/admin/attachment/get?xid=legacy', cookie=admin)[0]['data']
        assert detail['remark'] == note and detail['price'] == 100
        assert not call('POST', '/api/v1/attachment/purchase', {'xid': partial}, headers=bearer)[0]['result']
        assert legacy() == before and not sql(main_db, "SELECT 1 FROM attachmentOrder WHERE attachmentXid='legacy'")
        assert sql(main_db, "SELECT salesCount FROM attachment WHERE xid='legacy'") == [(0,)]
        for table, event in (('attachmentOrder', 'INSERT'), ('attachment', 'UPDATE')):
            for ignore in (False, True):
                before = legacy()
                with fail(main_db, table, event, ignore):
                    buy('legacy', 503)
                assert legacy() == before and sql(main_db, "SELECT count(*) FROM attachmentOrder WHERE attachmentXid='legacy'") == [(0,)]
        while_writing("UPDATE attachment SET remark='unchanged price' WHERE xid='legacy'", lambda: buy('legacy'))
        for price in (100, 0, 1000, 100):
            sql(main_db, "UPDATE attachment SET price=? WHERE xid='legacy'", (price,))
            buy('legacy')
        (income,), = sql(main_db, "SELECT sellerIncome FROM attachmentOrder WHERE attachmentXid='legacy'")
        assert legacy() == [(buyer, 900), (seller, 200 + income)]
        assert sql(main_db, "SELECT salesCount FROM attachment WHERE xid='legacy'") == [(1,)]
        seller_token = call('POST', '/api/v1/login', {'identifier': 'attachment_seller', 'password': PASSWORD})[0]['data']
        seller_auth = {'Authorization': 'Bearer ' + seller_token['access_token']}
        for path, owner, other, field in [('my', seller_auth, bearer, 'createTime'),
                                          ('purchased', bearer, seller_auth, 'purchaseTime')]:
            url = '/api/v1/attachment/' + path
            page = call('GET', url, headers=owner)[0]
            assert page['count'] == 1 and len(page['data']) == 1
            row = page['data'][0]
            assert row['xid'] == 'legacy' and row['price'] == 100 and field in row
            assert row['url'] == '/attachment?xid=legacy'
            assert call('GET', url, headers=other)[0]['count'] == 0
            empty = call('GET', url + '?page=21474838&limit=100', headers=owner)[0]
            assert empty['count'] == 1 and not empty['data']
        # Commit a real order after the initial lookup but before the debit takes its lock.
        asset('external')
        before = legacy()
        while_writing(f"INSERT INTO attachmentOrder(attachmentXid,memberId) VALUES('external',{buyer})",
                      lambda: buy('external'))
        assert legacy() == before
        assert sql(main_db, "SELECT count(*) FROM attachmentOrder WHERE attachmentXid='external'") == [(1,)]
        assert sql(main_db, "SELECT salesCount FROM attachment WHERE xid='external'") == [(0,)]
        print('PASS legacy debit, seller payout, order and sales roll back together; duplicate purchase')

        # The provider marker commits while a legacy write waits on another connection.
        asset('cutover')
        before = legacy()
        path = '/admin/member/user/balance'
        sql(main_db, 'CREATE TABLE xadmin_balance_provider(id INTEGER PRIMARY KEY CHECK(id=1),service_name TEXT NOT NULL)')
        marker = "INSERT INTO xadmin_balance_provider VALUES(1,'xadmin.billing')"
        with without_audit(args.port, main_db, admin, request, path):
            result, _ = while_writing(marker, lambda: call('POST', path, dict(id=buyer, amount=50, type=1), admin))
            assert not result['result'] and legacy() == before
            assert not sql(main_db, 'SELECT 1 FROM memberBalanceLog WHERE memberId=?', (buyer,))
        sql(main_db, 'DELETE FROM xadmin_balance_provider')
        while_writing(marker, lambda: buy('cutover', 503))
        assert legacy() == before and not sql(main_db, "SELECT 1 FROM attachmentOrder WHERE attachmentXid='cutover'")
        assert sql(main_db, "SELECT salesCount FROM attachment WHERE xid='cutover'") == [(0,)]
        sql(main_db, 'DROP TABLE xadmin_balance_provider')
        print('PASS queued adjustments and purchases reject legacy writes after wallet cutover')
        stale_quotes(False)

        member_balances(False, {owner: cents * 10000 for owner, cents in legacy()})
        manage('enable', 'billing')
        manage('enable', 'billing-sdk')
        state = call('GET', '/admin/billing/state', cookie=admin)[0]['data']
        admin_headers = {'X-CSRF-Token': state['csrf_token'], 'Origin': origin}
        old_legacy = legacy()
        asset('wallet')
        before = balances()
        # An imported order has no wallet receipt. An unreadable order table must not start another payment.
        sql(main_db, 'ALTER TABLE attachmentOrder RENAME TO unavailable_orders')
        try:
            assert request(args.port, 'GET', '/attachment?xid=legacy', extra_headers=bearer)[0] == 503
            buy('legacy', 503)
            assert balances() == before and not sql(wallet_db, 'SELECT 1 FROM cash_payment')
        finally:
            sql(main_db, 'ALTER TABLE unavailable_orders RENAME TO attachmentOrder')
        assert buy('legacy')['message'] == 'Already purchased'
        stale_quotes(True)
        while_writing("UPDATE attachment SET remark='unchanged price' WHERE xid='wallet'", lambda: buy('wallet'))
        after = balances()
        member_balances(True, {owner: cash for owner, cash, _ in after})
        assert next(r[1] for r in before if r[0] == buyer) - next(r[1] for r in after if r[0] == buyer) == 1000000
        assert next(r[1] for r in after if r[0] == seller) - next(r[1] for r in before if r[0] == seller) == income * 10000
        buy('wallet')
        assert balances() == after and legacy() == old_legacy
        assert sql(main_db, "SELECT count(*) FROM attachmentOrder WHERE attachmentXid='wallet'") == [(1,)]
        print('PASS canonical wallet debit/payout in micro-units, unchanged legacy balances, one order')

        # A failed payout or ledger/receipt insert must roll back the buyer too.
        for table, event in (('ledger', 'INSERT'), ('cash_payment', 'INSERT'), ('account', 'UPDATE')):
            asset('atomic-' + table)
            for ignore in (False, True):
                before = balances()
                with fail(wallet_db, table, event, ignore):
                    buy('atomic-' + table, 402 if table == 'account' and ignore else 503)
                assert balances() == before
                assert sql(main_db, 'SELECT count(*) FROM attachmentOrder WHERE attachmentXid=?', ('atomic-' + table,)) == [(0,)]
        print('PASS wallet failure injection leaves no partial debit, payout or order')

        # Usage credit and cash reservations cannot be spent on attachments.
        mutate('grant', {'member_id': buyer, 'amount_micros': 50000000, 'expires_at': 0, 'operation_id': 'credit.attachments', 'reason': 'test'})
        cash = account()['cash_micros']
        call('POST', '/__test/billing', {'action': 'reserve', 'request_id': 'hold.cash', 'amount': cash + 50000000}, headers=bearer)
        asset('insufficient')
        buy('insufficient', 402)
        assert account()['cash_micros'] == cash and account()['credit_micros'] == 50000000
        sql(wallet_db, "UPDATE reservation SET expires_at=1 WHERE request_id='hold.cash'")
        before = balances()
        with fail(wallet_db, 'reservation', 'UPDATE', ignore=True):
            buy('insufficient', 503)
        assert balances() == before
        buy('insufficient')
        buy('insufficient')
        assert sql(wallet_db, "SELECT state FROM reservation WHERE request_id='hold.cash'") == [('released',)]
        wallet = account()
        assert wallet['cash_micros'] == cash - 1000000 and wallet['credit_micros'] == 50000000
        assert wallet['cash_reserved_micros'] == wallet['credit_reserved_micros'] == 0
        asset('too-expensive', 100000)
        buy('too-expensive', 402)
        assert legacy() == old_legacy
        print('PASS reserved cash and usage credit cannot fund attachment purchases')

        # Persist payment, fail the host order, change the price, then restart.
        asset('recovery')
        before = balances()
        with fail(main_db, 'attachmentOrder'):
            buy('recovery', 503)
            paid = balances()
            buy('recovery', 503)
            assert balances() == paid and paid != before
        assert sql(main_db, "SELECT salesCount FROM attachment WHERE xid='recovery'") == [(0,)]
        sql(main_db, "UPDATE attachment SET price=999,uploaderId=0,uploaderType=1 WHERE xid='recovery'")
        asset('public', 0)
        sql(main_db, "UPDATE attachment SET accessType=0 WHERE xid='public'")
        public = '/attachment?xid=public'
        assert request(args.port, 'GET', public)[2] == b'paid attachment fixture'
        assert sql(main_db, "SELECT downloadCount FROM attachment WHERE xid='public'") == [(0,)]
        long_name = 'x' * 550 + '.zip'
        for name, quoted in [('report"draft.zip', r'report\"draft.zip'), (long_name, long_name),
                             ('x' * 1100 + '.zip', 'file')]:
            sql(main_db, "UPDATE attachment SET filename=?,ext='zip',mime='application/zip' WHERE xid='public'", (name,))
            status, headers, body = request(args.port, 'GET', public)
            assert status == 200 and body == b'paid attachment fixture'
            assert headers['Content-Disposition'] == f'attachment; filename="{quoted}"'
        assert sql(main_db, "SELECT downloadCount FROM attachment WHERE xid='public'") == [(3,)]
        process.terminate()
        process.wait(timeout=10)
        options = target / 'data/options/attachment.json'
        cfg = json.loads(options.read_text(encoding='utf-8-sig'))
        guest = next(o for group in cfg['classList'] for o in group['options'] if o['name'] == 'allowGuestView')
        guest['value'] = False
        options.write_text(json.dumps(cfg), encoding='utf-8')
        process = launch()
        ready()
        admin = login()
        assert request(args.port, 'GET', public)[0] == 401
        assert request(args.port, 'GET', public, extra_headers=bearer)[2] == b'paid attachment fixture'
        assert request(args.port, 'GET', posted['url'], extra_headers=bearer)[0] == 402
        print('PASS guest visibility respects site settings and keeps paid files restricted')
        # Download alone repairs the interrupted order from the durable receipt.
        status, _, body = request(args.port, 'GET', '/attachment?xid=recovery', extra_headers=bearer)
        assert status == 200 and body == b'paid attachment fixture', (status, body)
        buy('recovery')
        assert balances() == paid and legacy() == old_legacy
        assert sql(main_db, "SELECT price,sellerId,sellerIncome FROM attachmentOrder WHERE attachmentXid='recovery'") == [(100, seller, income)]
        assert sql(main_db, "SELECT salesCount FROM attachment WHERE xid='recovery'") == [(1,)]
        print('PASS persisted payment recovers after restart and price/seller changes without a second charge')

        asset('free', 0)
        buy('free')
        status, _, body = request(args.port, 'GET', '/attachment?xid=free', extra_headers=bearer)
        assert status == 200 and body == b'paid attachment fixture'
        assert balances() == paid
        # Read from the authorized file handle, including when the saved size is stale.
        payload = bytes(range(256)) * 8192
        # The previous response can still hold a read handle on free.txt on Windows.
        file = target / 'data/uploads/free.zip'
        file.write_bytes(payload)
        sql(main_db, "UPDATE attachment SET path='free.zip',filename='free.zip',ext='zip',mime='application/zip' WHERE xid='free'")
        url = '/attachment?xid=free'
        assert request(args.port, 'GET', url)[0] == 401
        status, headers, body = request(args.port, 'GET', url, extra_headers=bearer)
        assert status == 200 and body == payload and int(headers['Content-Length']) == len(payload)
        assert headers['Content-Disposition'] == 'attachment; filename="free.zip"'
        file.unlink()
        assert request(args.port, 'GET', url, extra_headers=bearer)[0] == 404
        assert sql(main_db, "SELECT downloadCount FROM attachment WHERE xid='free'") == [(1,)]
        assert balances() == paid
        print('PASS large paid attachment, correct length, disposition, download count and missing file')
        asset('disabled')
        manage('disable', 'billing')
        member_balances(True, None)
        buy('disabled', 503)
        assert legacy() == old_legacy and balances() == paid
        print('PASS zero-price access and disabled provider refuses stale legacy cash')
    finally:
        process.terminate()
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(timeout=10)
        assert hashlib.sha256((ROOT / 'data/db/main.db').read_bytes()).digest() == original
        print('Fixture:', target, '; server stopped; root database unchanged')


if __name__ == '__main__':
    main()
