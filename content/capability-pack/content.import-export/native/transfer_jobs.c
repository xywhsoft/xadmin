#include "transfer_internal.h"

static bool Transfer_TimedRows(sqlite3_stmt* stmt, xvalue* rows, const char* const* keys, int count, unsigned text,
	const char* firstTime, int first, bool jobs)
{
	int rc;
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		bool ok = row && Pack_ReadColumns(row, stmt, keys, count, text) &&
			(!jobs || ValueSetInt(row, "operatorId", sqlite3_column_int64(stmt, first - 1))) &&
			Pack_SetTime(row, firstTime, sqlite3_column_int64(stmt, first)) &&
			(!jobs || Pack_SetTime(row, "finishTimeText", sqlite3_column_int64(stmt, first + 1))) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
		if (!ok) return false;
	}
	return rc == SQLITE_DONE;
}

static void Transfer_ListJobs(XS_RequestObject req, XS_ResponseObject resp, bool imports)
{
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	static const char* const importKeys[] = {"id", "sourceName", "status", "totalCount", "successCount", "failCount", "reportJson"};
	static const char* const exportKeys[] = {"id", "exportType", "status", "totalCount", "filterJson", "resultJson"};
	int limit = Pack_Limit(Pack_Query(req, "limit", 0), TransferMaxJobs, TransferMaxJobs);
	char local[96];
	char* status = Core_QueryText(req, "status", local, sizeof(local));
	if (!status) { Pack_Reply(resp, 200, NULL, false, "could not read transfer status"); return; }
	TransferQuery query = imports ? (*status ? TRANSFER_IMPORT_FILTER : TRANSFER_IMPORT_LIST) :
		(*status ? TRANSFER_EXPORT_FILTER : TRANSFER_EXPORT_LIST);
	sqlite3_stmt* stmt = TransferSql[query];
	xvalue* rows = ValueArray(), *reply = ValueObject();
	int count = imports ? 7 : 6;
	bool summary = Pack_Query(req, "summary", 0) == 1;
	bool ok = rows && reply && Pack_BindInt(stmt, 1, limit) && Pack_BindInt(stmt, 3, summary) &&
		(!*status || Pack_BindText(stmt, 2, status)) &&
		Transfer_TimedRows(stmt, rows, imports ? importKeys : exportKeys, count - summary, imports ? 0x46 : 0x36,
			"createTimeText", count + 1, true);
	Pack_Reset(stmt);
	ok = ok && ValueSetInt(reply, "limit", limit) && ValueSetInt(reply, "maxJobRows", TransferMaxJobs) &&
		ValueSetText(reply, "statusFilter", status) && ValueSetRef(reply, "data", rows);
	if (status != local) xrtFree(status);
	xrtValueRelease(rows);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : "could not read transfer jobs");
}

void Transfer_ImportJobs(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Transfer_ListJobs(req, resp, true);
}

void Transfer_ExportJobs(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Transfer_ListJobs(req, resp, false);
}

void Transfer_Replay(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	xvalue* body = Transfer_Body(req, resp);
	if (!body) return;
	int64 id = ValueInt(body, "id");
	xrtValueRelease(body);
	if (id <= 0) { Pack_Reply(resp, 200, NULL, false, "import job id is required"); return; }
	sqlite3_stmt* stmt = TransferSql[TRANSFER_IMPORT_REPORT];
	xvalue* report = NULL;
	if (Pack_BindInt(stmt, 1, id) && sqlite3_step(stmt) == SQLITE_ROW) {
		const char* json = (const char*)sqlite3_column_text(stmt, 0);
		if (json && *json) report = xrtJsonParse(xrtStrViewN(json, sqlite3_column_bytes(stmt, 0)));
	}
	Pack_Reset(stmt);
	xvalue* items = ValueArray(), *reply = ValueObject();
	bool ok = report && items && reply, truncated = false;
	for (size_t i = 0; ok && xrtValueType(report) == XVALUE_ARRAY && i < ValueCount(report); i++) {
		const xvalue* row = xrtValueArrayGet(report, i);
		const xvalue* data = ValueGet(row, "data");
		if (ValueBool(row, "ok") || xrtValueType(data) != XVALUE_OBJECT) continue;
		if (ValueCount(items) >= (size_t)TransferMaxBatch) { truncated = true; break; }
		ok = ValueArrayRef(items, data);
	}
	ok = ok && ValueSetInt(reply, "jobId", id) && ValueSetInt(reply, "failedCount", ValueCount(items)) &&
		ValueSetInt(reply, "maxBatchRows", TransferMaxBatch) && ValueSetBool(reply, "truncated", truncated) && ValueSetRef(reply, "items", items);
	xrtValueRelease(report);
	xrtValueRelease(items);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? "replay rows loaded" : "import job report is empty");
}

static bool Transfer_StatsRows(xvalue* data, const char* key, TransferQuery query, const char* const* columns, bool failures, int limit)
{
	sqlite3_stmt* stmt = TransferSql[query];
	xvalue* rows = ValueArray();
	int count = failures ? 7 : 6;
	bool ok = rows && (!failures || Pack_BindInt(stmt, 1, limit)) &&
		Transfer_TimedRows(stmt, rows, columns, count, failures ? 6 : 1,
			failures ? "finishTimeText" : "lastFinishTimeText", count - 1, false) && ValueSetRef(data, key, rows);
	Pack_Reset(stmt);
	xrtValueRelease(rows);
	return ok;
}

void Transfer_Stats(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	const char* const imports[] = {"importJobCount", "importTotalCount", "importSuccessCount", "importFailCount", "importLastFinishTime"};
	const char* const exports[] = {"exportJobCount", "exportTotalCount", "exportLastFinishTime"};
	const char* const statuses[] = {"status", "jobCount", "totalCount", "successCount", "failCount", "lastFinishTime"};
	const char* const failures[] = {"id", "sourceName", "status", "totalCount", "successCount", "failCount", "finishTime"};
	int limit = TransferMaxBatch < 20 ? TransferMaxBatch : 20;
	xvalue* data = ValueObject(), *reply = ValueObject();
	bool ok = data && reply && Pack_Exec(TransferDb, "BEGIN");
	if (ok) {
		sqlite3_stmt* stmt = TransferSql[TRANSFER_IMPORT_TOTALS];
		ok = sqlite3_step(stmt) == SQLITE_ROW && Pack_ReadColumns(data, stmt, imports, 5, 0) &&
			Pack_SetTime(data, "importLastFinishTimeText", sqlite3_column_int64(stmt, 4));
		Pack_Reset(stmt);
		stmt = TransferSql[TRANSFER_EXPORT_TOTALS];
		ok = ok && sqlite3_step(stmt) == SQLITE_ROW && Pack_ReadColumns(data, stmt, exports, 3, 0) &&
			Pack_SetTime(data, "exportLastFinishTimeText", sqlite3_column_int64(stmt, 2));
		Pack_Reset(stmt);
		ok = ok && Transfer_StatsRows(data, "importStatus", TRANSFER_IMPORT_STATUSES, statuses, false, limit) &&
			Transfer_StatsRows(data, "exportStatus", TRANSFER_EXPORT_STATUSES, statuses, false, limit) &&
			Transfer_StatsRows(data, "importFailureSamples", TRANSFER_IMPORT_FAILURES, failures, true, limit) &&
			ValueSetInt(data, "failureSampleLimit", limit) && ValueSetRef(reply, "data", data);
		ok = Pack_Commit(TransferDb, ok);
	}
	xrtValueRelease(data);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : "could not read transfer statistics");
}
