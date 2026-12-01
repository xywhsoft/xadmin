#include "form_internal.h"

bool Form_Deliver(int64 submission, int64 form, int64 content, const char* event,
	const char* title, const char* body, int64 now)
{
	sqlite3_stmt* stmt = FormSql[FORM_NOTIFY];
	bool saved = Pack_Done(stmt, Pack_BindInt(stmt, 1, submission) && Pack_BindInt(stmt, 2, form) &&
		Pack_BindInt(stmt, 3, content) && Pack_BindText(stmt, 4, event) && Pack_BindText(stmt, 5, title) &&
		Pack_BindText(stmt, 6, body) && Pack_BindInt(stmt, 7, now)) && sqlite3_changes(FormDb) == 1;
	if (!saved) return false;
	int64 notification = sqlite3_last_insert_rowid(FormDb);
	char payload[256];
	/* The event here comes from the two package-owned submit/process sites. */
	int size = snprintf(payload, sizeof(payload),
		"{\"submissionId\":%lld,\"formId\":%lld,\"contentId\":%lld,\"notificationId\":%lld,\"event\":\"%s\"}",
		(long long)submission, (long long)form, (long long)content, (long long)notification, event);
	return size > 0 && size < sizeof(payload) &&
		Content_RecordCompletedTask("content.form.notification.deliver", "content_form_notification", notification, payload,
			"{\"delivery\":\"local-inbox\"}") > 0;
}

void Form_NotificationList(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	const char* const columns[] = {"id", "submissionId", "formId", "contentId", "event", "title", "body", "status", "createTime", "readTime"};
	int limit = Pack_Limit(Pack_Query(req, "limit", 0), FormOptions.listLimit, FormOptions.listLimit);
	FormFilter filter = {.formId = Pack_Query(req, "formId", 0), .contentId = Pack_Query(req, "contentId", 0),
		.status = Pack_Query(req, "status", INT64_MIN)};
	if (filter.status == INT32_MAX) filter.status = INT64_MIN;
	xsReqQueryValue(req, "event", filter.event, sizeof(filter.event));
	sqlite3_stmt* stmt = Form_ListQuery(true, &filter, limit);
	xvalue* rows = ValueArray(), *reply = ValueObject();
	bool ok = stmt && rows;
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = row && Pack_ReadColumns(row, stmt, columns, 10, 0x70) &&
			Pack_SetTime(row, "createTimeText", sqlite3_column_int64(stmt, 8)) &&
			Pack_SetTime(row, "readTimeText", sqlite3_column_int64(stmt, 9)) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	if (stmt) Pack_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && reply && ValueSetInt(reply, "limit", limit) && ValueSetInt(reply, "maxListRows", FormOptions.listLimit) &&
		ValueSetInt(reply, "formIdFilter", filter.formId) && ValueSetInt(reply, "contentIdFilter", filter.contentId) &&
		(filter.status == INT64_MIN || ValueSetInt(reply, "statusFilter", filter.status)) &&
		ValueSetText(reply, "eventFilter", filter.event) && ValueSetRef(reply, "data", rows);
	xrtValueRelease(rows);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : "could not read form notifications");
}

void Form_NotificationStatus(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = Form_ReadBody(req, resp);
	if (!input) return;
	int64 id = ValueInt(input, "id"), status = ValueInt(input, "status"), time = status ? xrtNow() : 0;
	xrtValueRelease(input);
	const char* failure = id <= 0 ? "id is required" : status < 0 || status > 1 ? "form notification status must be 0 or 1" : NULL;
	xvalue* reply = NULL;
	if (!failure) {
		reply = ValueObject();
		bool ok = reply && ValueSetInt(reply, "id", id) && ValueSetInt(reply, "status", status) &&
			ValueSetInt(reply, "readTime", time) && Pack_SetTime(reply, "readTimeText", time);
		if (ok && Pack_Exec(FormDb, "BEGIN IMMEDIATE")) {
			sqlite3_stmt* stmt = FormSql[FORM_NOTIFICATION_STATUS];
			ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, status) && Pack_BindInt(stmt, 2, time) && Pack_BindInt(stmt, 3, id)) &&
				sqlite3_changes(FormDb) == 1;
			if (!ok) failure = "form notification not found";
			ok = ok && Form_Audit("form_notification", id, "form.notification.status",
				status ? "mark form notification read" : "mark form notification unread", NULL, req, session);
			ok = Pack_Commit(FormDb, ok);
		} else ok = false;
		if (!ok) {
			xrtValueRelease(reply);
			reply = NULL;
			if (!failure) failure = "form notification update failed";
		}
	}
	Pack_Reply(resp, 200, reply, !failure, failure ? failure : "updated");
}

