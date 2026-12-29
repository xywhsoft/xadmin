/* Generic optional wallet bridge. Financial policy remains in its plugin.
 * Activation is persistent: unloading a provider cannot revive stale cash. */
#include "../../plugin_sdk/billing_service.h"
static int Member_BalanceAuthority(char name[65])
{
    if(!G_DB)return 0;sqlite3_stmt* s=NULL;
    if(sqlite3_prepare_v2(G_DB,"SELECT 1 FROM sqlite_master WHERE type='table' AND name='xadmin_balance_provider'",-1,&s,NULL)!=SQLITE_OK)return -1;
    int rc=sqlite3_step(s);sqlite3_finalize(s);if(rc==SQLITE_DONE)return 0;if(rc!=SQLITE_ROW)return -1;
    if(sqlite3_prepare_v2(G_DB,"SELECT service_name FROM xadmin_balance_provider WHERE id=1",-1,&s,NULL)!=SQLITE_OK)return -1;
    rc=sqlite3_step(s);bool valid=rc==SQLITE_ROW && sqlite3_column_bytes(s,0)>0 && sqlite3_column_bytes(s,0)<65;
    if(valid && name)snprintf(name,65,"%s",sqlite3_column_text(s,0));sqlite3_finalize(s);return valid?1:rc==SQLITE_DONE?0:-1;
}
static const XBillingService* Member_BalanceService(const char* name,XAdminServiceLease* lease)
{
    const void* table=NULL;*lease=NULL;
    if(XAdmin_AcquireService(NULL,name,1,lease,&table))return NULL;
    const XBillingService* service=table;
    if(!service || service->size<sizeof(*service) || service->version!=1){XAdmin_ReleaseService(*lease);*lease=NULL;return NULL;}
    return service;
}
/* Resolve the provider once per read operation. Never cache balances or leases across requests. */
typedef struct MemberBalanceReader {
    int managed;
    XAdminServiceLease lease;
    const XBillingService* service;
} MemberBalanceReader;

static void Member_OpenBalances(MemberBalanceReader* reader)
{
    char name[65];
    reader->managed=Member_BalanceAuthority(name);
    reader->lease=NULL;
    reader->service=reader->managed==1?Member_BalanceService(name,&reader->lease):NULL;
}
/* Report field write success separately from wallet availability. */
static bool Member_FillBalance(const MemberBalanceReader* reader,xvalue* data,int64 owner,int64 legacy_cents)
{
    int64 micros=0,cents=legacy_cents;
    bool ok=false;
    if(reader->service){
        XBillingAccount account={sizeof(account)};
        ok=!reader->service->account(owner,&account);
        if(ok){micros=account.cash;cents=micros/10000;}
    }else if(reader->managed==0 && cents>=0 && cents<=XBILL_MAX_AMOUNT/10000){
        micros=cents*10000;
        ok=true;
    }
    return ValueSetBool(data,"balance_available",ok) && ValueSetBool(data,"balance_managed",reader->managed!=0) &&
        ValueSetOwn(data,"balance",ok ? xrtValueInt(cents) : xrtValueNull()) &&
        ValueSetOwn(data,"balance_micros",ok ? xrtValueInt(micros) : xrtValueNull());
}
static bool Member_SetBalance(xvalue* data,int64 owner,int64 legacy_cents)
{
    MemberBalanceReader reader;
    Member_OpenBalances(&reader);
    bool ok=Member_FillBalance(&reader,data,owner,legacy_cents) && ValueBool(data,"balance_available");
    if(reader.lease)XAdmin_ReleaseService(reader.lease);
    return ok;
}
static int Member_ServiceAdjust(int64 owner,int64 cents,const char* reason,const char* actor)
{
    char name[65];int managed=Member_BalanceAuthority(name);if(managed!=1)return managed;
    if(!cents || cents>XBILL_MAX_AMOUNT/10000 || cents<-XBILL_MAX_AMOUNT/10000)return -1;
    XAdminServiceLease lease;const XBillingService* service=Member_BalanceService(name,&lease);
    char operation[65];bool ok=service && XA_Random(operation) &&
        service->adjust_cash(owner,cents*10000,operation,reason?reason:"Balance adjustment",actor?actor:"administrator")==0;
    if(lease)XAdmin_ReleaseService(lease);return ok?1:-1;
}

