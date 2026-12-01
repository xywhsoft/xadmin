#include "form_internal.h"

#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
#include "packs/content.audit-log/native/audit_log.h"
#endif

sqlite3* FormDb;
FormConfig FormOptions;
sqlite3_stmt* FormSql[FORM_STATEMENT_COUNT];

static sqlite3_stmt* SubmissionLists[8];
static sqlite3_stmt* NotificationLists[16];

static const char* const Statements[FORM_STATEMENT_COUNT] = {
	[FORM_LOOKUP_ID] = "SELECT id,content_id,schema_version FROM content_form WHERE id=?1 AND status=1 AND delete_time=0",
	[FORM_LOOKUP_KEY] = "SELECT id,content_id,schema_version FROM content_form WHERE form_key=?1 AND status=1 AND delete_time=0",
	[FORM_SCHEMA] = "SELECT schema_json FROM content_form WHERE id=?1 AND schema_version=?2",
	[FORM_RATE] = "SELECT 1 FROM content_form_submission WHERE ip=?1 AND create_time>=?2 AND delete_time=0 LIMIT 1 OFFSET ?3",
	[FORM_SUBMIT] = "INSERT INTO content_form_submission(form_id,content_id,data_json,ip,status,create_time) VALUES(?1,?2,?3,?4,1,?5)",
	[FORM_DEFINITION_ROWS] = "SELECT id,content_id,form_key,title,schema_json,status,update_time FROM content_form "
		"WHERE delete_time=0 ORDER BY update_time DESC,id DESC LIMIT ?1",
	[FORM_INSERT] = "INSERT INTO content_form(content_id,form_key,title,schema_json,status,create_time,update_time) "
		"VALUES(?1,?2,?3,?4,?5,?6,?6)",
	[FORM_UPDATE] = "UPDATE content_form SET content_id=?1,form_key=?2,title=?3,schema_json=?4,status=?5,update_time=?6 "
		"WHERE id=?7 AND delete_time=0",
	[FORM_DELETE] = "UPDATE content_form SET delete_time=?1,update_time=?1 WHERE id=?2 AND delete_time=0",
	[FORM_BIND_CONTENT] = "SELECT 1 FROM content_item WHERE id=?1 AND delete_time=0",
	[FORM_PROCESS] = "UPDATE content_form_submission SET status=?1,process_note=?2,processed_by=?3,process_time=?4 "
		"WHERE id=?5 AND delete_time=0 RETURNING form_id,content_id",
	[FORM_SUBMISSION_TOTALS] = "SELECT COUNT(*),COUNT(DISTINCT form_id),SUM(status=2),SUM(status<>2),MAX(create_time) "
		"FROM content_form_submission WHERE delete_time=0",
	[FORM_SUBMISSION_STATUS_STATS] = "SELECT status,COUNT(*),MAX(create_time) FROM content_form_submission "
		"WHERE delete_time=0 GROUP BY status ORDER BY status",
	[FORM_SUBMISSION_FORM_STATS] = "SELECT s.form_id,f.form_key,f.title,COUNT(*),SUM(s.status=2),MAX(s.create_time) "
		"FROM content_form_submission s LEFT JOIN content_form f ON f.id=s.form_id WHERE s.delete_time=0 "
		"GROUP BY s.form_id ORDER BY COUNT(*) DESC,s.form_id LIMIT ?1",
	[FORM_NOTIFY] = "INSERT INTO content_form_notification(submission_id,form_id,content_id,event,title,body,create_time) "
		"VALUES(?1,?2,?3,?4,?5,?6,?7)",
	[FORM_NOTIFICATION_STATUS] = "UPDATE content_form_notification SET status=?1,read_time=?2 WHERE id=?3",
	[FORM_NOTIFICATION_SOURCE] = "SELECT submission_id,event FROM content_form_notification WHERE id=?1",
	[FORM_NOTIFICATION_REPLAY] = "INSERT INTO content_form_notification(submission_id,form_id,content_id,event,title,body,create_time) "
		"SELECT submission_id,form_id,content_id,'form.notification.replay',title,body,?2 FROM content_form_notification WHERE id=?1",
	[FORM_NOTIFICATION_TOTALS] = "SELECT COUNT(*),SUM(status=0),SUM(status=1) FROM content_form_notification",
	[FORM_NOTIFICATION_EVENT_STATS] = "SELECT event,COUNT(*),SUM(status=0),MAX(create_time) FROM content_form_notification "
		"GROUP BY event ORDER BY COUNT(*) DESC,event LIMIT ?1"
};

