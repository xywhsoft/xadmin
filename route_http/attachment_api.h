/* 附件前台开放 API：上传 / 购买 / 我的 / 已购。 */

// 前台附件上传
void Request_Api_Attachment_Upload(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		xsHttpReplyAuto(objResp, 405, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Method Not Allowed\"}", 0);
		return;
	}
	if (!objSession || xrtValueType(objSession) != XVALUE_OBJECT) {
		xsHttpReplyAuto(objResp, 401, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Please login first\"}", 0);
		return;
	}
	Attachment_HandleUpload(objReq, objResp, objSession, 2);
}

// 附件购买（余额支付 + 卖家分成）
void Request_Api_Attachment_Purchase(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	xvalue* form;
	str xid;
	int64 uploaderId, memberId, price;
	int uploaderType, accessType, priceType;
	xvalue* cfg;
	int64 platformFeeRate, sellerIncome;

	(void)objServer; (void)objHost;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		xsHttpReplyAuto(objResp, 405, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Method Not Allowed\"}", 0);
		return;
	}
	if (!objSession || xrtValueType(objSession) != XVALUE_OBJECT) {
		xsHttpReplyAuto(objResp, 401, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Please login first\"}", 0);
		return;
	}
	memberId = ValueInt(objSession, "id");
	form = JsonParseN(XAdmin_ReqBody(objReq), XAdmin_ReqBodyLen(objReq));
	if (!form || xrtValueType(form) != XVALUE_OBJECT) {
		if (form) xrtValueRelease(form);
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Invalid data\"}", 0);
		return;
	}
	xid = ValueText(form, "xid");
	if (!xid || !xid[0] || strlen(xid)>64) {
		xrtValueRelease(form);
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Missing xid\"}", 0);
		return;
	}
	int purchase = Attachment_PurchaseStatus(xid, memberId);
	if (purchase != 404) {
		xrtValueRelease(form);
		if (purchase == XBILL_OK)
			xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":true,\"message\":\"Already purchased\"}", 0);
		else xsHttpReplyAuto(objResp, 503, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Purchase history unavailable\"}", 0);
		return;
	}
	sqlite3_stmt* stmt = Attachment_Find(xid);
	if (!stmt) {
		xrtValueRelease(form);
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Attachment not found\"}", 0);
		return;
	}
	uploaderId = sqlite3_column_int64(stmt, 7);
	uploaderType = sqlite3_column_int(stmt, 8);
	accessType = sqlite3_column_int(stmt, 10);
	price = sqlite3_column_int64(stmt, 12);
	priceType = sqlite3_column_int(stmt, 13);
	DB_ResetStatement(stmt);

	if (accessType != 2) {
		xrtValueRelease(form);
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Attachment is free\"}", 0);
		return;
	}
	if (uploaderType == 2 && uploaderId == memberId) {
		xrtValueRelease(form);
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Cannot purchase own attachment\"}", 0);
		return;
	}
	if (priceType != 0) {
		xrtValueRelease(form);
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Currency type not supported\"}", 0);
		return;
	}
	if (price < 0 || price > XBILL_MAX_AMOUNT/10000) {
		xrtValueRelease(form);
		xsHttpReplyAuto(objResp, 400, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Invalid attachment price\"}", 0);
		return;
	}
	cfg = ValueGet(G_Option, "attachment");
	platformFeeRate = cfg ? ValueInt(cfg, "platformFeeRate") : 10;
	if (platformFeeRate < 0 || platformFeeRate > 100) {
		xrtValueRelease(form);
		xsHttpReplyAuto(objResp, 503, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Invalid platform fee configuration\"}", 0);
		return;
	}
	sellerIncome = uploaderType == 2 ? price * (100 - platformFeeRate) / 100 : 0;
	int status = Attachment_Settle(xid, memberId, uploaderType == 2 ? uploaderId : 0, price, sellerIncome, false);
	xrtValueRelease(form);

	if (status == XBILL_OK) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":true,\"message\":\"Purchase successful\"}", 0);
	} else if (status == XBILL_CONFLICT) {
		xsHttpReplyAuto(objResp, 409, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Attachment changed; refresh before purchasing\"}", 0);
	} else {
		xsHttpReplyAuto(objResp, status, HTTP_CT_JSON, status == XBILL_INSUFFICIENT ?
			"{\"result\":false,\"message\":\"Insufficient cash balance\"}" :
			"{\"result\":false,\"message\":\"Payment or order service unavailable; retry safely with the same attachment\"}", 0);
	}
}

static void Attachment_FillMemberFile(xvalue* row, sqlite3_stmt* stmt)
{
	const char* xid = (const char*)sqlite3_column_text(stmt, 0);
	ValueSetText(row, "xid", xid);
	ValueSetText(row, "filename", (const char*)sqlite3_column_text(stmt, 1));
	ValueSetText(row, "ext", (const char*)sqlite3_column_text(stmt, 2));
	ValueSetInt(row, "size", sqlite3_column_int64(stmt, 3));
	ValueSetText(row, "modelName", (const char*)sqlite3_column_text(stmt, 4));
	ValueSetInt(row, "price", sqlite3_column_int64(stmt, 5));
	ValueSetInt(row, "priceType", sqlite3_column_int(stmt, 6));
	char url[128];
	snprintf(url, sizeof(url), "/attachment?xid=%s", xid);
	ValueSetText(row, "url", url);
}

static void Attachment_FillUpload(xvalue* row, sqlite3_stmt* stmt)
{
	Attachment_FillMemberFile(row, stmt);
	ValueSetOwnedText(row, "createTime", TimeText(sqlite3_column_int64(stmt, 7), TIME_TEXT_DATETIME));
	ValueSetInt(row, "accessType", sqlite3_column_int(stmt, 8));
	ValueSetInt(row, "salesCount", sqlite3_column_int64(stmt, 9));
	ValueSetInt(row, "downloadCount", sqlite3_column_int64(stmt, 10));
}

static void Attachment_FillPurchase(xvalue* row, sqlite3_stmt* stmt)
{
	Attachment_FillMemberFile(row, stmt);
	ValueSetOwnedText(row, "purchaseTime", TimeText(sqlite3_column_int64(stmt, 7), TIME_TEXT_DATETIME));
}

static void Attachment_MemberPage(XS_RequestObject req, XS_ResponseObject resp, xvalue* session, TableQuery* query)
{
	query->id = ValueInt(session, "id");
	if (query->id <= 0) {
		xsHttpReplyAuto(resp, 401, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Please login first\"}", 0);
		return;
	}
	Table_Page(req, resp, query);
}

// 我的附件列表
void Request_Api_Attachment_MyList(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost;
	TableQuery query = {
		"xid, filename, ext, size, modelName, price, priceType, createTime, accessType, salesCount, downloadCount",
		"attachment WHERE uploaderId = ? AND uploaderType = 2 AND isDelete = 0",
		"createTime DESC, rowid", Attachment_FillUpload, 0, {NULL}};
	Attachment_MemberPage(objReq, objResp, objSession, &query);
}

// 已购附件列表
void Request_Api_Attachment_Purchased(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost;
	TableQuery query = {
		"a.xid, a.filename, a.ext, a.size, a.modelName, o.price, o.priceType, o.createTime",
		"attachmentOrder o INNER JOIN attachment a ON o.attachmentXid = a.xid WHERE o.memberId = ? AND a.isDelete = 0",
		"o.id DESC", Attachment_FillPurchase, 0, {NULL}};
	Attachment_MemberPage(objReq, objResp, objSession, &query);
}