/* Legacy amounts are signed cents. Check the readable range in the UPDATE,
 * then record the stored balance in the same transaction. */
static bool Member_ChangeBalance(int64 memberId, int type, int64 amount, str remark, str actor)
{
    /* Older admin forms send a positive magnitude even for a debit. */
    if (type == 2 && amount > 0) amount = -amount;
    int managed = Member_ServiceAdjust(memberId, amount, remark, actor);
    if (managed) return managed > 0;
    sqlite3_stmt* update = stmt_member_balance;
    sqlite3_stmt* log = stmt_mbalance_add;
    if (!update || !log || !DB_BeginWrite()) return false;
    int64 now = XAdmin_UnixNowUs();
    bool ok = sqlite3_bind_int64(update, 1, amount) == SQLITE_OK &&
        sqlite3_bind_int64(update, 2, now) == SQLITE_OK &&
        sqlite3_bind_int64(update, 3, memberId) == SQLITE_OK &&
        sqlite3_bind_int64(update, 4, XBILL_MAX_AMOUNT / 10000) == SQLITE_OK &&
        /* The wallet may have taken over while UPDATE waited for the main DB writer. */
        DB_Write(update, true) && Member_BalanceAuthority(NULL) == 0 &&
        sqlite3_bind_int64(log, 1, memberId) == SQLITE_OK &&
        sqlite3_bind_int(log, 2, type) == SQLITE_OK &&
        sqlite3_bind_int64(log, 3, amount) == SQLITE_OK &&
        sqlite3_bind_text(log, 4, remark ? remark : "", -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(log, 5, actor ? actor : "", -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_int64(log, 6, now) == SQLITE_OK &&
        DB_Write(log, true);
    if (!ok) { DB_ResetStatement(update); DB_ResetStatement(log); }
    return DB_EndWrite(ok);
}

static xvalue* Member_LegacyTransactions(int64 owner,int64 offset,int limit,size_t* remaining)
{
    sqlite3_stmt* stmt=stmt_mbalance_all;
    xvalue* rows=ValueArray();
    bool ok=stmt && rows && sqlite3_bind_int64(stmt,1,owner)==SQLITE_OK &&
        sqlite3_bind_int(stmt,2,limit)==SQLITE_OK && sqlite3_bind_int64(stmt,3,offset)==SQLITE_OK;
    int rc=SQLITE_ERROR;
    while(ok && (rc=sqlite3_step(stmt))==SQLITE_ROW){
        xvalue* row=ValueObject();
        ok=row && ValueSetInt(row,"id",sqlite3_column_int64(stmt,0)) &&
            ValueSetInt(row,"type",sqlite3_column_int(stmt,1)) &&
            ValueSetInt(row,"amount",sqlite3_column_int64(stmt,2)) &&
            ValueSetInt(row,"balance",sqlite3_column_int64(stmt,3)) &&
            DB_SetColumnText(row,"remark",stmt,4,remaining) &&
            DB_SetColumnText(row,"operator",stmt,5,remaining) &&
            ValueSetInt(row,"createTime",sqlite3_column_int64(stmt,6));
        if(ok)ok=ValueArrayOwn(rows,row);
        else xrtValueRelease(row);
    }
    DB_ResetStatement(stmt);
    if(!ok || rc!=SQLITE_DONE){xrtValueRelease(rows);return NULL;}
    return rows;
}

static xvalue* Member_Transactions(int64 owner,int64 offset,int limit,size_t* remaining)
{
    MemberBalanceReader reader;
    Member_OpenBalances(&reader);
    if(reader.managed && !reader.service)return NULL;
    xvalue* rows;
    if(offset<0)rows=ValueArray();
    else if(reader.service)rows=reader.service->transactions(owner,offset,limit);
    else rows=Member_LegacyTransactions(owner,offset,limit,remaining);
    if(reader.lease)XAdmin_ReleaseService(reader.lease);
    return rows;
}
