#include "view_internal.h"

static void View_List(XS_RequestObject req, XS_ResponseObject resp, enum ViewStatement kind, const char* const* keys,
	size_t count, unsigned textCols)
{
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 id = kind == VIEW_LOGS ? Pack_Query(req, "contentId", 0) : 0;
	int limit = Pack_Limit(Pack_Query(req, "limit", kind == VIEW_LOGS ? 50 : Views.maxAdmin), Views.maxAdmin, Views.maxAdmin);
	sqlite3_stmt* stmt = Views.stmt[id > 0 ? VIEW_CONTENT_LOGS : kind];
	xvalue* result = ValueObject(), *rows = ValueArray();
	bool ok = result && rows && Pack_BindInt(stmt, 1, limit) && (id <= 0 || Pack_BindInt(stmt, 2, id)) &&
		Pack_ReadRows(stmt, rows, keys, count, textCols) && ValueSetInt(result, "limit", limit) &&
		ValueSetInt(result, "maxAdminListRows", Views.maxAdmin) && ValueSetRef(result, "data", rows);
	Pack_Reset(stmt);
	xrtValueRelease(rows);
	Pack_Reply(resp, ok ? 200 : 500, result, ok, ok ? "ok" : "could not read view statistics");
}

void View_Counters(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)s; (void)h; (void)session;
	static const char* const keys[] = {"id", "contentId", "viewCount", "uniqueViewCount", "lastViewTime"};
	View_List(req, resp, VIEW_COUNTERS, keys, sizeof(keys) / sizeof(*keys), 0);
}

void View_Logs(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)s; (void)h; (void)session;
	static const char* const keys[] = {"id", "contentId", "visitorKey", "ip", "referer", "userAgent", "createTime"};
	View_List(req, resp, VIEW_LOGS, keys, sizeof(keys) / sizeof(*keys), (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5));
}

void View_Daily(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)s; (void)h; (void)session;
	static const char* const keys[] = {"id", "contentId", "statDate", "viewCount", "uniqueViewCount"};
	View_List(req, resp, VIEW_DAYS, keys, sizeof(keys) / sizeof(*keys), 1u << 2);
}

void View_Stats(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)s; (void)h; (void)session;
	static const char* const counters[] = {"contentCount", "totalViews", "uniqueViews", "lastViewTime"};
	static const char* const logs[] = {"logCount", "visitorCount", "lastLogTime"};
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	xvalue* result = ValueObject(), *data = ValueObject();
	sqlite3_stmt* a = Views.stmt[VIEW_TOTALS], *b = Views.stmt[VIEW_LOG_TOTALS];
	bool ok = result && data && sqlite3_step(a) == SQLITE_ROW && Pack_ReadColumns(data, a, counters, 4, 0) &&
		Pack_SetTime(data, "lastViewTimeText", sqlite3_column_int64(a, 3)) && sqlite3_step(b) == SQLITE_ROW &&
		Pack_ReadColumns(data, b, logs, 3, 0) && Pack_SetTime(data, "lastLogTimeText", sqlite3_column_int64(b, 2)) &&
		ValueSetInt(data, "uniqueWindowSeconds", Views.windowSeconds) && ValueSetRef(result, "data", data);
	Pack_Reset(b);
	Pack_Reset(a);
	xrtValueRelease(data);
	Pack_Reply(resp, ok ? 200 : 500, result, ok, ok ? "ok" : "could not read view statistics");
}

static void View_Maintenance(XS_RequestObject req, XS_ResponseObject resp, bool clean)
{
	xvalue* body = Pack_Body(req, resp, Views.maxBody, "view task request body is too large");
	if (!body) return;
	int days = Pack_Limit(ValueInt(body, "keepDays"), 90, 36500);
	int limit = Pack_Limit(ValueInt(body, "limit"), 1000, 10000);
	xrtValueRelease(body);
	if (!Pack_Exec(Views.db, "BEGIN IMMEDIATE")) { Pack_Reply(resp, 200, NULL, false, "could not begin view task"); return; }
	int rows = 0;
	bool ok;
	char payload[80] = "{}";
	if (clean) {
		sqlite3_stmt* stmt = Views.stmt[VIEW_CLEAN_LOGS];
		ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, xrtNow() - (int64)days * 86400000) && Pack_BindInt(stmt, 2, limit));
		if (ok) rows = sqlite3_changes(Views.db);
		snprintf(payload, sizeof(payload), "{\"keepDays\":%d,\"limit\":%d}", days, limit);
	} else ok = View_FoldDays(&rows);
	char summary[80];
	snprintf(summary, sizeof(summary), "{\"processed\":%d}", rows);
	int64 task = ok ? Content_RecordCompletedTask(clean ? "view.clean" : "view.aggregate", "view-stat", 0, payload, summary) : 0;
	xvalue* result = ValueObject();
	ok = Pack_Commit(Views.db, task > 0 && result && ValueSetInt(result, "taskId", task) && ValueSetInt(result, "processed", rows));
	if (!ok) { xrtValueRelease(result); result = NULL; }
	Pack_Reply(resp, 200, result, ok, ok ? "completed" : "view task failed");
}

void View_Aggregate(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{ (void)s; (void)h; (void)session; View_Maintenance(req, resp, false); }

void View_Clean(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{ (void)s; (void)h; (void)session; View_Maintenance(req, resp, true); }

void View_Page(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)s; (void)h; (void)session;
	if (Pack_Method(req, resp, XHTTP_METHOD_GET)) xsHttpReplyAuto(resp, 200,
		"Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\n", ViewWorkbench, strlen(ViewWorkbench));
}
