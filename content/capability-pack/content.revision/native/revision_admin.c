#include "revision_internal.h"

void Revision_List(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int limit = Pack_Limit(Pack_Query(req, "limit", 0), Revision.listMax, Revision.listMax);
	int64 contentId = Pack_Query(req, "contentId", 0), status = Pack_Query(req, "status", INT32_MAX);
	char local[96];
	char* action = Core_QueryText(req, "action", local, sizeof(local));
	if (!action) { Pack_Reply(resp, 500, NULL, false, "could not read revision action"); return; }
	unsigned mask = (contentId > 0 ? 1 : 0) | (*action ? 2 : 0) | (status != INT32_MAX ? 4 : 0);
	sqlite3_stmt* stmt = Revision.lists[mask];
	xvalue* rows = ValueArray(), *reply = ValueObject();
	bool ok = rows && reply && Pack_BindInt(stmt, 1, limit) &&
		(!(mask & 1) || Pack_BindInt(stmt, 2, contentId)) && (!(mask & 2) || Pack_BindText(stmt, 3, action)) &&
		(!(mask & 4) || Pack_BindInt(stmt, 4, status));
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = row && Revision_ReadSummary(row, stmt) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	Pack_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetInt(reply, "limit", limit) && ValueSetInt(reply, "maxListRows", Revision.listMax) &&
		ValueSetInt(reply, "contentIdFilter", contentId) && ValueSetText(reply, "actionFilter", action) &&
		(!(mask & 4) || ValueSetInt(reply, "statusFilter", status)) && ValueSetRef(reply, "data", rows);
	if (action != local) xrtFree(action);
	xrtValueRelease(rows);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : "could not read revisions");
}

void Revision_Detail(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 id = Pack_Query(req, "id", 0);
	xvalue* row = Revision_Load(id), *reply = ValueObject();
	bool ok = row && reply && ValueSetRef(reply, "data", row);
	xrtValueRelease(row);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : id <= 0 ? "revision id is required" : "revision not found");
}

static bool Revision_CurrentTimes(xvalue* row)
{
	int64 created = ValueInt(row, "createTime"), updated = ValueInt(row, "updateTime");
	return ValueSetOwnedText(row, "createTimeText", created > 0 ? XrtTimeText(created, TIME_TEXT_DATETIME) : NULL) &&
		ValueSetOwnedText(row, "updateTimeText", updated > 0 ? XrtTimeText(updated, TIME_TEXT_DATETIME) : NULL);
}

static void Revision_Comparison(XS_RequestObject req, XS_ResponseObject resp, bool current)
{
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 id = Pack_Query(req, "id", 0), baseId = Pack_Query(req, "baseId", 0);
	xvalue* target = Revision_Load(id), *base = NULL;
	const char* failure = id <= 0 ? "revision id is required" : !target ? "revision not found" : NULL;
	if (!failure) {
		if (current) {
			int status;
			base = Content_ReadModelItem(ValueInt(target, "contentId"), &status);
			if (!base || !Revision_CurrentTimes(base)) failure = status == 404 ? "current content item not found" : "could not read current content";
		} else {
			if (baseId <= 0) baseId = Revision_Previous(target);
			base = Revision_Load(baseId);
		}
	}
	xvalue* delta = failure ? NULL : Revision_Compare(base, target);
	xvalue* report = ValueObject(), *reply = ValueObject();
	const char* from = current ? "current" : "base";
	bool ok = delta && report && reply &&
		(base ? ValueSetRef(report, from, base) : ValueSetOwn(report, from, xrtValueNull())) &&
		ValueSetRef(report, "target", target) && ValueSetRef(report, "changes", delta) &&
		ValueSetInt(report, "changeCount", ValueCount(delta)) &&
		(!current || ValueSetInt(report, "contentId", ValueInt(target, "contentId"))) && ValueSetRef(reply, "data", report);
	xrtValueRelease(delta);
	xrtValueRelease(report);
	xrtValueRelease(base);
	xrtValueRelease(target);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : failure ? failure : "could not compare revisions");
}

void Revision_Diff(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Revision_Comparison(req, resp, false);
}

void Revision_RestorePreview(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Revision_Comparison(req, resp, true);
}

