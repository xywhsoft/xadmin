"""Transactional billing, membership and legacy cutover; disposable database."""
import argparse
from contextlib import closing, contextmanager
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import time
from smoke import DEFAULT_EXECUTABLE, ROOT, USER, PASSWORD, client_hash, fixture, request


def main():
    p=argparse.ArgumentParser()
    p.add_argument('--exe',type=Path,default=DEFAULT_EXECUTABLE)
    p.add_argument('--port',type=int,default=19185)
    args=p.parse_args();target=fixture(args.port)
    shutil.copytree(ROOT/'tests/plugins/billing-sdk',target/'plugin/billing-sdk')
    config=json.loads((target/'xs.json').read_text());config['services'][0]['host_default']['devfile']=str(target/'main.c')
    (target/'xs.json').write_text(json.dumps(config))
    origin=f'http://127.0.0.1:{args.port}'
    (target/'data/db/identity.json').write_text(json.dumps({'public_origin':origin}))
    log=target/'billing.log'
    def launch():
        with log.open('ab') as output:
            return subprocess.Popen([str(args.exe.resolve()),str(target/'xs.json')],cwd=ROOT,
                stdout=output,stderr=subprocess.STDOUT,creationflags=subprocess.CREATE_NO_WINDOW if os.name=='nt' else 0)
    process=launch()
    def ready():
        for _ in range(100):
            if process.poll() is not None: raise RuntimeError('xs exited')
            try:
                if request(args.port,'GET','/admin/login')[0]==200:return
            except OSError:pass
            time.sleep(.2)
        raise RuntimeError('readiness timeout')
    def call(method,path,body=None,cookie=None,headers=None,status=200):
        actual,h,raw=request(args.port,method,path,body,cookie,headers)
        assert actual==status,(path,actual,raw)
        result=json.loads(raw);return result.get('data'),h,result
    def login():
        _,h,r=call('POST','/admin/login',{'username':USER,'password':client_hash(USER,PASSWORD)})
        assert r['result'];return h['Set-Cookie'].split(';')[0]
    def manage(action,name):
        _,_,r=call('POST','/admin/plugin/'+action,{'name':name},admin);assert r['result'],r
    def sql(path,query,params=()):
        with closing(sqlite3.connect(path)) as conn, conn:
            return conn.execute(query,params).fetchall()
    def mutate(path,body,status=200):return call('POST',path,body,admin,admin_headers,status)
    def account():return call('GET','/api/v1/billing/account',headers=bearer)[0]
    def operation(action,id,amount=0,outcome='settled',status=200):
        call('POST','/__test/billing',{'action':action,'request_id':id,'amount':amount,'outcome':outcome},headers=bearer,status=status)
    def snapshot():
        tables=('account','credit','reservation','allocation','ledger','receipt_change','subscription','plan')
        with closing(sqlite3.connect(db)) as conn:
            return {t:conn.execute(f'SELECT * FROM {t} ORDER BY rowid').fetchall() for t in tables}
    def reject_refund(body):
        before=snapshot()
        mutate('/admin/billing/refund',body,status=503)
        assert snapshot()==before
    def reject_settlement(key,amount,outcome='settled'):
        before=snapshot()
        operation('finalize',key,amount,outcome,status=409)
        assert snapshot()==before
    @contextmanager
    def ignored(event):
        before=snapshot()
        sql(db,f'CREATE TRIGGER billing_ignore BEFORE {event} BEGIN SELECT RAISE(IGNORE); END')
        try:
            yield
        finally:
            sql(db,'DROP TRIGGER billing_ignore')
            after=snapshot()
            assert before==after, (event, [t for t in before if before[t]!=after[t]])
    try:
        ready();admin=login()
        member,_,_=call('POST','/api/v1/register',{'username':'billing_member','password':PASSWORD},status=201);owner=member['id']
        sql(target/'data/db/main.db','UPDATE member SET balance=123 WHERE id=?',(owner,))
        tokens,_,_=call('POST','/api/v1/login',{'identifier':'billing_member','password':PASSWORD})
        bearer={'Authorization':'Bearer '+tokens['access_token']}
        manage('enable','billing');manage('enable','billing-sdk')
        state,_,_=call('GET','/admin/billing/state',cookie=admin)
        admin_headers={'X-CSRF-Token':state['csrf_token'],'Origin':origin}
        db=target/'data/db/plugin/billing/plugin.db'
        for table in ('ledger','plan'):
            sql(db,f'ALTER TABLE {table} RENAME TO offline')
            try:
                _,_,failed=call('GET','/admin/billing/state',cookie=admin,status=503)
                assert failed['code']==503 and 'data' not in failed
            finally:
                sql(db,f'ALTER TABLE offline RENAME TO {table}')
            recovered,_,_=call('GET','/admin/billing/state',cookie=admin)
            assert recovered==state
        assert account()['cash_micros']==1230000
        balance_path='/admin/member/user/balance'
        def check_views(cents):
            rows=call('GET','/admin/member/user?search=billing_member',cookie=admin)[0]
            row,=rows
            assert row['id']==owner and row['balance_available'] is (cents is not None) and row['balance']==cents
            assert row['balance_managed'] and row['balance_micros'] == (None if cents is None else cents*10000)
            for view,value in [('balance',f'{cents / 100:.2f} 元' if cents is not None else '不可用'),
                               ('edit',str(cents) if cents is not None else '不可用')]:
                status,_,page=request(args.port,'GET',f'/admin/view/member/user/{view}?id={owner}',cookie=admin)
                assert status==200 and f'value="{value}"'.encode() in page, (view,status,value)
        check_views(123)
        # A pending writer must not block a read or expose its uncommitted cash.
        with closing(sqlite3.connect(db)) as writer:
            writer.execute('UPDATE account SET cash=0 WHERE member_id=?',(owner,))
            assert account()['cash_micros']==1230000
            check_views(123)
            writer.rollback()
        # Expiry still needs an atomic write, including its ledger entry.
        sql(db,"INSERT INTO credit(member_id,balance,expires_at,source,operation_id) VALUES(?,30000,1,'test','expired.read')",(owner,))
        with ignored("INSERT ON ledger WHEN NEW.kind='expire'"):
            call('GET','/api/v1/billing/account',headers=bearer,status=503)
        assert account()['credit_micros']==0
        assert sql(db,"SELECT amount FROM ledger WHERE member_id=? AND kind='expire'",(owner,))==[(-30000,)]
        sql(target/'data/db/main.db',"INSERT INTO member(id,username,balance) VALUES(?,'fresh_member',55)",(owner+20,))
        assert not sql(db,'SELECT cash FROM account WHERE member_id=?',(owner+20,))
        fresh,=call('GET','/admin/member/user?search=fresh_member',cookie=admin)[0]
        assert fresh['balance']==0 and sql(db,'SELECT cash FROM account WHERE member_id=?',(owner+20,))==[(0,)]
        print('PASS concurrent wallet snapshot, atomic expiry and first read after cutover')
        def change(kind,amount):
            return call('POST',balance_path,{'id':owner,'type':kind,'amount':amount,'remark':'admin test'},admin)[2]['result']
        before=snapshot()
        for invalid in (dict(type=2**32+2),dict(type='2'),dict(remark='partial\0reason')):
            assert not call('POST',balance_path,dict(id=owner,amount=25,**invalid),admin)[2]['result']
        assert snapshot()==before
        assert change(2,30) and account()['cash_micros']==930000
        assert change(2,-10) and account()['cash_micros']==830000
        before=snapshot()
        assert not change(2,84) and snapshot()==before
        assert change(1,40) and account()['cash_micros']==1230000
        assert sql(db,'SELECT amount FROM ledger WHERE member_id=? ORDER BY id DESC LIMIT 3',(owner,))==[(400000,),(-100000,),(-300000,)]
        assert change(2,123)
        check_views(0)
        assert change(1,123)
        operation('reserve','admin.hold',1000000)
        assert not change(2,30)
        sql(db,"UPDATE reservation SET expires_at=1 WHERE request_id='admin.hold'")
        with ignored('UPDATE OF state ON reservation'):
            assert not change(2,30)
        assert change(2,30)
        assert sql(db,"SELECT state FROM reservation WHERE request_id='admin.hold'")==[('released',)]
        assert sql(db,'SELECT cash,reserved FROM account WHERE member_id=?',(owner,))==[(930000,0)]
        assert change(1,30)
        print('PASS managed admin debits, overdraft and signed cash ledger')
        adjust={'member_id':owner,'amount_micros':1000000,'operation_id':'topup.1','reason':'Test topup'}
        mutate('/admin/billing/adjust',adjust,status=200);mutate('/admin/billing/adjust',adjust)
        mutate('/admin/billing/adjust',dict(adjust,amount_micros=1000001),status=409)
        assert account()['cash_micros']==2230000
        assert call('GET','/api/v1/balance',headers=bearer)[0]['balance_micros']==2230000
        assert sql(target/'data/db/main.db','SELECT balance FROM member WHERE id=?',(owner,))[0][0]==123
        with ignored('INSERT ON allocation'):
            operation('reserve','request.1',1000000,status=503)
        with ignored('INSERT ON reservation'):
            operation('reserve','request.zero',0,status=503)
        operation('reserve','request.1',1000000)
        assert account()['cash_reserved_micros']==1000000
        operation('reserve','request.2',2000000,status=402)
        with ignored('UPDATE ON reservation'):
            operation('finalize','request.1',outcome='pending',status=503)
        with ignored('UPDATE ON allocation'):
            operation('finalize','request.1',3,status=503)
        # A partial charge fitting the surviving detail cannot prove the whole hold is releasable.
        sql(db,"UPDATE allocation SET amount=999999 WHERE request_id='request.1'")
        reject_settlement('request.1',3)
        reject_settlement('request.1',0,'released')
        sql(db,"UPDATE allocation SET amount=1000000,charged=1 WHERE request_id='request.1'")
        reject_settlement('request.1',0,'released')
        sql(db,"UPDATE allocation SET charged=0 WHERE request_id='request.1'")
        operation('finalize','request.1',3)
        operation('finalize','request.1',3)
        operation('finalize','request.1',4,status=409)
        assert account()['cash_micros']==2229997 and account()['cash_reserved_micros']==0
        refund={'request_id':'request.1','operation_id':'refund.1','reason':'Test refund'}
        # Old settlements could commit even when a charged allocation was skipped.
        for charged in (0,2,4):
            sql(db,"UPDATE allocation SET charged=? WHERE request_id='request.1'",(charged,))
            reject_refund(refund)
        sql(db,"UPDATE allocation SET charged=3 WHERE request_id='request.1'")
        mutate('/admin/billing/refund',refund);mutate('/admin/billing/refund',refund)
        assert account()['cash_micros']==2230000
        # Spend by expiry, then id. Permanent and maximum-expiry credits tie.
        soon=int(time.time())+600
        for i,expires in enumerate((0,soon,soon,2**63-1)):
            mutate('/admin/billing/grant',dict(member_id=owner,amount_micros=100,expires_at=expires,
                                              operation_id=f'part.{i}',reason='split'))
        operation('reserve','split.zero')
        operation('finalize','split.zero')
        assert not sql(db,"SELECT 1 FROM allocation WHERE request_id='split.zero'")
        with ignored("INSERT ON allocation WHEN NEW.request_id='split.fail' AND NEW.amount=50"):
            operation('reserve','split.fail',250,status=503)
        operation('reserve','split.hold',250)
        assert sql(db,"SELECT operation_id,reserved FROM credit WHERE source='split' ORDER BY id")==[
            ('part.0',50),('part.1',100),('part.2',100),('part.3',0)]
        operation('reserve','split.rest',150)
        assert account()['credit_reserved_micros']==400
        operation('finalize','split.hold',250)
        operation('finalize','split.rest',150)
        assert account()['credit_micros']==0 and account()['cash_micros']==2230000

        grant={'member_id':owner,'amount_micros':1000000,'expires_at':int(time.time())+3600,'operation_id':'grant.1','reason':'Test credit'}
        with ignored('INSERT ON credit'):
            mutate('/admin/billing/grant',grant,status=409)
        mutate('/admin/billing/grant',grant);mutate('/admin/billing/grant',grant)
        mutate('/admin/billing/grant',dict(grant,amount_micros=2000000),status=409)
        operation('reserve','request.3',1500000)
        assert account()['credit_reserved_micros']==1000000 and account()['cash_reserved_micros']==500000
        sql(db,'INSERT INTO account(member_id) VALUES(?)',(owner+100,))
        sql(db,"UPDATE credit SET member_id=? WHERE operation_id='grant.1'",(owner+100,))
        reject_settlement('request.3',1100000)
        sql(db,"UPDATE credit SET member_id=? WHERE operation_id='grant.1'",(owner,))
        sql(db,"UPDATE allocation SET amount=500001 WHERE request_id='request.3' AND credit_id=0")
        reject_settlement('request.3',1100000)
        sql(db,"UPDATE allocation SET amount=500000 WHERE request_id='request.3' AND credit_id=0")
        operation('finalize','request.3',1100000)
        assert account()['cash_micros']==2130000 and account()['credit_micros']==0
        sql(db,'UPDATE credit SET expires_at=? WHERE operation_id=?',(int(time.time())-1,'grant.1'))
        expired={'request_id':'request.3','operation_id':'refund.3','reason':'Credit expired'}
        sql(db,"UPDATE credit SET member_id=? WHERE operation_id='grant.1'",(owner+100,))
        reject_refund(expired)
        sql(db,"UPDATE credit SET member_id=? WHERE operation_id='grant.1'",(owner,))
        with ignored('UPDATE ON credit WHEN NEW.balance < OLD.balance'):
            mutate('/admin/billing/refund',expired,status=503)
        mutate('/admin/billing/refund',expired)
        assert account()['cash_micros']==2230000 and account()['credit_micros']==0
        operation('reserve','request.4',500000)
        operation('finalize','request.4',outcome='pending')
        operation('reserve','request.5',300000)
        operation('reserve','request.future',200000)
        now=int(time.time())
        sql(db,"UPDATE reservation SET expires_at=? WHERE request_id IN ('request.4','request.5')",(now-1,))
        # Older holds from another member fill the entire global recovery batch.
        sql(db,"""WITH RECURSIVE ids(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM ids WHERE i<101)
            INSERT INTO reservation(request_id,member_id,amount,state,expires_at,created_at,service,model)
            SELECT 'peer.'||i,?,0,'pending',?,?,'fixture','test' FROM ids""",(owner+100,now-2,now-100))
        operation('reserve','request.available',2030000)
        operation('finalize','request.available',outcome='released')
        assert account()['cash_reserved_micros']==200000
        assert sql(db,"SELECT state FROM reservation WHERE request_id IN ('request.4','request.5')")==[('released',)]*2
        operation('finalize','request.future',outcome='released')
        assert account()['cash_reserved_micros']==0
        def pending_holds(member=owner+100):
            return sql(db,"SELECT count(*) FROM reservation WHERE state='pending' AND member_id=?",(member,))[0][0]
        assert pending_holds()==101
        sql(db,"""INSERT INTO reservation(request_id,member_id,amount,state,expires_at,created_at,service,model)
            SELECT 'own.'||request_id,?,amount,state,expires_at,created_at,service,model
            FROM reservation WHERE member_id=? AND state='pending'""",(owner,owner+100))
        call('GET','/api/v1/billing/account',headers=bearer,status=503)
        assert pending_holds(owner)==1
        assert account()['cash_reserved_micros']==0 and pending_holds(owner)==0 and pending_holds()==101
        plan={'id':'member','title':'Test membership','duration_days':30,'period_days':30,'credit_micros':500000,'discount_bps':8000,'concurrency_limit':2,'model_ids':'*','enabled':True}
        with ignored('INSERT ON plan'):
            mutate('/admin/billing/plan',plan,status=503)
        mutate('/admin/billing/plan',plan)
        # Earlier expirations fill the global maintenance batch before this member.
        now=int(time.time())
        with closing(sqlite3.connect(db)) as seed, seed:
            seed.executemany('INSERT INTO account(member_id) VALUES(?)',[(owner+1000+i,) for i in range(101)])
            seed.execute("""INSERT INTO subscription(member_id,plan_id,title,starts_at,expires_at,discount_bps,
                concurrency_limit,model_ids,operation_id,period_seconds,credit_amount,next_grant_at,actor)
                SELECT member_id,'member','Other',?,?,8000,2,'*','other.'||member_id,86400,1,?,'test'
                FROM account WHERE member_id>=?""",(now-1,now+3600,now-1,owner+1000))
        sub={'member_id':owner,'plan_id':'member','operation_id':'subscribe.1'}
        mutate('/admin/billing/subscribe',sub);mutate('/admin/billing/subscribe',sub)
        operation('reserve','request.6',300000)
        allocation=sql(db,"SELECT credit_id>0,amount FROM allocation WHERE request_id='request.6'")
        assert allocation==[(1,300000)], allocation
        operation('finalize','request.6',outcome='released')
        assert account()['credit_micros']==500000 and account()['discount_bps']==8000
        call('GET','/api/v1/balance',headers=bearer)
        call('GET',f'/admin/billing/state?member_id={owner}',cookie=admin)
        def pending_peers():
            return sql(db,"SELECT count(*) FROM subscription WHERE member_id>=? AND next_grant_at<expires_at",(owner+1000,))[0][0]
        assert pending_peers()==101
        state,_,_=call('GET','/admin/billing/state',cookie=admin)
        # The 100-row cutoff falls inside a timestamp shared by both members.
        expected=sql(db,'SELECT request_id FROM reservation NOT INDEXED ORDER BY created_at DESC,rowid LIMIT 100')
        assert len(expected)==100 and [r['request_id'] for r in state['requests']]==[r[0] for r in expected]
        assert pending_peers()==1 and pending_holds()==1
        mutate('/admin/billing/subscribe',dict(sub,operation_id='subscribe.2'))
        assert account()['credit_micros']==500000, 'early renewal granted current period twice'
        try:sql(db,'UPDATE ledger SET amount=0')
        except sqlite3.IntegrityError:pass
        else:raise AssertionError('mutable ledger')
        call('POST','/admin/billing/adjust',adjust,admin,status=403)
        call('GET','/api/v1/billing/account',status=401)
        history='/api/v1/balance/log?limit=2&page='
        expected=sql(db,'SELECT id,amount FROM ledger WHERE member_id=? ORDER BY id DESC LIMIT 2 OFFSET 2',(owner,))
        rows=call('GET',history+'2',headers=bearer)[0]
        assert len(rows)==2 and [(r['id'],r['amount_micros']) for r in rows]==expected
        assert call('GET',history+'9223372036854775807',headers=bearer)[0]==[]
        # Simulate an old hold with a missing detail. Other members still recover on startup.
        operation('reserve','request.broken',50000)
        # Restart with the previous index and verify the migration preserves ledger contents.
        process.terminate();process.wait(timeout=10)
        sql(db,"UPDATE reservation SET expires_at=1 WHERE request_id='request.broken'")
        sql(db,"UPDATE allocation SET amount=0 WHERE request_id='request.broken'")
        sql(db,'CREATE INDEX IF NOT EXISTS ledger_member ON ledger(member_id,created_at)')
        sql(db,'DROP INDEX IF EXISTS ledger_owner')
        sql(db,'DROP INDEX reservation_member_due')
        sql(db,'CREATE INDEX credit_member ON credit(member_id,expires_at)')
        sql(db,'DROP INDEX credit_owner')
        sql(db,'DROP INDEX credit_live')
        credits=sql(db,'SELECT id,balance,expires_at,source FROM credit WHERE member_id=? ORDER BY id DESC',(owner,))
        assert any(amount==0 for _,amount,_,_ in credits)
        sql(target/'data/db/main.db',"INSERT INTO member(id,username,balance) VALUES(?,'late1',7),(?,'late2',13)",(owner+1,owner+2))
        process=launch();ready();admin=login()
        assert pending_peers()==0 and pending_holds()==0
        call('GET','/api/v1/billing/account',headers=bearer,status=503)
        assert sql(db,"SELECT state FROM reservation WHERE request_id='request.broken'")==[('reserved',)]
        assert sql(db,"SELECT count(*) FROM receipt_change WHERE request_id='request.broken'")==[(0,)]
        sql(db,"UPDATE allocation SET amount=50000 WHERE request_id='request.broken'")
        assert account()['credit_reserved_micros']==0
        assert sql(db,"SELECT state FROM reservation WHERE request_id='request.broken'")==[('released',)]
        manage('reload','billing')
        # The first read created a zero wallet for fresh_member. No cash moved on reload.
        assert sql(db,'SELECT cash FROM account WHERE member_id=?',(owner+20,))==[(0,)]
        assert not sql(db,"SELECT amount FROM ledger WHERE member_id=? AND kind='migration'",(owner+20,))
        assert sql(db,"""SELECT a.member_id,a.cash,l.amount FROM account a JOIN ledger l ON l.member_id=a.member_id
            WHERE a.member_id IN (?,?) AND l.kind='migration' ORDER BY a.member_id""",(owner+1,owner+2))==[
                (owner+1,70000,70000),(owner+2,130000,130000)]
        assert 'reservation_member_due' in {r[1] for r in sql(db,'PRAGMA index_list(reservation)')}
        assert sql(db,'SELECT SUM(balance) FROM credit WHERE member_id>=?',(owner+1000,))==[(101,)]
        assert call('GET',history+'2',headers=bearer)[0]==rows
        indexes={r[1] for r in sql(db,'PRAGMA index_list(ledger)')}
        assert 'ledger_owner' in indexes and 'ledger_member' not in indexes
        indexes={r[1] for r in sql(db,'PRAGMA index_list(credit)')}
        assert {'credit_owner','credit_live'} <= indexes and 'credit_member' not in indexes
        credit_history=call('GET','/api/v1/billing/credits',headers=bearer)[0]
        assert [(r['id'],r['balance_micros'],r['expires_at'],r['source']) for r in credit_history]==credits
        assert account()['cash_micros']==2230000 and account()['credit_micros']==500000
        # Cancellation ends current rights without reclaiming earned credit.
        current=sql(db,"SELECT id FROM subscription WHERE member_id=? AND starts_at<=? ORDER BY id DESC LIMIT 1",(owner,int(time.time())))[0][0]
        state,_,_=call('GET','/admin/billing/state',cookie=admin);admin_headers={'X-CSRF-Token':state['csrf_token'],'Origin':origin}
        mutate('/admin/billing/cancel',{'member_id':owner,'subscription_id':current});mutate('/admin/billing/cancel',{'member_id':owner,'subscription_id':current})
        assert account()['discount_bps']==10000 and account()['credit_micros']==500000
        # An expiring bucket fills the wallet. Only its held part survives a new grant.
        cap=10**15
        mutate('/admin/billing/grant',dict(grant,operation_id='grant.cap',amount_micros=cap-500000))
        mutate('/admin/billing/grant',dict(grant,operation_id='grant.over',amount_micros=1),status=409)
        operation('reserve','request.7',200000)
        sql(db,"UPDATE credit SET expires_at=? WHERE operation_id='grant.cap'",(int(time.time())-1,))
        # Simulate the renewal coming due. Cancelled rows cannot grant credit.
        now=int(time.time())
        sql(db,'UPDATE subscription SET next_grant_at=? WHERE id=?',(now-1,current))
        sql(db,"UPDATE subscription SET starts_at=?,next_grant_at=?,expires_at=? WHERE operation_id='subscribe.2'",
            (now-1,now-1,now+3600))
        with ignored('UPDATE OF next_grant_at ON subscription'):
            call('GET','/api/v1/billing/account',headers=bearer,status=503)
        renewed=account()
        assert (renewed['credit_micros'],renewed['credit_reserved_micros'])==(1200000,200000)
        assert sql(db,"SELECT balance,reserved FROM credit WHERE operation_id='grant.cap'")==[(200000,200000)]
        operation('finalize','request.7',outcome='released')
        for _ in range(2):
            assert account()['credit_micros']==1000000, 'renewal must grant exactly once'
        assert sql(db,'SELECT next_grant_at FROM subscription WHERE id=?',(current,))==[(now-1,)]
        assert sql(db,"SELECT next_grant_at=expires_at FROM subscription WHERE operation_id='subscribe.2'")==[(1,)]
        # A replacement must cancel both the active plan and its queued renewal.
        mutate('/admin/billing/subscribe',dict(sub,operation_id='subscribe.3'))
        mutate('/admin/billing/plan',dict(plan,id='alternative',credit_micros=100000))
        replace=dict(sub,plan_id='alternative',operation_id='subscribe.4')
        with ignored("UPDATE OF cancelled_at ON subscription WHEN OLD.operation_id='subscribe.3'"):
            mutate('/admin/billing/subscribe',replace,status=503)
        mutate('/admin/billing/subscribe',replace)
        mutate('/admin/billing/subscribe',replace)
        assert sql(db,'SELECT plan_id FROM subscription WHERE member_id=? AND cancelled_at IS NULL',(owner,))==[('alternative',)]
        assert account()['credit_micros']==1100000
        manage('disable','billing')
        call('GET','/api/v1/balance',headers=bearer,status=503)
        call('GET',history+'9223372036854775807',headers=bearer,status=503)
        check_views(None)
        assert not change(2,1)
        print('PASS unavailable wallet remains distinct from zero and rejects changes')
        assert sql(target/'data/db/main.db','SELECT balance FROM member WHERE id=?',(owner,))[0][0]==123
        print('PASS migration, single balance authority, micro-unit cash, atomic holds, insufficient funds, idempotent settle/refund, credit expiry, unknown-cost release, membership renewal, restart and immutable ledger')
    finally:
        process.terminate()
        try:process.wait(timeout=10)
        except subprocess.TimeoutExpired:process.kill();process.wait(timeout=10)
        print(log.read_text(encoding='utf-8',errors='replace')[-4500:])

if __name__=='__main__':main()
