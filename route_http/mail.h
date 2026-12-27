/* 邮件家族路由（XADMIN_WITH_SMTP 门控）：任务列表/创建/状态/触发执行/
 * 重试/删除 + 视图页 + SMTP 连通测试。 */

#if XADMIN_WITH_SMTP

static void Mail_FillTask(xvalue* row, sqlite3_stmt* stmt)
{
	ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0));
	ValueSetInt(row, "memberId", sqlite3_column_int64(stmt, 1));
	ValueSetText(row, "toEmail", (str)sqlite3_column_text(stmt, 2));
	ValueSetText(row, "subject", (str)sqlite3_column_text(stmt, 3));
	ValueSetText(row, "status", (str)sqlite3_column_text(stmt, 4));
	ValueSetInt(row, "retryCount", sqlite3_column_int64(stmt, 5));
	ValueSetInt(row, "maxRetryCount", sqlite3_column_int64(stmt, 6));
	ValueSetOwnedText(row, "createTime", TimeText(sqlite3_column_int64(stmt, 7), TIME_TEXT_DATETIME));
	int64 sent = sqlite3_column_int64(stmt, 8);
	if (sent > 0) ValueSetOwnedText(row, "sendTime", TimeText(sent, TIME_TEXT_DATETIME));
	else ValueSetText(row, "sendTime", "-");
	ValueSetText(row, "errorMessage", (str)sqlite3_column_text(stmt, 9));
}

// 邮件任务管理接口（GET 列表 / POST 创建发送任务）
void Request_Member_Mail(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost;

	if (xsReqMethodID(objReq) == XHTTP_METHOD_GET) {
		int64 taskId = XA_QueryInteger(objReq, "taskId");
		TableQuery query = {
			"id,memberId,toEmail,subject,status,retryCount,maxRetryCount,createTime,sendTime,errorMessage",
			taskId > 0 ? "mail_task WHERE id=?1" : "mail_task", "id DESC", Mail_FillTask, taskId
		};
		query.maxLimit = INT32_MAX;
		if (taskId > 0) Table_Page(objReq, objResp, &query);
		else Table_SearchPage(objReq, objResp, &query, "mail_task WHERE toEmail LIKE '%'||?1||'%' "
			"OR subject LIKE '%'||?1||'%' OR errorMessage LIKE '%'||?1||'%'");
		return;
	}

	if (xsReqMethodID(objReq) == XHTTP_METHOD_POST) {
		xvalue* form = JsonParseN(XAdmin_ReqBody(objReq), XAdmin_ReqBodyLen(objReq));
		str subject, content, sendType, memberIds, groupIds, message = NULL;
		int64 created = 0, skipped = 0;
		bool ok;

		if (!form || xrtValueType(form) != XVALUE_OBJECT) {
			if (form) xrtValueRelease(form);
			xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\": false, \"message\": \"无效的请求数据\"}", 0);
			return;
		}
		subject = ValueText(form, "subject");
		content = ValueText(form, "content");
		sendType = ValueText(form, "sendType");
		memberIds = ValueText(form, "memberIds");
		groupIds = ValueText(form, "groupIds");

		ok = Mail_CreateTasks(sendType ? sendType : "users", memberIds, groupIds,
			subject, content, &message, &created, &skipped);
		xrtValueRelease(form);

		if (ok)
			xsHttpReplyFormat(objResp, 200, HTTP_CT_JSON,
				"{\"result\": true, \"message\": \"%s\", \"data\": {\"created\": %lld, \"skipped\": %lld}}",
				message ? message : "", (long long)created, (long long)skipped);
		else
			xsHttpReplyFormat(objResp, 200, HTTP_CT_JSON, "{\"result\": false, \"message\": \"%s\"}",
				message ? message : "");
		xrtFree(message);
		return;
	}

	LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
}

// 邮件队列状态
void Request_Member_Mail_Status(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_GET) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	{
		xvalue* ret = ValueObject();
		size_t size = 0;
		char* json;
		ValueSetBool(ret, "result", true);
		ValueSetOwn(ret, "data", Mail_QueueStatus());
		json = xrtJsonStringify(ret, false, &size);
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, json, 0);
		xrtFree(json);
		xrtValueRelease(ret);
	}
}

