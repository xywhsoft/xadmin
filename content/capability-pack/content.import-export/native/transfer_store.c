#include "transfer_internal.h"

#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
#include "packs/content.audit-log/native/audit_log.h"
#endif

sqlite3* TransferDb;
sqlite3_stmt* TransferSql[TRANSFER_QUERY_COUNT];
sqlite3_stmt* TransferPreviewSql;
int TransferMaxBatch, TransferMaxExport, TransferMaxJobs, TransferMaxRequest;

/* Summary requests skip loading the report and result payloads from SQLite. */
#define IMPORT_LIST "SELECT id,source_name,status,total_count,success_count,fail_count,CASE WHEN NOT ?3 THEN report_json END,operator_id,create_time,finish_time FROM content_import_job"
#define EXPORT_LIST "SELECT id,export_type,status,total_count,filter_json,CASE WHEN NOT ?3 THEN result_json END,operator_id,create_time,finish_time FROM content_export_job"
#define JOB_ORDER " ORDER BY create_time DESC,id DESC LIMIT ?1"
#define IMPORT_COUNTS "COUNT(*),COALESCE(SUM(total_count),0),COALESCE(SUM(success_count),0),COALESCE(SUM(fail_count),0),COALESCE(MAX(finish_time),0)"
#define EXPORT_COUNTS "COUNT(*),COALESCE(SUM(total_count),0),COALESCE(MAX(finish_time),0)"

static const char* const TransferStatements[] = {
	[TRANSFER_CONTENT_EXISTS] = "SELECT 1 FROM content_item WHERE id=?1 AND delete_time=0",
	[TRANSFER_CONTENT_COUNT] = "SELECT COUNT(*) FROM content_item WHERE delete_time=0",
	[TRANSFER_IMPORT_SAVE] = "INSERT INTO content_import_job(source_name,status,total_count,success_count,fail_count,"
		"report_json,operator_id,create_time,finish_time) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?8)",
	[TRANSFER_EXPORT_SAVE] = "INSERT INTO content_export_job(export_type,status,total_count,filter_json,result_json,operator_id,create_time,finish_time)"
		" VALUES('json','finished',?1,?2,?3,?4,?5,?5)",
	[TRANSFER_IMPORT_LIST] = IMPORT_LIST JOB_ORDER,
	[TRANSFER_IMPORT_FILTER] = IMPORT_LIST " WHERE status=?2" JOB_ORDER,
	[TRANSFER_EXPORT_LIST] = EXPORT_LIST JOB_ORDER,
	[TRANSFER_EXPORT_FILTER] = EXPORT_LIST " WHERE status=?2" JOB_ORDER,
	[TRANSFER_IMPORT_REPORT] = "SELECT report_json FROM content_import_job WHERE id=?1",
	[TRANSFER_EXPORT_RESULT] = "SELECT result_json FROM content_export_job WHERE id=?1 AND status='finished'",
	[TRANSFER_IMPORT_TOTALS] = "SELECT " IMPORT_COUNTS " FROM content_import_job",
	[TRANSFER_EXPORT_TOTALS] = "SELECT " EXPORT_COUNTS " FROM content_export_job",
	[TRANSFER_IMPORT_STATUSES] = "SELECT status," IMPORT_COUNTS " FROM content_import_job GROUP BY status ORDER BY COUNT(*) DESC,status",
	[TRANSFER_EXPORT_STATUSES] = "SELECT status,COUNT(*),COALESCE(SUM(total_count),0),0,0,COALESCE(MAX(finish_time),0)"
		" FROM content_export_job GROUP BY status ORDER BY COUNT(*) DESC,status",
	[TRANSFER_IMPORT_FAILURES] = "SELECT id,source_name,status,total_count,success_count,fail_count,finish_time"
		" FROM content_import_job WHERE fail_count>0 ORDER BY finish_time DESC,id DESC LIMIT ?1",
	[TRANSFER_STAGE_REPORT] = "UPDATE content_import_job SET report_json=?2 WHERE id=?1",
	[TRANSFER_STAGE_SAVE] = "INSERT INTO content_import_payload(job_id,payload) VALUES(?1,?2)",
	[TRANSFER_STAGE_RESULT] = "SELECT p.payload,j.report_json FROM content_import_job j"
		" LEFT JOIN content_import_payload p ON p.job_id=j.id WHERE j.id=?1 AND j.status='staged'"
};

