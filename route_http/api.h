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
	
	int64 iMemberId = ValueInt(objSession, "id");
	
	// 从数据库获取最新余额
	sqlite3_bind_int64(stmt_member_get, 1, iMemberId);
	if ( sqlite3_step(stmt_member_get) == SQLITE_ROW ) {
		int64 iBalance = sqlite3_column_int64(stmt_member_get, 4);
		xvalue* data=ValueObject();bool ok=Member_SetBalance(data,iMemberId,iBalance);
		XA_Reply(objResp,ok?200:503,ok?"success":"Balance provider unavailable",data,NULL);xrtValueRelease(data);
	} else {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"code\":404,\"msg\":\"用户不存在\"}", 0);
	}
	sqlite3_reset(stmt_member_get);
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