static const char* Form_Replay(int64 id, xvalue* reply, XS_RequestObject req, xvalue* session)
{
	sqlite3_stmt* stmt = FormSql[FORM_NOTIFICATION_SOURCE];
	int rc = Pack_BindInt(stmt, 1, id) ? sqlite3_step(stmt) : SQLITE_ERROR;
	bool ok = rc == SQLITE_ROW && ValueSetInt(reply, "sourceNotificationId", id) &&
		ValueSetInt(reply, "submissionId", sqlite3_column_int64(stmt, 0)) &&
		ValueSetText(reply, "sourceEvent", (const char*)sqlite3_column_text(stmt, 1));
	Pack_Reset(stmt);
	if (!ok) return rc == SQLITE_DONE ? "form notification not found" : "form notification replay failed";
	stmt = FormSql[FORM_NOTIFICATION_REPLAY];
	ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindInt(stmt, 2, xrtNow())) && sqlite3_changes(FormDb) == 1;
	if (!ok) return "form notification replay failed";
	int64 copied = sqlite3_last_insert_rowid(FormDb);
	ok = ValueSetInt(reply, "newNotificationId", copied);
	char* payload = ok ? xrtJsonStringify(reply, false, NULL) : NULL;
	int64 task = payload ? Content_RecordCompletedTask("content.form.notification.replay", "content_form_notification", copied,
		payload, "{\"delivery\":\"local-inbox-replay\"}") : 0;
	xrtFree(payload);
	ok = task > 0 && ValueSetInt(reply, "backgroundTaskId", task) && ValueSetBool(reply, "queued", true) &&
		ValueSetText(reply, "event", "form.notification.replay") &&
		Form_Audit("form_notification", copied, "form.notification.replay", "replay form notification locally", NULL, req, session);
	return ok ? NULL : "form notification replay failed";
}

void Form_NotificationReplay(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = Form_ReadBody(req, resp);
	if (!input) return;
	int64 id = ValueInt(input, "id");
	xrtValueRelease(input);
	const char* failure = id <= 0 ? "id is required" : NULL;
	xvalue* reply = NULL;
	if (!failure) {
		reply = ValueObject();
		if (reply && Pack_Exec(FormDb, "BEGIN IMMEDIATE")) {
			failure = Form_Replay(id, reply, req, session);
			if (!Pack_Commit(FormDb, !failure) && !failure) failure = "form notification replay failed";
		} else failure = "form notification replay failed";
		if (failure) { xrtValueRelease(reply); reply = NULL; }
	}
	Pack_Reply(resp, 200, reply, !failure, failure ? failure : "replayed");
}

void Form_NotificationStats(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	const char* const totals[] = {"totalCount", "unreadCount", "readCount"};
	const char* const events[] = {"event", "count", "unreadCount", "lastCreateTime"};
	xvalue* data = ValueObject(), *rows = ValueArray(), *reply = ValueObject();
	bool ok = data && rows && reply && Pack_Exec(FormDb, "BEGIN");
	if (ok) {
		sqlite3_stmt* stmt = FormSql[FORM_NOTIFICATION_TOTALS];
		ok = sqlite3_step(stmt) == SQLITE_ROW && Pack_ReadColumns(data, stmt, totals, 3, 0);
		Pack_Reset(stmt);
		stmt = FormSql[FORM_NOTIFICATION_EVENT_STATS];
		ok = ok && Pack_BindInt(stmt, 1, FormOptions.eventLimit) && Form_ReadTimeStats(stmt, rows, events, 4, 1);
		Pack_Reset(stmt);
		ok = Pack_Commit(FormDb, ok);
	}
	ok = ok && ValueSetBool(data, "localNotificationOnly", true) &&
		ValueSetText(data, "deliveryPolicy", "local inbox plus content.form.notification delivery task; no request-time external HTTP") &&
		ValueSetInt(data, "maxNotificationStatEvents", FormOptions.eventLimit) && ValueSetRef(data, "events", rows) &&
		ValueSetRef(reply, "data", data);
	xrtValueRelease(data);
	xrtValueRelease(rows);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : "could not read form notification statistics");
}
