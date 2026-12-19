/* Cash purchase and seller payout share a transaction and a durable receipt.
 * The host can reconstruct its order after a crash without charging again. */
static int Billing_CashLookup(const char* key,XBillingCashPayment* out)
{
    if(!XP_Id(key,96) || !out || out->size!=sizeof(*out))return XBILL_INVALID;
    sqlite3_stmt* s=XP_SQL(G_DB,"SELECT buyer_id,seller_id,amount,seller_income FROM cash_payment WHERE operation_id=?");
    XP_Bind(s,1,key);int rc=s?sqlite3_step(s):SQLITE_ERROR;
    if(rc==SQLITE_ROW){out->buyer_id=sqlite3_column_int64(s,0);out->seller_id=sqlite3_column_int64(s,1);
        out->amount=sqlite3_column_int64(s,2);out->seller_income=sqlite3_column_int64(s,3);}
    sqlite3_finalize(s);return rc==SQLITE_ROW?0:rc==SQLITE_DONE?404:XBILL_UNAVAILABLE;
}
static int Billing_CashPay(const char* key,const XBillingCashPayment* payment)
{
    if(!XP_Id(key,96) || !payment || payment->size!=sizeof(*payment) || payment->buyer_id<=0 ||
        payment->seller_id<0 || payment->seller_id==payment->buyer_id || payment->amount<0 ||
        payment->amount>XBILL_MAX_AMOUNT || payment->seller_income<0 || payment->seller_income>payment->amount ||
        (!payment->seller_id && payment->seller_income))return XBILL_INVALID;
    if(!Billing_Begin())return XBILL_UNAVAILABLE;
    XBillingCashPayment prior={sizeof(prior)};int found=Billing_CashLookup(key,&prior);
    if(found==0){bool same=prior.buyer_id==payment->buyer_id && prior.seller_id==payment->seller_id &&
        prior.amount==payment->amount && prior.seller_income==payment->seller_income;
        return Billing_End(true)?(same?0:XBILL_CONFLICT):XBILL_UNAVAILABLE;}
    if(found!=404 || !Billing_Ensure(payment->buyer_id) ||
        (payment->seller_id && !Billing_Ensure(payment->seller_id))){Billing_End(false);return XBILL_UNAVAILABLE;}
    sqlite3_stmt* s=XP_SQL(G_DB,"UPDATE account SET cash=cash-? WHERE member_id=? AND cash-reserved>=?");
    if(s){sqlite3_bind_int64(s,1,payment->amount);sqlite3_bind_int64(s,2,payment->buyer_id);sqlite3_bind_int64(s,3,payment->amount);}
    bool ok=XP_Done(s);
    if(!ok){Billing_End(false);return XBILL_UNAVAILABLE;}
    if(sqlite3_changes(G_DB)!=1){Billing_End(false);return XBILL_INSUFFICIENT;}
    if(payment->seller_income){
        s=XP_SQL(G_DB,"UPDATE account SET cash=cash+? WHERE member_id=? AND cash<=1000000000000000-?");
        if(s){sqlite3_bind_int64(s,1,payment->seller_income);sqlite3_bind_int64(s,2,payment->seller_id);sqlite3_bind_int64(s,3,payment->seller_income);}
        ok=XP_Done(s) && sqlite3_changes(G_DB)==1;
    }
    char entry[120];snprintf(entry,sizeof(entry),"cash.buy.%s",key);
    if(ok)ok=Billing_Ledger(payment->buyer_id,entry,"purchase",-payment->amount,"cash",key,"Cash purchase","service");
    if(ok && payment->seller_income){snprintf(entry,sizeof(entry),"cash.sell.%s",key);
        ok=Billing_Ledger(payment->seller_id,entry,"sale",payment->seller_income,"cash",key,"Cash sale","service");}
    if(ok){
        s=XP_SQL(G_DB,"INSERT INTO cash_payment(operation_id,buyer_id,seller_id,amount,seller_income,created_at) VALUES(?,?,?,?,?,?)");
        XP_Bind(s,1,key);if(s){sqlite3_bind_int64(s,2,payment->buyer_id);sqlite3_bind_int64(s,3,payment->seller_id);
            sqlite3_bind_int64(s,4,payment->amount);sqlite3_bind_int64(s,5,payment->seller_income);sqlite3_bind_int64(s,6,(int64_t)time(NULL));}
        ok=XP_Done(s) && sqlite3_changes(G_DB)==1;
    }
    return Billing_End(ok)?0:XBILL_UNAVAILABLE;
}

