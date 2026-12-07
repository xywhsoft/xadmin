#include "view_internal.h"

static bool View_IsMember(const xvalue* session)
{
	return ValueInt(session, "memberID") > 0 || ValueInt(session, "memberId") > 0 || ValueInt(session, "id") > 0;
}

bool View_DetailData(xvalue* page, XS_RequestObject req, xvalue* session)
{
	(void)req;
	return ValueSetText(page, "viewApi", Views.api) && ValueSetText(page, "viewVisitorStorageKey", Views.visitorStorageKey) &&
		ValueSetBool(page, "recordView", Views.trackGuest || View_IsMember(session));
}

static bool View_FindVisitor(int64 content, const char* visitor, int64 now, bool* unique)
{
	sqlite3_stmt* stmt = Views.stmt[VIEW_VISITOR];
	int rc = Pack_BindInt(stmt, 1, content) && Pack_BindText(stmt, 2, visitor) ? sqlite3_step(stmt) : SQLITE_ERROR;
	*unique = rc == SQLITE_DONE || (rc == SQLITE_ROW && Views.windowSeconds > 0 &&
		sqlite3_column_int64(stmt, 0) < now - (int64)Views.windowSeconds * 1000);
	Pack_Reset(stmt);
	return rc == SQLITE_DONE || rc == SQLITE_ROW;
}

static bool View_WriteLog(int64 content, const char* visitor, XS_RequestObject req, const xvalue* body, int64 now)
{
	const char* referer = XP_Text(body, "referer", 4096);
	const char* agent = XP_Text(body, "userAgent", 1024);
	if (!agent) agent = XAdmin_PluginReqHeader(req, "User-Agent");
	if (agent && strlen(agent) > 1024) agent = NULL;
	sqlite3_stmt* stmt = Views.stmt[VIEW_LOG];
	return Pack_Done(stmt, Pack_BindInt(stmt, 1, content) && Pack_BindText(stmt, 2, visitor) &&
		Pack_BindText(stmt, 3, XAdmin_ReqRemote(req)) && Pack_BindText(stmt, 4, referer) && Pack_BindText(stmt, 5, agent) &&
		Pack_BindInt(stmt, 6, now)) && sqlite3_changes(Views.db) == 1;
}

static bool View_Add(int64 content, const char* day, int64 now, bool unique)
{
	sqlite3_stmt* counter = Views.stmt[VIEW_ADD], *daily = Views.stmt[VIEW_ADD_DAY];
	return Pack_Done(counter, Pack_BindInt(counter, 1, content) && Pack_BindInt(counter, 2, unique) && Pack_BindInt(counter, 3, now)) &&
		sqlite3_changes(Views.db) == 1 &&
		Pack_Done(daily, Pack_BindInt(daily, 1, content) && Pack_BindText(daily, 2, day) && Pack_BindInt(daily, 3, unique)) &&
		sqlite3_changes(Views.db) == 1;
}

void View_Record(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* body = Pack_Body(req, resp, Views.maxBody, "view record request body is too large");
	if (!body) return;
	int64 id = ValueInt(body, "contentId"), now = xrtNow();
	const char* input = ValueText(body, "visitorKey");
	const char* visitor = input && *input ? XP_Text(body, "visitorKey", 128) : "anonymous";
	const char* message = id <= 0 ? "missing contentId" : !Views.trackGuest && !View_IsMember(session) ? "guest tracking is disabled" :
		!Pack_MetricKey(visitor) ? "visitor key is invalid" : NULL;
	xdatetime date;
	char day[32];
	if (!message) {
		if (!xrtTimeSplit(now, &date)) message = "invalid visit time";
		else snprintf(day, sizeof(day), "%04lld-%02d-%02d", (long long)date.Year, date.Month, date.Day);
	}
	xvalue* result = message ? NULL : ValueObject();
	if (!message && (!result || !Pack_Exec(Views.db, "BEGIN IMMEDIATE"))) message = "could not begin view transaction";
	if (!message) {
		bool readable = Content_CanReadPublic(id, req, session), unique = false;
		bool ok = readable && (!Views.log || (View_FindVisitor(id, visitor, now, &unique) && View_WriteLog(id, visitor, req, body, now))) &&
			View_Add(id, day, now, unique) && ValueSetInt(result, "contentId", id) && ValueSetBool(result, "unique", unique) &&
			ValueSetInt(result, "uniqueWindowSeconds", Views.windowSeconds);
		if (!Pack_Commit(Views.db, ok)) message = readable ? "view counter save failed" : "content item not found";
	}
	xrtValueRelease(body);
	if (message) { xrtValueRelease(result); result = NULL; }
	Pack_Reply(resp, 200, result, !message, message ? message : "recorded");
}

void View_Status(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 id = Pack_Query(req, "contentId", 0);
	if (!Content_CanReadPublic(id, req, session)) {
		Pack_Reply(resp, 200, NULL, false, "content item not found");
		return;
	}
	sqlite3_stmt* stmt = Views.stmt[VIEW_READ];
	int rc = Pack_BindInt(stmt, 1, id) ? sqlite3_step(stmt) : SQLITE_ERROR;
	xvalue* result = ValueObject();
	bool ok = result && (rc == SQLITE_ROW || rc == SQLITE_DONE) && ValueSetInt(result, "contentId", id) &&
		ValueSetInt(result, "viewCount", rc == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : 0) &&
		ValueSetInt(result, "uniqueViewCount", rc == SQLITE_ROW ? sqlite3_column_int64(stmt, 1) : 0);
	Pack_Reset(stmt);
	Pack_Reply(resp, ok ? 200 : 500, result, ok, ok ? "ok" : "could not read view counters");
}

static bool View_ReadRank(sqlite3_stmt* stmt, void* rows)
{
	static const char* const keys[] = {"contentId", "viewCount", "uniqueViewCount", "lastViewTime"};
	return Pack_ReadRows(stmt, rows, keys, sizeof(keys) / sizeof(*keys), 0);
}

void View_Rank(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	if (!Views.rankEnabled) { Pack_Reply(resp, 200, NULL, false, "view rank API is disabled"); return; }
	int limit = Pack_Limit(Pack_Query(req, "limit", Views.maxRank), Views.maxRank, Views.maxRank);
	xvalue* result = ValueObject(), *rows = ValueArray();
	sqlite3_stmt* stmt = Views.rank.statement;
	bool bound = result && rows && Pack_BindInt(stmt, Views.rankLimitIndex, limit);
	bool ok = bound && Content_RunPublicQuery(&Views.rank, req, session, View_ReadRank, rows) &&
		ValueSetInt(result, "limit", limit) && ValueSetInt(result, "maxRankRows", Views.maxRank) && ValueSetRef(result, "data", rows);
	if (!bound) Pack_Reset(stmt);
	xrtValueRelease(rows);
	Pack_Reply(resp, ok ? 200 : 500, result, ok, ok ? "ok" : "could not read view rank");
}
