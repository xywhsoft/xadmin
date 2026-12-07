#include "transfer_internal.h"

static bool Transfer_RecordExport(const TransferSelection* selection, TransferPage* page, xvalue* reply,
	XS_RequestObject req, xvalue* session)
{
	xvalue* rows = Transfer_ExportFields(selection, page);
	int64 n = ValueCount(rows), next = page->offset + n;
	bool more = next < page->total;
	char filter[160];
	snprintf(filter, sizeof(filter), "{\"offset\":%lld,\"limit\":%d,\"sync\":true}", (long long)page->offset, page->limit);
	char* json = rows ? xrtJsonStringify(rows, false, NULL) : NULL;
	sqlite3_stmt* stmt = TransferSql[TRANSFER_EXPORT_SAVE];
	bool ok = json && Pack_Done(stmt, Pack_BindInt(stmt, 1, n) && Pack_BindText(stmt, 2, filter) &&
		Pack_BindText(stmt, 3, json) && Pack_BindInt(stmt, 4, ValueInt(session, "id")) && Pack_BindInt(stmt, 5, xrtNow())) &&
		sqlite3_changes(TransferDb) == 1;
	if (ok) {
		int64 id = sqlite3_last_insert_rowid(TransferDb);
		char result[160];
		snprintf(result, sizeof(result), "{\"jobId\":%lld,\"total\":%lld,\"exported\":%lld,\"hasMore\":%s}",
			(long long)id, (long long)page->total, (long long)n, more ? "true" : "false");
		int64 task = Content_RecordCompletedTask("content.export.process", "content_export_job", id, filter, result);
		ok = task > 0 && Transfer_Audit("export_job", id, "export.json", "content json export", result, req, session) &&
			ValueSetInt(reply, "jobId", id) && ValueSetBool(reply, "jobSaved", true) &&
			ValueSetInt(reply, "totalCount", page->total) && ValueSetInt(reply, "exportedCount", n) &&
			ValueSetInt(reply, "offset", page->offset) && ValueSetInt(reply, "limit", page->limit) &&
			ValueSetInt(reply, "maxExportRows", TransferMaxExport) && ValueSetBool(reply, "defaultCapped", page->defaultCapped) &&
			ValueSetInt(reply, "nextOffset", next) && ValueSetBool(reply, "hasMore", more) &&
			ValueSetInt(reply, "backgroundTaskId", task) && ValueSetBool(reply, "queued", true) &&
			ValueSetRef(reply, "fieldPlan", selection->plan) && ValueSetRef(reply, "data", rows);
	}
	xrtFree(json);
	xrtValueRelease(rows);
	return ok;
}

void Transfer_Export(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	int method = xsReqMethodID(req);
	xvalue* body = (method == XHTTP_METHOD_GET || method == XHTTP_METHOD_HEAD ||
		(method == XHTTP_METHOD_POST && !XAdmin_ReqBodyLen(req))) ? ValueObject() : Transfer_Body(req, resp);
	if (!body) return;
	int64 limit = ValueInt(body, "limit");
	int64 offset = ValueInt(body, "offset");
	TransferPage page = {.limit = Pack_Limit(limit, TransferMaxExport, TransferMaxExport),
		.offset = offset >= 0 ? offset : 0, .defaultCapped = limit <= 0};
	TransferSelection selection = {0};
	xvalue* reply = ValueObject();
	bool ok = reply && Transfer_SelectFields(&selection, ValueGet(body, "fields")) && Pack_Exec(TransferDb, "BEGIN IMMEDIATE");
	if (ok) ok = Pack_Commit(TransferDb, Transfer_RecordExport(&selection, &page, reply, req, session));
	Transfer_FreeSelection(&selection);
	xrtValueRelease(body);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? "export finished" : "export rolled back");
}

void Transfer_Download(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 id = Pack_Query(req, "id", 0);
	if (id <= 0) { Pack_Reply(resp, 200, NULL, false, "export job id is required"); return; }
	sqlite3_stmt* stmt = TransferSql[TRANSFER_EXPORT_RESULT];
	int rc = Pack_BindInt(stmt, 1, id) ? sqlite3_step(stmt) : SQLITE_ERROR;
	if (rc == SQLITE_ROW) {
		const void* json = sqlite3_column_text(stmt, 0);
		Transfer_SendDownload(resp, "content-export", id, json ? json : "[]", json ? sqlite3_column_bytes(stmt, 0) : 2);
	} else Pack_Reply(resp, 200, NULL, false, rc == SQLITE_DONE ? "export job not found" : "failed to load export job");
	Pack_Reset(stmt);
}
