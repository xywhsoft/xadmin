"""Cash-backed reading permissions, including refund and retry on an isolated site."""
from contextlib import closing
import json
import shutil
import sqlite3
from mainline_recovery_e2e import server, spare_port
from smoke import PASSWORD, ROOT, USER, client_hash, fixture, request


def main():
    port = spare_port()
    site = fixture(port)
    shutil.copytree(ROOT / 'tests/plugins/billing-sdk', site / 'plugin/billing-sdk')
    origin = f'http://127.0.0.1:{port}'
    (site / 'data/db/identity.json').write_text(json.dumps({'public_origin': origin}))
    xid = 'qa.paid'
    admin = '/admin/api/plugin/' + xid
    public = '/api/plugin/' + xid
    with server(site, port):
        _, h, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
        cookie = h['Set-Cookie'].split(';')[0]

        def call(path, body=None, who=cookie, headers=None, status=200):
            code, _, raw = request(port, 'GET' if body is None else 'POST', path, body, who, headers)
            assert code == status, (path, code, raw[:600])
            reply = json.loads(raw)
            assert status != 200 or reply.get('result', True), (path, reply)
            return reply

        owner = call('/api/v1/register', {'username': 'paid_reader', 'password': PASSWORD}, None, status=201)['data']['id']
        token = call('/api/v1/login', {'identifier': 'paid_reader', 'password': PASSWORD}, None)['data']['access_token']
        bearer = {'Authorization': 'Bearer ' + token}
        model = {'xid': xid, 'title': 'Paid reading', 'fields': [{'name': 'title', 'type': 'text'}],
                                     'capabilities': [{'key': 'content.access'}, {'key': 'content.category'}]}
        call('/admin/content/save', model)
        call('/admin/content/generate', {'xid': xid})
        call('/admin/plugin/enable', {'name': xid})
        cat = call(admin + '/category/save', {'title': 'Paid', 'slug': 'paid', 'status': 1})['id']
        item = call(admin + '/save', {'categoryId': cat, 'data': {'title': 'Article'}})['id']
        call(admin + '/access/rule/save', {'accessMode': 'paid', 'status': 1, 'targetType': 'category', 'targetId': cat, 'price': 75})
        order = {'operationId': 'purchase.1', 'contentId': item, 'price': 75}
        path = public + '/access/purchase'
        code, _, html = request(port, 'GET', public + f'/access/checkout?contentId={item}')
        assert code == 200 and b'operationId' in html and b'{{PLUGIN_XID}}' not in html

        def check(allowed):
            data = call(public + f'/access/check?contentId={item}', None, None, bearer)['data']
            assert data['inherited'] and data['orderValidated'] == data['allowed'] == allowed, data
            assert call(public + '/list', None, None, bearer)['count'] == int(allowed)
            rows = call(public + '/list?limit=5&cursor=start&sortBy=id', None, None, bearer)
            assert bool(rows['data']) == allowed and 'count' not in rows
            assert not call(public + '/list', None, None)['count']

        check(False)
        call(path, order, None, bearer, 503)
        call('/admin/plugin/enable', {'name': 'billing'})
        call('/admin/plugin/enable', {'name': 'billing-sdk'})
        call(path, dict(order, price=1), None, bearer, 409)
        call(path, order, None, bearer, 402)
        csrf = {'X-CSRF-Token': call('/admin/billing/state')['data']['csrf_token'], 'Origin': origin}
        call('/admin/billing/adjust', {'member_id': owner, 'amount_micros': 1000000, 'operation_id': 'topup.1',
                                      'reason': 'Test'}, cookie, csrf)
        for enabled in (False, True):
            call('/admin/content/save', dict(model, pages=dict(detail=enabled)))
            call('/admin/content/generate', {'xid': xid})
            call('/admin/plugin/reload', {'name': xid})
            if not enabled:
                call(path, order, None, bearer, 409)
                call(public + f'/access/checkout?contentId={item}', None, None, bearer, 409)
                assert call('/api/v1/billing/account', None, None, bearer)['data']['cash_micros'] == 1000000
        history = public + '/access/orders'
        def reject_insert(table, payload):
            with closing(sqlite3.connect(site / 'data/db/plugin/billing/plugin.db')) as db:
                db.execute(f'CREATE TRIGGER reject_purchase BEFORE INSERT ON {table} BEGIN SELECT RAISE(IGNORE); END')
                try:
                    call(path, payload, None, bearer, 503)
                finally:
                    db.execute('DROP TRIGGER reject_purchase')

        call(history, None, None, None, 401)
        for table in ('reservation', 'allocation'):
            reject_insert(table, order)
            assert call('/api/v1/billing/account', None, None, bearer)['data']['cash_micros'] == 1000000
        assert call(history, None, None, bearer)['data'] == []
        call('/__test/billing', {'action': 'reserve', 'request_id': 'read.hold', 'amount': 1000000}, None, bearer)
        call(path, order, None, bearer, 402)
        with closing(sqlite3.connect(site / 'data/db/plugin/billing/plugin.db')) as db, db:
            db.execute("UPDATE reservation SET expires_at=1 WHERE request_id='read.hold'")
        receipt = call(path, order, None, bearer)
        assert receipt['chargedMicros'] == 750000
        assert call(path, order, None, bearer) == receipt
        concurrent = dict(order, operationId='another')
        reject_insert('purchase_alias', concurrent)
        assert call(path, concurrent, None, bearer) == receipt
        assert call(path, concurrent, None, bearer) == receipt
        check(True)
        assert call('/api/v1/billing/account', None, None, bearer)['data']['cash_micros'] == 250000
        call('/admin/billing/refund', {'request_id': receipt['requestId'], 'operation_id': 'refund.1',
                                       'reason': 'Test'}, cookie, csrf)
        check(False)
        call(path, order, None, bearer, 409)
        call(path, concurrent, None, bearer, 409)
        assert call('/api/v1/billing/account', None, None, bearer)['data']['cash_micros'] == 1000000
        assert call(path, dict(order, operationId='repurchase'), None, bearer)['requestId'] != receipt['requestId']
        call(path, concurrent, None, bearer, 409)
        check(True)
        orders = call(history, None, None, bearer)['data']
        assert [r['state'] for r in orders] == ['settled', 'refunded'], orders
        assert all(r['asset'] == str(item) and r['chargedMicros'] == 750000 for r in orders)
        assert call(history + '?page=2', None, None, bearer)['data'] == []
    print('PASS paid access, pricing, receipts, retry, refund, repurchase')


if __name__ == '__main__':
    main()
