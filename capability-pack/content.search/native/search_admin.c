#include "search_internal.h"
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
#include "packs/content.audit-log/native/audit_log.h"
#endif

void Search_Rebuild(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Pack_Method(req, resp, XHTTP_METHOD_POST)) return;
	int limit = Pack_Limit(Pack_Query(req, "limit", 0), Search.maxRebuild, Search.maxRebuild);
	int64 offset = Pack_Query(req, "offset", 0);
	if (offset < 0) offset = 0;
	int indexed = 0;
	bool more = false;
	xvalue* reply = ValueObject();
	bool ok = reply && Pack_Exec(Search.db, "BEGIN IMMEDIATE");
	if (ok) {
		ok = Search_RebuildRows(limit, offset, true, &indexed, &more);
		int64 task = 0;
		char details[192];
		snprintf(details, sizeof(details), "{\"total\":%d,\"indexed\":%d,\"offset\":%lld,\"limit\":%d,\"hasMore\":%d}",
			indexed, indexed, (long long)offset, limit, more ? 1 : 0);
		if (ok) task = Content_RecordCompletedTask("content.search.rebuild", "content_search_index", 0, details, details);
		ok = ok && task > 0 && ValueSetInt(reply, "total", indexed) && ValueSetInt(reply, "indexed", indexed) &&
			ValueSetInt(reply, "offset", offset) && ValueSetInt(reply, "limit", limit) && ValueSetBool(reply, "hasMore", more) &&
			ValueSetInt(reply, "nextOffset", more ? offset + indexed : offset) && ValueSetInt(reply, "maxRebuildRows", Search.maxRebuild) &&
			ValueSetInt(reply, "backgroundTaskId", task) && ValueSetBool(reply, "queued", true);
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
		ok = ok && AuditLog_Record("search_index", 0, "search.rebuild", "rebuild search index", details, req, session);
#else
		(void)session;
#endif
		ok = Pack_Commit(Search.db, ok);
	}
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? "search index rebuilt" : "search rebuild rolled back");
}

void Search_Stats(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	sqlite3_stmt* stmt = Search.stmt[SEARCH_STATS];
	xvalue* reply = ValueObject(), *data = ValueObject();
	bool ok = data && reply && sqlite3_step(stmt) == SQLITE_ROW;
	if (ok) {
		int64 contents = sqlite3_column_int64(stmt, 0), indexed = sqlite3_column_int64(stmt, 1), updated = sqlite3_column_int64(stmt, 2);
		ok = ValueSetInt(data, "contentCount", contents) && ValueSetInt(data, "indexCount", indexed) &&
			ValueSetInt(data, "missingCount", contents > indexed ? contents - indexed : 0) &&
			ValueSetInt(data, "dirtyCount", sqlite3_column_int64(stmt, 3)) &&
			ValueSetInt(data, "lastUpdate", updated) && Pack_SetTime(data, "lastUpdateText", updated) && ValueSetRef(reply, "data", data);
	}
	Pack_Reset(stmt);
	xrtValueRelease(data);
	Pack_Reply(resp, ok ? 200 : 500, reply, ok, ok ? NULL : "could not read search statistics");
}

void Search_Page(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (Pack_Method(req, resp, XHTTP_METHOD_GET))
		xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\n",
			SearchWorkbench, strlen(SearchWorkbench));
}