/* Use the normal receipt and allocation tables so administrative refunds,
 * change cursors and the account ledger all agree on ownership. */
static int Billing_Owned(int64_t member,const char* asset,XBillingPurchase* out)
{
    if(member<=0 || !asset || !*asset || strlen(asset)>128 || !out || out->size!=sizeof(*out))return XBILL_INVALID;
    sqlite3_stmt* s=XP_SQL(G_DB,"SELECT request_id,charged FROM reservation WHERE member_id=? AND model=? AND service='asset.purchase' AND state='settled'");
    if(s)sqlite3_bind_int64(s,1,member);
    XP_Bind(s,2,asset);
    int rc=s?sqlite3_step(s):SQLITE_ERROR;
    if(rc==SQLITE_ROW){
        snprintf(out->request_id,sizeof(out->request_id),"%s",sqlite3_column_text(s,0));
        out->charged=sqlite3_column_int64(s,1);
    }
    sqlite3_finalize(s);
    return rc==SQLITE_ROW?0:rc==SQLITE_DONE?404:XBILL_UNAVAILABLE;
}

static int Billing_Buy(int64_t member,const char* asset,const char* operation,int64_t amount,XBillingPurchase* out)
{
    if(!XP_Id(operation,96) || amount<=0 || amount>XBILL_MAX_AMOUNT)return XBILL_INVALID;
    if(!Billing_Begin())return XBILL_UNAVAILABLE;
    int found=Billing_Owned(member,asset,out);
    if(found!=0 && found!=404){Billing_End(false);return found;}
    XBillingResult old={sizeof(old)};
    int prior=Billing_Lookup(operation,&old);
    if(prior!=404){
        bool replay=prior==0 && found==0 && !strcmp(operation,out->request_id) && out->charged==amount;
        Billing_End(false);
        return replay?0:prior==0?XBILL_CONFLICT:prior;
    }
    /* Two checkouts can race with different operation IDs. Bind the second
     * successful response to the original receipt as well, so a delayed
     * retry cannot spend cash after a refund or a subsequent repurchase. */
    sqlite3_stmt* s=XP_SQL(G_DB,"SELECT request_id,amount FROM purchase_alias WHERE operation_id=?");
    XP_Bind(s,1,operation);
    int rc=s?sqlite3_step(s):SQLITE_ERROR;
    if(rc==SQLITE_ROW){
        const char* original=(const char*)sqlite3_column_text(s,0);
        bool replay=found==0 && original && !strcmp(original,out->request_id) && amount==sqlite3_column_int64(s,1);
        sqlite3_finalize(s);
        Billing_End(false);
        return replay?0:XBILL_CONFLICT;
    }
    sqlite3_finalize(s);
    if(rc!=SQLITE_DONE){Billing_End(false);return XBILL_UNAVAILABLE;}
    if(found==0){
        s=XP_SQL(G_DB,"INSERT INTO purchase_alias(operation_id,request_id,amount) VALUES(?,?,?)");
        XP_Bind(s,1,operation);
        XP_Bind(s,2,out->request_id);
        if(s)sqlite3_bind_int64(s,3,amount);
        return Billing_End(XP_Done(s))?0:XBILL_UNAVAILABLE;
    }
    if(!Billing_Ensure(member)){Billing_End(false);return XBILL_UNAVAILABLE;}
    s=XP_SQL(G_DB,"UPDATE account SET cash=cash-? WHERE member_id=? AND cash-reserved>=?");
    if(s){sqlite3_bind_int64(s,1,amount);sqlite3_bind_int64(s,2,member);sqlite3_bind_int64(s,3,amount);}
    if(!XP_Done(s)){Billing_End(false);return XBILL_UNAVAILABLE;}
    if(sqlite3_changes(G_DB)!=1){Billing_End(false);return XBILL_INSUFFICIENT;}
    s=XP_SQL(G_DB,"INSERT INTO reservation(request_id,member_id,model,amount,charged,service,state,expires_at,created_at,finished_at)"
        " VALUES(?1,?2,?3,?4,?4,'asset.purchase','settled',0,?5,?5)");
    XP_Bind(s,1,operation);XP_Bind(s,3,asset);
    if(s){sqlite3_bind_int64(s,2,member);sqlite3_bind_int64(s,4,amount);sqlite3_bind_int64(s,5,(int64_t)time(NULL));}
    bool ok=XP_Done(s);
    if(ok){
        s=XP_SQL(G_DB,"INSERT INTO allocation(request_id,credit_id,amount,charged) VALUES(?1,0,?2,?2)");
        XP_Bind(s,1,operation);if(s)sqlite3_bind_int64(s,2,amount);
        ok=XP_Done(s);
    }
    char entry[120];snprintf(entry,sizeof(entry),"asset.buy.%s",operation);
    ok=ok && Billing_Ledger(member,entry,"purchase",-amount,"cash",operation,asset,"service") && Billing_Changed(operation);
    if(!Billing_End(ok))return XBILL_UNAVAILABLE;
    out->charged=amount;
    snprintf(out->request_id,sizeof(out->request_id),"%s",operation);
    Billing_Notify(operation);
    return 0;
}