static const char* Revision_RestoreItem(xvalue* row, int64 id, xvalue* reply, XS_RequestObject req, xvalue* session)
{
	xvalue* data = ValueGet(row, "data");
	int64 contentId = ValueInt(row, "contentId");
	if (contentId <= 0) return "revision not found";
	if (xrtValueType(data) != XVALUE_OBJECT) return "revision payload is invalid";
	if (!ValueSetRef(data, Content_ModelTitleField(), ValueGet(row, "title"))) return "could not prepare revision payload";
	ContentMutation change = {.kind = CONTENT_SAVE_ITEM, .id = contentId, .data = data,
		.origin = CONTENT_MUTATION_RESTORE, .draft = ValueBool(row, "isDraft"), .status = ValueInt(row, "status"),
		.categoryId = ValueInt(row, "categoryId"), .request = req, .session = session};
	if (!Content_MutationAllowed(&change)) return "content write denied by model policy";
	/* Build the success response from the actual stored model row inside the
	 * transaction so a report failure can still roll back the restore. */
	ContentMutationBatch batch;
	if (!Content_BeginMutationBatch(&batch, 1)) return "could not begin revision restore";
	bool ok = Content_ApplyBatchMutation(&batch, &change);
	const char* failure = ok ? NULL : change.error;
	int status;
	xvalue* saved = ok ? Content_ReadModelItem(contentId, &status) : NULL;
	xtime nativeTime = change.time > 0 ? change.time : xrtNow();
	ok = saved && ValueSetInt(reply, "revisionId", id) && ValueSetInt(reply, "contentId", contentId) &&
		ValueSetRef(reply, "title", ValueGet(saved, "title")) && ValueSetInt(reply, "status", ValueInt(saved, "status")) &&
		ValueSetInt(reply, "categoryId", ValueInt(saved, "categoryId")) && ValueSetBool(reply, "isDraft", ValueBool(saved, "isDraft")) &&
		ValueSetInt(reply, "updateTime", nativeTime);
	xrtValueRelease(saved);
	return Content_EndMutationBatch(&batch, ok) ? NULL : failure ? failure : "revision restore rolled back";
}

void Revision_Restore(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* body = Pack_Body(req, resp, Revision.requestMax, "revision request body is too large");
	if (!body) return;
	int64 id = ValueInt(body, "id");
	xrtValueRelease(body);
	xvalue* target = Revision_Load(id), *reply = ValueObject();
	const char* failure = id <= 0 ? "revision id is required" : !target ? "revision not found" :
		!reply ? "could not prepare revision restore" : Revision_RestoreItem(target, id, reply, req, session);
	xrtValueRelease(target);
	if (failure) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, !failure, failure ? failure : "restored");
}

static bool Revision_ReadStatusStats(xvalue* data, const char* name, bool action)
{
	const char* keys[] = {action ? "action" : "status", "count", "lastTime"};
	sqlite3_stmt* stmt = Revision.sql[action ? REVISION_ACTIONS : REVISION_STATUSES];
	xvalue* values = ValueArray();
	bool ok = values != NULL;
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = row && Pack_ReadColumns(row, stmt, keys, 3, action ? 1 : 0) &&
			Pack_SetTime(row, "lastTimeText", sqlite3_column_int64(stmt, 2)) && ValueArrayRef(values, row);
		xrtValueRelease(row);
	}
	Pack_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetRef(data, name, values);
	xrtValueRelease(values);
	return ok;
}

void Revision_Stats(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	static const char* const keys[] = {"totalCount", "contentCount", "maxRevisionNo", "lastCreateTime"};
	xvalue* data = ValueObject(), *reply = ValueObject();
	bool ok = data && reply && Pack_Exec(Revision.db, "BEGIN");
	if (ok) {
		sqlite3_stmt* stmt = Revision.sql[REVISION_TOTALS];
		ok = sqlite3_step(stmt) == SQLITE_ROW && Pack_ReadColumns(data, stmt, keys, 4, 0) &&
			Pack_SetTime(data, "lastCreateTimeText", sqlite3_column_int64(stmt, 3));
		Pack_Reset(stmt);
		ok = ok && Revision_ReadStatusStats(data, "actionStats", true) && Revision_ReadStatusStats(data, "statusStats", false) &&
			ValueSetRef(reply, "data", data);
		ok = Pack_Commit(Revision.db, ok);
	}
	xrtValueRelease(data);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : "could not read revision statistics");
}

void Revision_Page(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (Pack_Method(req, resp, XHTTP_METHOD_GET))
		xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\n",
			RevisionWorkbench, strlen(RevisionWorkbench));
}
