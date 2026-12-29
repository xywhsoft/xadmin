#include <xs_plugin.h>
#include <value_util.h>
/* Fail the second column write or row append in XP_Rows in this fixture only. */
#define ValueSetInt(obj,key,n) ((n)!=-101 && ValueSetInt(obj,key,n))
#define ValueArrayOwn(rows,row) (ValueInt(row,"n")==-102 ? (xrtValueRelease(row),false) : ValueArrayOwn(rows,row))
#include <plugin_support.h>
#undef ValueArrayOwn
#undef ValueSetInt
#include <billing_service.h>
static XAdminPluginHandle Handle;
XADMIN_EXPORT void XAdmin_PluginSetGlobalData(int index,void* value){(void)index;(void)value;}
static void Route(XS_ServerObject s,XS_HostObject h,XS_RequestObject req,XS_ResponseObject resp,xvalue* session)
{
    (void)s;(void)h;if(!XP_Member(req,resp,session,XHTTP_METHOD_POST))return;
    XAdminServiceLease lease=NULL;const void* table=NULL;
    if(XAdmin_AcquireService(Handle,XADMIN_BILLING_SERVICE,1,&lease,&table)){XP_Reply(resp,503,"No billing",NULL);return;}
    const XBillingService* b=table;xvalue* body=XP_Body(req,8192);const char* action=ValueText(body,"action"),*id=ValueText(body,"request_id");int status=400;
    if(action && !strcmp(action,"reserve")){
        XBillingReservation r={sizeof(r),ValueInt(session,"id"),ValueInt(body,"amount"),(int64_t)time(NULL)+3600,id,"fixture","test"};status=b->reserve(&r);
    }else if(action && !strcmp(action,"finalize")){
        XBillingSettlement r={sizeof(r),id,ValueInt(body,"amount"),"{\"input_tokens\":2}",ValueText(body,"outcome")};status=b->finalize(&r);
    }
    XAdmin_ReleaseService(lease);xrtValueRelease(body);XP_Reply(resp,status?status:200,status?"Rejected":"",NULL);
}
static int Start(XAdminPluginHandle h)
{
    sqlite3* db=NULL;
    if(sqlite3_open(":memory:",&db)!=SQLITE_OK){sqlite3_close(db);return -1;}
    bool ok=true;
    for(int n=-100;n>=-102 && ok;--n){
        sqlite3_stmt* stmt=XP_SQL(db,"SELECT 1 AS n UNION ALL SELECT ?");
        if(!stmt || sqlite3_bind_int(stmt,1,n)!=SQLITE_OK){sqlite3_finalize(stmt);ok=false;break;}
        xvalue* rows=XP_Rows(stmt);
        ok=n==-100 ? rows && ValueCount(rows)==2 : !rows;
        xrtValueRelease(rows);
    }
    if(sqlite3_close(db)!=SQLITE_OK || !ok)return -1;
    Handle=h;
    XAdminRouteDecl r={"/__test/billing",Route,false,false,0,0};
    return XAdmin_RegisterRoute(h,&r,NULL);
}
static XAdminPluginDescriptor Descriptor={XADMIN_ABI_VERSION,sizeof(XAdminPluginDescriptor),"billing-sdk","1.0.0","Billing fixture",NULL,NULL,Start,NULL,NULL,NULL,NULL};
XADMIN_DECLARE_PLUGIN(Descriptor)