/* purchase_active is ordered by owner and asset, so this never scans other members. */
static int Billing_ScanAssets(int64_t member,const char* prefix,int (*visit)(void*,const char*),void* context)
{
    if(member<=0 || !XP_Id(prefix,96) || !visit)return XBILL_INVALID;
    sqlite3_stmt* s=XP_SQL(G_DB,"SELECT model FROM reservation WHERE member_id=?1 AND model>=?2 "
        "AND model<?2||char(1114111) AND service='asset.purchase' AND state='settled'");
    if(!s)return XBILL_UNAVAILABLE;
    sqlite3_bind_int64(s,1,member);
    XP_Bind(s,2,prefix);
    int rc;
    while((rc=sqlite3_step(s))==SQLITE_ROW){
        const char* model=(const char*)sqlite3_column_text(s,0);
        if(!model || !visit(context,model))break;
    }
    sqlite3_finalize(s);
    return rc==SQLITE_DONE?XBILL_OK:XBILL_UNAVAILABLE;
}

static xvalue* Billing_AssetHistory(int64_t member,const char* prefix,int offset,int limit)
{
    if(member<=0 || !XP_Id(prefix,96) || offset<0 || limit<1 || limit>100)return NULL;
    sqlite3_stmt* s=XP_SQL(G_DB,"SELECT request_id AS requestId,substr(model,length(?2)+1) AS asset,"
        "charged AS chargedMicros,state,created_at AS purchasedAt FROM reservation WHERE member_id=?1 "
        "AND service='asset.purchase' AND model>=?2 AND model<?2||char(1114111) "
        "ORDER BY created_at DESC,rowid DESC LIMIT ?3 OFFSET ?4");
    if(!s)return NULL;
    sqlite3_bind_int64(s,1,member);
    XP_Bind(s,2,prefix);
    sqlite3_bind_int(s,3,limit);
    sqlite3_bind_int(s,4,offset);
    return XP_Rows(s);
}
