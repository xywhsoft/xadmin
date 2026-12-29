/* The wallet receipt survives host order failures. Both purchase retries and
 * downloads repair the order from that receipt, without a second payment. */
static const XBillingCashService* Attachment_CashService(const char* authority,XAdminServiceLease* lease)
{
    char name[70];const void* table=NULL;*lease=NULL;
    snprintf(name,sizeof(name),"%s.cash",authority);
    if(XAdmin_AcquireService(NULL,name,1,lease,&table))return NULL;
    const XBillingCashService* service=table;
    if(!service || service->size<sizeof(*service) || service->version!=1 || !service->pay || !service->lookup){
        XAdmin_ReleaseService(*lease);*lease=NULL;return NULL;}
    return service;
}
static bool Attachment_PaymentKey(const char* xid,int64 memberId,char key[80])
{
    unsigned char digest[32];int i;
    char* source=xrtFormat("%lld:%s",(long long)memberId,xid);
    bool ok=source && xrtSha256(source,strlen(source),digest);xrtFree(source);
    if(!ok)return false;
    strcpy(key,"attachment.");
    for(i=0;i<32;i++)snprintf(key+11+i*2,3,"%02x",digest[i]);
    return true;
}

/* The main DB writer keeps the quote and the balance authority stable until
 * the order is recorded. Only a new payment needs the current quote. */
static int Attachment_Charge(const char* xid,int64 buyer,int64 seller,int64 price,int64 income)
{
    sqlite3_stmt* stmt=Attachment_Find(xid);
    if(!stmt)return XBILL_UNAVAILABLE;
    bool unchanged=sqlite3_column_int(stmt,10)==2 && sqlite3_column_int64(stmt,12)==price &&
        sqlite3_column_int(stmt,13)==0 && (sqlite3_column_int(stmt,8)==2?sqlite3_column_int64(stmt,7):0)==seller;
    DB_ResetStatement(stmt);
    if(!unchanged)return XBILL_CONFLICT;
    char authority[65];int managed=Member_BalanceAuthority(authority);
    if(managed<0)return XBILL_UNAVAILABLE;
    if(managed){
        char key[80];XAdminServiceLease lease;const XBillingCashService* service=Attachment_CashService(authority,&lease);
        XBillingCashPayment payment={sizeof(payment),buyer,seller,price*10000,income*10000};
        int status=service && Attachment_PaymentKey(xid,buyer,key)?service->pay(key,&payment):XBILL_UNAVAILABLE;
        if(lease)XAdmin_ReleaseService(lease);
        return status;
    }
    stmt=XA_SQL("UPDATE member SET balance=balance-?1 WHERE id=?2 AND isDelete=0 AND balance>=?1");
    bool ok=stmt && sqlite3_bind_int64(stmt,1,price)==SQLITE_OK && sqlite3_bind_int64(stmt,2,buyer)==SQLITE_OK &&
        sqlite3_step(stmt)==SQLITE_DONE;
    sqlite3_finalize(stmt);
    if(!ok)return XBILL_UNAVAILABLE;
    if(!sqlite3_changes(G_DB))return XBILL_INSUFFICIENT;
    if(seller && income){
        stmt=XA_SQL("UPDATE member SET balance=balance+?1 WHERE id=?2 AND isDelete=0 AND balance<=?3");
        ok=stmt && sqlite3_bind_int64(stmt,1,income)==SQLITE_OK && sqlite3_bind_int64(stmt,2,seller)==SQLITE_OK &&
            sqlite3_bind_int64(stmt,3,XBILL_MAX_AMOUNT/10000-income)==SQLITE_OK &&
            sqlite3_step(stmt)==SQLITE_DONE && sqlite3_changes(G_DB)==1;
        sqlite3_finalize(stmt);
        if(!ok)return XBILL_UNAVAILABLE;
    }
    return XBILL_OK;
}

/* A wallet receipt survives a failed main DB commit. Recovery must use its
 * original seller and amount, including after a subsequent price change. */
static int Attachment_Settle(const char* xid,int64 buyer,int64 seller,int64 price,int64 income,bool paid)
{
    if(sqlite3_exec(G_DB,"BEGIN IMMEDIATE",NULL,NULL,NULL)!=SQLITE_OK)return XBILL_UNAVAILABLE;
    int rc=Attachment_ProbeOrder(xid,buyer);
    int status=rc==SQLITE_ROW?XBILL_OK:XBILL_UNAVAILABLE;
    if(rc==SQLITE_DONE){
        status=paid?XBILL_OK:Attachment_Charge(xid,buyer,seller,price,income);
        if(!status && (!Attachment_AddOrder(xid,buyer,price,0,seller,income) || !Attachment_UpdateSales(xid)))
            status=XBILL_UNAVAILABLE;
    }
    if(!status && sqlite3_exec(G_DB,"COMMIT",NULL,NULL,NULL)==SQLITE_OK)return XBILL_OK;
    if(!sqlite3_get_autocommit(G_DB))sqlite3_exec(G_DB,"ROLLBACK",NULL,NULL,NULL);
    return status?status:XBILL_UNAVAILABLE;
}

static int Attachment_PurchaseStatus(const char* xid,int64 memberId)
{
    int rc=Attachment_ProbeOrder(xid,memberId);
    if(rc==SQLITE_ROW)return XBILL_OK;
    if(rc!=SQLITE_DONE)return XBILL_UNAVAILABLE;
    char authority[65],key[80];int managed=Member_BalanceAuthority(authority);
    if(!managed)return 404;
    if(managed<0 || !Attachment_PaymentKey(xid,memberId,key))return XBILL_UNAVAILABLE;
    XAdminServiceLease lease;const XBillingCashService* service=Attachment_CashService(authority,&lease);
    XBillingCashPayment payment={sizeof(payment)};
    int status=service?service->lookup(key,&payment):XBILL_UNAVAILABLE;
    if(lease)XAdmin_ReleaseService(lease);
    if(status==404)return 404;
    if(status || payment.buyer_id!=memberId || payment.amount<0 || payment.amount>XBILL_MAX_AMOUNT ||
        payment.seller_income<0 || payment.seller_income>payment.amount ||
        payment.amount%10000 || payment.seller_income%10000)return XBILL_UNAVAILABLE;
    return Attachment_Settle(xid,memberId,payment.seller_id,payment.amount/10000,payment.seller_income/10000,true);
}
