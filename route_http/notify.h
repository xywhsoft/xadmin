/* 站内通知路由：前台 /api/v1/notify 六接口 + 后台管理与视图页。 */

// 站内信管理列表页
void Request_View_Member_Notify(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) == XHTTP_METHOD_GET)
		LoadPage(objResp, 200, HTTP_CT_HTML, "member/notify.html");
	else
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
}

// 站内信发送页
void Request_View_Member_Notify_Send(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) == XHTTP_METHOD_GET)
		LoadPage(objResp, 200, HTTP_CT_HTML, "member/notify_send.html");
	else
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
}

static bool Notify_FillAdminRow(xvalue* row, sqlite3_stmt* stmt, size_t* remaining)
{
	return ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0)) &&
		Notify_SetHtml(row, "title", stmt, 1, remaining) &&
		Table_SetText(row, "type", stmt, 2, remaining) &&
		Table_SetText(row, "sendType", stmt, 3, remaining) &&
		ValueSetInt(row, "recipientCount", sqlite3_column_int64(stmt, 5)) &&
		DB_SetTimeText(row, "createTime", sqlite3_column_int64(stmt, 4));
}

// 站内信管理接口（GET 列表 / POST 发送）
void Request_Member_Notify(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost;

	if (xsReqMethodID(objReq) == XHTTP_METHOD_GET) {
		TableQuery query = {
			"m.id,m.title,m.type,m.sendType,m.createTime,"
			"(SELECT COUNT(*) FROM notify_recipient r WHERE r.messageId=m.id)",
			"notify_message m", "m.id DESC", .readLargeRow=Notify_FillAdminRow
		};
		query.maxLimit = INT64_MAX;
		Table_SearchPage(objReq, objResp, &query, "notify_message m WHERE m.title LIKE ?1 OR m.content LIKE ?1");
		return;
	}

	if (xsReqMethodID(objReq) == XHTTP_METHOD_POST) {
		xvalue* form = JsonParseN(XAdmin_ReqBody(objReq), XAdmin_ReqBodyLen(objReq));
		xstrview title = {0}, content = {0};
		str message = NULL;
		int64 messageId = 0, recipientCount = 0;
		bool ok;

		if (!form || xrtValueType(form) != XVALUE_OBJECT) {
			if (form) xrtValueRelease(form);
			xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\": false, \"message\": \"无效的请求数据\"}", 0);
			return;
		}
		xrtValueGetString(ValueGet(form, "title"), &title);
		xrtValueGetString(ValueGet(form, "content"), &content);
		/* Never interpret a truncated send type or target list as a valid prefix. */
		const char* sendType = ValueText(form, "sendType") ? XA_Text(form, "sendType", INT_MAX) : "users";
		ok = Notify_Send(sendType, XA_Text(form, "memberIds", INT_MAX), XA_Text(form, "groupIds", INT_MAX),
			title, content, XA_Text(form, "actionUrl", INT_MAX), ValueInt(objSession, "id"),
			&message, &messageId, &recipientCount);
		xrtValueRelease(form);

		if (ok)
			xsHttpReplyFormat(objResp, 200, HTTP_CT_JSON,
				"{\"result\": true, \"message\": \"%s\", \"data\": {\"id\": %lld, \"recipientCount\": %lld}}",
				Notify_StrOrEmpty(message), (long long)messageId, (long long)recipientCount);
		else
			xsHttpReplyFormat(objResp, 200, HTTP_CT_JSON, "{\"result\": false, \"message\": \"%s\"}",
				Notify_StrOrEmpty(message));
		if (message) xrtFree(message);
		return;
	}

	LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
}

// ---- 前台会员接口 ----

static bool Notify_FillRow(xvalue* row, sqlite3_stmt* stmt, size_t* remaining)
{
	return Notify_FillMessage(row, stmt, remaining, Notify_ActionUrl(stmt));
}