static int Form_Option(const xvalue* config, const char* key, int fallback, int minimum, int maximum)
{
	int64 value = ValueHas(config, key) ? ValueInt(config, key) : fallback;
	if (value < minimum) value = minimum == 0 ? 0 : fallback;
	return value > maximum ? maximum : (int)value;
}

bool Form_Configure(const xvalue* config)
{
	FormOptions.ipWindow = Form_Option(config, "ipWindowSeconds", 60, 1, 3600);
	FormOptions.ipLimit = Form_Option(config, "ipWindowLimit", 20, 0, 500);
	FormOptions.minSeconds = Form_Option(config, "minSubmitSeconds", 2, 0, 60);
	FormOptions.requestBytes = Form_Option(config, "maxRequestBytes", 262144, 1, 1048576);
	FormOptions.submissionBytes = Form_Option(config, "maxSubmissionBytes", 262144, 1, 1048576);
	FormOptions.maxFields = Form_Option(config, "maxFields", 100, 1, 500);
	FormOptions.listLimit = Form_Option(config, "maxListRows", 500, 1, 1000);
	FormOptions.exportLimit = Form_Option(config, "maxExportRows", 5000, 1, 10000);
	FormOptions.eventLimit = Form_Option(config, "maxNotificationStatEvents", 50, 1, 200);
	return true;
}

static bool Form_PrepareLists(sqlite3_stmt** lists, bool notifications)
{
	const char* select = notifications ?
		"SELECT s.id,s.submission_id,s.form_id,s.content_id,s.event,s.title,s.body,s.status,s.create_time,s.read_time "
		"FROM content_form_notification s WHERE 1" :
		"SELECT s.id,s.form_id,f.form_key,f.title,s.content_id,s.data_json,s.ip,s.status,s.process_note,s.processed_by,s.process_time,s.create_time "
		"FROM content_form_submission s LEFT JOIN content_form f ON f.id=s.form_id WHERE s.delete_time=0";
	for (unsigned mask = 0; mask < (notifications ? 16u : 8u); mask++) {
		char sql[512];
		int length = snprintf(sql, sizeof(sql), "%s%s%s%s%s ORDER BY s.create_time DESC,s.id DESC LIMIT ?5", select,
			mask & 1 ? " AND s.form_id=?1" : "", mask & 2 ? " AND s.content_id=?2" : "",
			mask & 4 ? " AND s.status=?3" : "", mask & 8 ? " AND s.event=?4" : "");
		if (length < 0 || length >= sizeof(sql) ||
			sqlite3_prepare_v3(FormDb, sql, -1, SQLITE_PREPARE_PERSISTENT, &lists[mask], NULL) != SQLITE_OK) return false;
	}
	return true;
}

static bool Form_PrepareOldColumns(void)
{
	const char* const columns[][2] = {
		{"process_note", "ALTER TABLE content_form_submission ADD COLUMN process_note TEXT NOT NULL DEFAULT ''"},
		{"processed_by", "ALTER TABLE content_form_submission ADD COLUMN processed_by TEXT NOT NULL DEFAULT ''"},
		{"process_time", "ALTER TABLE content_form_submission ADD COLUMN process_time INTEGER NOT NULL DEFAULT 0"}
	};
	for (size_t i = 0; i < sizeof(columns) / sizeof(*columns); i++)
		if (sqlite3_table_column_metadata(FormDb, NULL, "content_form_submission", columns[i][0], NULL, NULL, NULL, NULL, NULL) != SQLITE_OK
			&& !Pack_Exec(FormDb, columns[i][1])) return false;
	return true;
}