bool Transfer_Configure(const xvalue* config)
{
	TransferMaxBatch = Pack_Limit(ValueInt(config, "maxBatchRows"), 200, 1000);
	TransferMaxExport = Pack_Limit(ValueInt(config, "maxExportRows"), 1000, 5000);
	TransferMaxJobs = Pack_Limit(ValueInt(config, "maxJobRows"), 200, 1000);
	TransferMaxRequest = Pack_Limit(ValueInt(config, "maxRequestBytes"), 1048576, 4194304);
	return true;
}

bool Transfer_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	TransferDb = db;
	for (size_t i = 0; i < TRANSFER_QUERY_COUNT; i++)
		if (sqlite3_prepare_v3(db, TransferStatements[i], -1, SQLITE_PREPARE_PERSISTENT, &TransferSql[i], NULL) != SQLITE_OK)
			return false;
	if (!Transfer_StartFields() || !Content_PrepareMutationPreview(&TransferPreviewSql) || !Transfer_MigrateStages(handle)) return false;
	char* href = xrtFormat("/admin/view/plugin/%s/pack/content_import_export", xid);
	XAdminMenuDecl menu = {.key = "content.import-export", .title = "导入导出",
		.type = 1, .open_type = "_component", .href = href, .sort = 330, .visible = true};
	bool ok = href && Content_RegisterPackMenu(handle, &menu) == 0;
	xrtFree(href);
	return ok;
}

void Transfer_Stop(void)
{
	for (size_t i = 0; i < TRANSFER_QUERY_COUNT; i++) {
		sqlite3_finalize(TransferSql[i]);
		TransferSql[i] = NULL;
	}
	sqlite3_finalize(TransferPreviewSql);
	TransferPreviewSql = NULL;
	Transfer_StopFields();
	Transfer_StopStages();
	TransferDb = NULL;
}

bool Transfer_Blank(const char* text)
{
	return !text || !text[strspn(text, " \t\r\n")];
}

xvalue* Transfer_Body(XS_RequestObject req, XS_ResponseObject resp)
{
	return Pack_Body(req, resp, TransferMaxRequest, "import-export request body is too large");
}

int64 Transfer_SaveImport(const char* name, const char* status, int total, int good, int failed, const char* report, const xvalue* session)
{
	sqlite3_stmt* stmt = TransferSql[TRANSFER_IMPORT_SAVE];
	bool ok = Pack_Done(stmt, Pack_BindText(stmt, 1, name) && Pack_BindText(stmt, 2, status) && Pack_BindInt(stmt, 3, total) &&
		Pack_BindInt(stmt, 4, good) && Pack_BindInt(stmt, 5, failed) && Pack_BindText(stmt, 6, report) &&
		Pack_BindInt(stmt, 7, ValueInt(session, "id")) && Pack_BindInt(stmt, 8, xrtNow())) && sqlite3_changes(TransferDb) == 1;
	return ok ? sqlite3_last_insert_rowid(TransferDb) : 0;
}

bool Transfer_Audit(const char* target, int64 id, const char* action, const char* subject, const char* details,
	XS_RequestObject req, xvalue* session)
{
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
	return AuditLog_Record(target, id, action, subject, details, req, session);
#else
	(void)target; (void)id; (void)action; (void)subject; (void)details; (void)req; (void)session;
	return true;
#endif
}

void Transfer_SendDownload(XS_ResponseObject resp, const char* prefix, int64 id, const void* bytes, size_t size)
{
	char headers[192];
	snprintf(headers, sizeof(headers),
		"Content-Type: application/json; charset=utf-8\r\nContent-Disposition: attachment; filename=\"%s-%lld.json\"\r\nCache-Control: no-store\r\n",
		prefix, (long long)id);
	xsHttpReplyAuto(resp, 200, headers, bytes, size);
}

void Transfer_Page(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (Pack_Method(req, resp, XHTTP_METHOD_GET))
		xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\n",
			TransferWorkbench, strlen(TransferWorkbench));
}