// 触发队列立即执行
void Request_Member_Mail_RunPending(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	const xvalue* cfg = Mail_GlobalOption();
	if (!Mail_Enabled(cfg)) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\": false, \"message\": \"邮件功能未启用\"}", 0);
		return;
	}
	if (!Mail_GetBool(cfg, "mail_queue_enabled", true)) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\": false, \"message\": \"邮件队列未启用\"}", 0);
		return;
	}
	G_MailForceRun = true;
	xsHttpReplyFormat(objResp, 200, HTTP_CT_JSON, "{\"result\": true, \"message\": \"%s\"}",
		G_MailRunning ? "邮件队列正在后台执行，请稍后刷新列表" : "已触发邮件队列执行，请稍后刷新列表");
}

static void Mail_TaskAction(XS_RequestObject req, XS_ResponseObject resp, bool (*apply)(int64, str*))
{
	if (xsReqMethodID(req) != XHTTP_METHOD_POST) {
		LoadPage(resp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	int64 taskId = XA_QueryInteger(req, "id");
	if (taskId <= 0) {
		xvalue* form = JsonParseN(XAdmin_ReqBody(req), XAdmin_ReqBodyLen(req));
		if (form && xrtValueType(form) == XVALUE_OBJECT) taskId = ValueInt(form, "id");
		xrtValueRelease(form);
	}
	str message = NULL;
	bool ok = apply(taskId, &message);
	xsHttpReplyFormat(resp, 200, HTTP_CT_JSON, "{\"result\": %s, \"message\": \"%s\"}",
		ok ? "true" : "false", message ? message : "");
	xrtFree(message);
}

void Request_Member_Mail_Retry(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	Mail_TaskAction(objReq, objResp, Mail_RetryTask);
}

void Request_Member_Mail_Delete(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	Mail_TaskAction(objReq, objResp, Mail_DeleteTask);
}

// SMTP 连通测试
static void Mail_TestSmtpWork(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char local[128], *query = Table_Filter(objReq, "to", local, sizeof(local));
	const char* toEmail = query;
	xvalue* form = NULL;
	str message = NULL;

	(void)objServer; (void)objHost; (void)objSession;
	if (!query) { Form_ReplyError(objResp, "读取收件邮箱失败"); return; }
	if (!*query) {
		form = JsonParseN(XAdmin_ReqBody(objReq), XAdmin_ReqBodyLen(objReq));
		toEmail = form && xrtValueType(form) == XVALUE_OBJECT ? ValueText(form, "to") : NULL;
	}
	/* 保留收件地址和配置快照直到投递结束，慢速 SMTP 不占用请求锁。 */
	xvalue* cfg = Mail_GlobalOption();
	if (cfg) xrtValueRetain(cfg);
	xrtMutexUnlock(G_RequestLock);
	bool ok = Mail_TestSmtp(cfg, toEmail, &message);
	xrtMutexLock(G_RequestLock);
	xrtValueRelease(cfg);
	xrtValueRelease(form);
	if (query != local) xrtFree(query);
	if (ok) Form_ReplySuccess(objResp, message, NULL);
	else Form_ReplyError(objResp, message);
	xrtFree(message);
}

void Request_Option_Tool_TestSmtp(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST)
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
	else if (Http_DeferRoute(NULL, objReq, NULL, Mail_TestSmtpWork) != 0)
		xsHttpReplyAuto(objResp, 503, HTTP_CT_JSON, "{\"result\":false,\"message\":\"暂时无法执行邮件测试，请稍后重试\"}", 0);
}

// ---- 视图页 ----

void Request_View_Member_Mail(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	LoadPage(objResp, 200, HTTP_CT_HTML, "member/mail_task.html");
}

void Request_View_Member_Mail_Send(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	LoadPage(objResp, 200, HTTP_CT_HTML, "member/mail_send.html");
}

#endif /* XADMIN_WITH_SMTP */