void API_Notify_List(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_GET) {
		xsHttpReplyAuto(objResp, 405, HTTP_CT_JSON, "{\"code\":405,\"msg\":\"Method Not Allowed\"}", 0);
		return;
	}
	TableQuery query = {0};
	query.readLargeRow = Notify_FillRow;
	query.id = ValueInt(objSession, "id");
	query.prepared = &notifyInbox;
	query.maxLimit = INT64_MAX;
	TablePage page = {0};
	if (!Table_Read(objReq, &query, &page)) {
		XA_Reply(objResp, 500, page.overLimit ? "Inbox reply failed" : "Inbox query failed", NULL, NULL);
		return;
	}
	xvalue* result = ValueObject();
	bool ok = result && ValueSetInt(result, "code", 0) && ValueSetText(result, "msg", "success")
		&& ValueSetInt(result, "count", page.count);
	if (ok) ok = ValueSetOwn(result, "data", page.data);
	else xrtValueRelease(page.data);
	size_t size = 0;
	char* json = ok ? Http_JsonBody(objResp, result, &size) : NULL;
	if (json) xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, json, size);
	else XA_Reply(objResp, 500, "Inbox reply failed", NULL, NULL);
	xrtFree(json);
	xrtValueRelease(result);
}

void API_Notify_UnreadCount(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	int64 count;
	(void)objServer; (void)objHost;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_GET) {
		xsHttpReplyAuto(objResp, 405, HTTP_CT_JSON, "{\"code\":405,\"msg\":\"Method Not Allowed\"}", 0);
		return;
	}
	count = Notify_UnreadCount(ValueInt(objSession, "id"));
	if (count < 0) {
		XA_Reply(objResp, 500, "未读消息查询失败", NULL, NULL);
		return;
	}
	xsHttpReplyFormat(objResp, 200, HTTP_CT_JSON, "{\"code\":0,\"msg\":\"success\",\"data\":{\"unread\":%lld}}", (long long)count);
}

void API_Notify_Detail(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	xvalue* row;

	(void)objServer; (void)objHost;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_GET) {
		xsHttpReplyAuto(objResp, 405, HTTP_CT_JSON, "{\"code\":405,\"msg\":\"Method Not Allowed\"}", 0);
		return;
	}
	int64 id = XA_QueryInteger(objReq, "id");
	if (id <= 0) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"code\":400,\"msg\":\"缺少有效的消息 ID\"}", 0);
		return;
	}
	const char* error = Notify_MemberDetail(ValueInt(objSession, "id"), id, Http_JsonConfig(objResp).MaxOutputBytes, &row);
	if (error) {
		XA_Reply(objResp, 500, error, NULL, NULL);
	} else if (!row) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"code\":404,\"msg\":\"消息不存在\"}", 0);
	} else if (!XA_Reply(objResp, 200, "success", row, NULL) && !objResp->replied) {
		XA_Reply(objResp, 500, "Inbox reply failed", NULL, NULL);
	}
	xrtValueRelease(row);
}

static void Notify_Apply(XS_RequestObject req, XS_ResponseObject resp, xvalue* session, NotifyAction action)
{
	char* ids = NULL;
	size_t size = 0;
	if (xsReqMethodID(req) != XHTTP_METHOD_POST) {
		xsHttpReplyAuto(resp, 405, HTTP_CT_JSON, "{\"code\":405,\"msg\":\"Method Not Allowed\"}", 0);
		return;
	}
	if (action != NOTIFY_READ_ALL) {
		xvalue* form = JsonParseN(XAdmin_ReqBody(req), XAdmin_ReqBodyLen(req));
		if (!form || xrtValueType(form) != XVALUE_OBJECT) {
			xrtValueRelease(form);
			xsHttpReplyAuto(resp, 200, HTTP_CT_JSON, "{\"code\":400,\"msg\":\"无效的请求数据\"}", 0);
			return;
		}
		ids = Notify_IDJson(form, NULL, &size);
		xrtValueRelease(form);
		if (ids && !strcmp(ids, "[]")) {
			xrtFree(ids);
			xsHttpReplyAuto(resp, 200, HTTP_CT_JSON, action == NOTIFY_DELETE
				? "{\"code\":400,\"msg\":\"没有可删除的消息\"}" : "{\"code\":400,\"msg\":\"没有可标记的消息\"}", 0);
			return;
		}
	}
	bool ok = Notify_Update(ValueInt(session, "id"), ids, size, action);
	xrtFree(ids);
	if (ok) xsHttpReplyAuto(resp, 200, HTTP_CT_JSON, "{\"code\":0,\"msg\":\"success\"}", 0);
	else XA_Reply(resp, 500, "消息更新失败", NULL, NULL);
}

void API_Notify_Read(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost;
	Notify_Apply(objReq, objResp, objSession, NOTIFY_READ);
}

void API_Notify_ReadAll(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost;
	Notify_Apply(objReq, objResp, objSession, NOTIFY_READ_ALL);
}

void API_Notify_Delete(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost;
	Notify_Apply(objReq, objResp, objSession, NOTIFY_DELETE);
}
