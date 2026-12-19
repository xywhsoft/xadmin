"""Disposable 50k-row visibility benchmark. Ordinary and cursor lists must agree."""
import os,sys,tempfile,json,time,statistics,sqlite3
from contextlib import closing
sys.path.insert(0,'tests')
from mainline_recovery_e2e import server,spare_port
from smoke import PASSWORD,USER,client_hash,fixture,request
with tempfile.TemporaryDirectory(prefix="xa-optimization-") as temp:
    os.environ['XADMIN_TEST_RUNTIME_ROOT']=temp
    port=spare_port()
    site=fixture(port)
    origin=f'http://127.0.0.1:{port}'
    (site/'data/db/identity.json').write_text(json.dumps({'public_origin':origin}))
    xid='qa.opt'
    with server(site,port):
        _,h,_=request(port,'POST','/admin/login',{'username':USER,'password':client_hash(USER,PASSWORD)})
        cookie=h['Set-Cookie'].split(';')[0]
        def api(path,body=None,who=cookie,headers=None,code=200):
            status,_,raw=request(port,'GET' if body is None else 'POST',path,body,who,headers,timeout=60)
            result=json.loads(raw)
            assert status==code and result.get('result',True), (path,status,raw[:240])
            return result
        api('/api/v1/register',{'username':'opt_reader','password':PASSWORD},None,code=201)
        token=api('/api/v1/login',{'identifier':'opt_reader','password':PASSWORD},None)['data']['access_token']
        bearer={'Authorization':'Bearer '+token}
        api('/admin/plugin/enable',{'name':'billing'})
        model=dict(xid=xid,title='Optimization test',fields=[dict(name='title',type='text')],capabilities=[dict(key='content.access')])
        api('/admin/content/save',model)['data']
        api('/admin/content/generate',dict(xid=xid))
        api('/admin/plugin/enable',dict(name=xid))
        public='/api/plugin/'+xid
        with closing(sqlite3.connect(site/'data/db/plugin'/xid/'plugin.db')) as db,db:
            db.execute("WITH RECURSIVE seq(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM seq WHERE i<50000) INSERT INTO content_item(title,status,create_time,update_time,publish_time) SELECT 'row '||i,1,64000000000000,64000000000000,64000000000000 FROM seq")
            db.execute("INSERT INTO content_access_rule(content_id,access_mode,price,status,create_time,update_time,delete_time) SELECT id,'paid',75,1,64000000000000,64000000000000,0 FROM content_item WHERE id%10<>0")
        base=public+'/list?limit=5&sortBy=id&sortDir=desc'
        for visible in [True, False]:
            if not visible:
                with closing(sqlite3.connect(site/'data/db/plugin'/xid/'plugin.db')) as db, db:
                    db.execute("INSERT INTO content_access_rule(content_id,access_mode,price,status,create_time,update_time,delete_time) SELECT id,'paid',75,1,64000000000000,64000000000000,0 FROM content_item WHERE id%10=0")
            for label,auth in [('anonymous',None),('member',bearer)]:
                times=[[],[]]
                for i in range(6):
                    ids=[]
                    for j in (0,1):
                        start=time.perf_counter()
                        value=api(base+['','&cursor=start'][j],None,None,auth)
                        if i:times[j].append(round((time.perf_counter()-start)*1000,2))
                        ids.append([row['id'] for row in value['data']])
                    assert ids[0]==ids[1] and len(ids[0])==(5 if visible else 0),ids
                print(label,ids[0],'ms medians',list(map(statistics.median,times)),'observations',times)
