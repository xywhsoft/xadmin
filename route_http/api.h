/* Member authentication uses the common identity service. Business APIs below
 * retain their routing/permission contracts. No v2/legacy authentication fork. */
#include "../src/api/v1/identity.c"
#define XA_IDENTITY_ROUTE(name) void name(XS_ServerObject s,XS_HostObject h,XS_RequestObject req,XS_ResponseObject resp,xvalue* session) { XA_IdentityHandler(s,h,req,resp,session); }
XA_IDENTITY_ROUTE(API_Login)
XA_IDENTITY_ROUTE(API_Register)
XA_IDENTITY_ROUTE(API_Logout)
XA_IDENTITY_ROUTE(API_Profile)
XA_IDENTITY_ROUTE(API_Password)
#undef XA_IDENTITY_ROUTE

// ==================== 余额查询接口 ====================

// GET /api/v1/balance - 获取当前用户余额
void API_Balance(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	if ( !(xsReqMethodID(objReq) == XHTTP_METHOD_GET) ) {
		xsHttpReplyAuto(objResp, 405, HTTP_CT_JSON, "{\"code\":405,\"msg\":\"Method Not Allowed\"}", 0);
		return;
	}
	
	int64 id = ValueInt(objSession, "id");
	int rc = Member_ReadID(stmt_member_get, id);
	xvalue* data = rc == SQLITE_ROW ? ValueObject() : NULL;
	bool ok = data && Member_SetBalance(data, id, sqlite3_column_int64(stmt_member_get, 4));
	DB_ResetStatement(stmt_member_get);
	if (rc == SQLITE_DONE) xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"code\":404,\"msg\":\"用户不存在\"}", 0);
	else if (!ok) XA_Reply(objResp, 500, "Balance query failed", NULL, NULL);
	else if (!ValueBool(data, "balance_available")) XA_Reply(objResp, 503, "Balance provider unavailable", NULL, NULL);
	else XA_Reply(objResp, 200, "success", data, NULL);
	xrtValueRelease(data);
}

// GET /api/v1/balance/log - 获取余额变动日志
void API_BalanceLog(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	if ( !(xsReqMethodID(objReq) == XHTTP_METHOD_GET) ) {
		xsHttpReplyAuto(objResp, 405, HTTP_CT_JSON, "{\"code\":405,\"msg\":\"Method Not Allowed\"}", 0);
		return;
	}
	
	/* 流水接口不返回总数，以 SQLite 行数上限检查偏移，避免额外的 COUNT。 */
	int64 limit, offset = Table_Offset(objReq, INT64_MAX, 20, 100, &limit);
	size_t remaining = Http_JsonConfig(objResp).MaxOutputBytes;
	xvalue* rows = Member_Transactions(ValueInt(objSession, "id"), offset, (int)limit, &remaining);
	if (!remaining) XA_Reply(objResp, 500, "Could not encode response", NULL, NULL);
	else XA_Reply(objResp, rows ? 200 : 503, rows ? "success" : "Balance provider unavailable", rows, NULL);
	xrtValueRelease(rows);
}