bool Form_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	FormDb = db;
	if (!Form_PrepareOldColumns()) return false;
	for (size_t i = 0; i < FORM_STATEMENT_COUNT; i++)
		if (sqlite3_prepare_v3(db, Statements[i], -1, SQLITE_PREPARE_PERSISTENT, &FormSql[i], NULL) != SQLITE_OK) return false;
	if (!Form_PrepareLists(SubmissionLists, false) || !Form_PrepareLists(NotificationLists, true)) return false;
	char* href = xrtFormat("/admin/view/plugin/%s/pack/content_form", xid);
	XAdminMenuDecl menu = {.key = "content.form", .parent_id = Content_PackMenuParent(), .title = "内容表单",
		.type = 1, .open_type = "_component", .href = href, .sort = 300, .visible = true};
	bool ok = href && XAdmin_RegisterMenu(handle, &menu, NULL, NULL) == 0;
	xrtFree(href);
	return ok;
}

void Form_Stop(void)
{
	for (size_t i = 0; i < FORM_STATEMENT_COUNT; i++) sqlite3_finalize(FormSql[i]);
	for (size_t i = 0; i < 8; i++) sqlite3_finalize(SubmissionLists[i]);
	for (size_t i = 0; i < 16; i++) sqlite3_finalize(NotificationLists[i]);
	memset(FormSql, 0, sizeof(FormSql));
	memset(SubmissionLists, 0, sizeof(SubmissionLists));
	memset(NotificationLists, 0, sizeof(NotificationLists));
	Form_ClearSchemas();
	FormDb = NULL;
}

sqlite3_stmt* Form_ListQuery(bool notifications, const FormFilter* filter, int limit)
{
	unsigned mask = 0;
	if (filter) {
		if (filter->formId > 0) mask |= 1;
		if (filter->contentId > 0) mask |= 2;
		if (filter->status != INT64_MIN) mask |= 4;
		if (notifications && filter->event[0]) mask |= 8;
	}
	sqlite3_stmt* stmt = notifications ? NotificationLists[mask] : SubmissionLists[mask];
	if ((!(mask & 1) || Pack_BindInt(stmt, 1, filter->formId)) &&
		(!(mask & 2) || Pack_BindInt(stmt, 2, filter->contentId)) &&
		(!(mask & 4) || Pack_BindInt(stmt, 3, filter->status)) &&
		(!(mask & 8) || Pack_BindText(stmt, 4, filter->event)) && Pack_BindInt(stmt, 5, limit)) return stmt;
	Pack_Reset(stmt);
	return NULL;
}

bool Form_IsBlank(const char* text)
{
	return !text || !text[strspn(text, " \t\r\n")];
}

bool Form_ReadTimeStats(sqlite3_stmt* stmt, xvalue* rows, const char* const* names, size_t count, unsigned textColumns)
{
	int rc;
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		bool ok = row && Pack_ReadColumns(row, stmt, names, count, textColumns) &&
			Pack_SetTime(row, "lastCreateTimeText", sqlite3_column_int64(stmt, (int)count - 1)) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
		if (!ok) return false;
	}
	return rc == SQLITE_DONE;
}

xvalue* Form_ReadBody(XS_RequestObject req, XS_ResponseObject resp)
{
	return Pack_Body(req, resp, FormOptions.requestBytes, "form request body is too large");
}

bool Form_Audit(const char* target, int64 id, const char* action, const char* summary,
	const char* detail, XS_RequestObject req, xvalue* session)
{
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
	return AuditLog_Record(target, id, action, summary, detail, req, session);
#else
	(void)target; (void)id; (void)action; (void)summary; (void)detail; (void)req; (void)session;
	return true;
#endif
}
