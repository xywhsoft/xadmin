#ifndef XADMIN_CONTENT_COMPLETED_TASKS_H
#define XADMIN_CONTENT_COMPLETED_TASKS_H

typedef struct ContentCompletedTasks {
	sqlite3_stmt* insert;
	sqlite3_stmt* filtered;
	sqlite3_stmt* summary;
	sqlite3_stmt* detail;
} ContentCompletedTasks;

static ContentCompletedTasks G_CompletedTasks;

#define CONTENT_TASK_BASE "SELECT id,task_type,target_type,target_id,status,progress,"
#define CONTENT_TASK_ROW CONTENT_TASK_BASE "payload_json,result_json,error_message,retry_count,create_time,update_time,finish_time,attempt_count"
#define CONTENT_TASK_FILTER " FROM content_background_task WHERE (?1='' OR task_type=?1) " \
	"AND (?2='' OR target_type=?2) AND (?3=999 OR status=?3) ORDER BY update_time DESC,id DESC LIMIT ?4"

static bool Content_StartCompletedTasks(sqlite3* db)
{
	if (!Core_Exec(db, "CREATE TABLE IF NOT EXISTS content_background_task("
		"id INTEGER PRIMARY KEY AUTOINCREMENT,task_type TEXT NOT NULL DEFAULT '',target_type TEXT NOT NULL DEFAULT '',"
		"target_id INTEGER NOT NULL DEFAULT 0,status INTEGER NOT NULL DEFAULT 0,progress INTEGER NOT NULL DEFAULT 0,"
		"payload_json TEXT NOT NULL DEFAULT '{}',result_json TEXT NOT NULL DEFAULT '{}',error_message TEXT NOT NULL DEFAULT '',"
		"retry_count INTEGER NOT NULL DEFAULT 0,create_time INTEGER NOT NULL DEFAULT 0,update_time INTEGER NOT NULL DEFAULT 0,"
		"finish_time INTEGER NOT NULL DEFAULT 0,attempt_count INTEGER NOT NULL DEFAULT 0);"
		"CREATE INDEX IF NOT EXISTS idx_content_background_task_status ON content_background_task(task_type,status,update_time DESC);"
		"CREATE INDEX IF NOT EXISTS idx_content_background_task_target ON content_background_task(target_type,target_id,update_time DESC);"
		"CREATE INDEX IF NOT EXISTS idx_content_background_task_feed ON content_background_task("
		"update_time DESC,id DESC,status,task_type,target_type);"
		"DROP INDEX IF EXISTS idx_content_background_task_recent;")) return false;
	if (sqlite3_table_column_metadata(db, NULL, "content_background_task", "attempt_count", NULL, NULL, NULL, NULL, NULL) != SQLITE_OK) {
		if (!Core_Exec(db, "ALTER TABLE content_background_task ADD COLUMN attempt_count INTEGER NOT NULL DEFAULT 0"))
			return false;
		if (sqlite3_table_column_metadata(db, NULL, "content_job_queue", "attempts", NULL, NULL, NULL, NULL, NULL) == SQLITE_OK &&
			!Core_Exec(db, "UPDATE content_background_task SET attempt_count=coalesce((SELECT attempts "
				"FROM content_job_queue q WHERE q.id=content_background_task.id),0)")) return false;
	}
	return Core_Prepare(db, &G_CompletedTasks.insert, "INSERT INTO content_background_task("
			"task_type,target_type,target_id,status,progress,payload_json,result_json,create_time,update_time,finish_time,error_message) "
			"VALUES(?1,?2,?3,?7,?8,?4,?5,?6,?6,?6,?9)") &&
		Core_Prepare(db, &G_CompletedTasks.filtered, CONTENT_TASK_ROW CONTENT_TASK_FILTER) &&
		Core_Prepare(db, &G_CompletedTasks.summary, CONTENT_TASK_BASE "finish_time" CONTENT_TASK_FILTER) &&
		Core_Prepare(db, &G_CompletedTasks.detail, CONTENT_TASK_ROW " FROM content_background_task WHERE id=?1");
}

#undef CONTENT_TASK_BASE
#undef CONTENT_TASK_ROW
#undef CONTENT_TASK_FILTER

static void Content_StopCompletedTasks(void)
{
	sqlite3_finalize(G_CompletedTasks.insert);
	sqlite3_finalize(G_CompletedTasks.filtered);
	sqlite3_finalize(G_CompletedTasks.summary);
	sqlite3_finalize(G_CompletedTasks.detail);
	memset(&G_CompletedTasks, 0, sizeof(G_CompletedTasks));
}

int64 Content_RecordCompletedTask(const char* type, const char* target, int64 targetId,
	const char* payload, const char* result)
{
	return Content_RecordTaskResult(type, target, targetId, payload, result, NULL);
}

int64 Content_RecordTaskResult(const char* type, const char* target, int64 targetId,
	const char* payload, const char* result, const char* error)
{
	sqlite3_stmt* stmt = G_CompletedTasks.insert;
	if (!stmt || !type || !*type || !target || !*target) return 0;
	bool ok = sqlite3_bind_text(stmt, 1, type, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 2, target, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 3, targetId) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 4, payload ? payload : "{}", -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 5, result ? result : "{}", -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 6, xrtNow()) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 7, error ? -1 : 2) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 8, error ? 0 : 100) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 9, error ? error : "", -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(G_Content.db) == 1;
	int64 id = ok ? sqlite3_last_insert_rowid(G_Content.db) : 0;
	Core_Reset(stmt);
	return id;
}

static bool Content_AppendTask(xvalue* rows, sqlite3_stmt* stmt)
{
	xvalue* row = ValueObject();
	bool ok = row && Core_ReadInteger(row, "id", stmt, 0) && Core_ReadText(row, "taskType", stmt, 1) &&
		Core_ReadText(row, "targetType", stmt, 2) && Core_ReadInteger(row, "targetId", stmt, 3) &&
		Core_ReadInteger(row, "status", stmt, 4) && Core_ReadInteger(row, "progress", stmt, 5);
	if (stmt == G_CompletedTasks.summary) {
		ok = ok && Core_SetDate(row, "finishTimeText", sqlite3_column_int64(stmt, 6));
	} else {
		xtime updated = sqlite3_column_int64(stmt, 11), finished = sqlite3_column_int64(stmt, 12);
		ok = ok && Core_ReadText(row, "payload", stmt, 6) && Core_ReadText(row, "result", stmt, 7) &&
			Core_ReadText(row, "error", stmt, 8) && Core_ReadInteger(row, "retryCount", stmt, 9) &&
			Core_ReadInteger(row, "attemptCount", stmt, 13) &&
			Core_SetRecordDates(row, sqlite3_column_int64(stmt, 10), updated) &&
			(finished == updated ? ValueSetRef(row, "finishTimeText", ValueGet(row, "updateTimeText")) :
				Core_SetDate(row, "finishTimeText", finished));
	}
	if (!ok) xrtValueRelease(row);
	return ok && ValueArrayOwn(rows, row);
}

static void Content_TaskRead(XS_RequestObject req, XS_ResponseObject resp, bool detail)
{
	if (xsReqMethodID(req) != XHTTP_METHOD_GET && xsReqMethodID(req) != XHTTP_METHOD_HEAD) {
		Core_Reply(resp, 405, Core_Result("method not allowed"));
		return;
	}
	sqlite3_stmt* stmt = G_CompletedTasks.detail;
	int64 limit = 500;
	bool bound;
	if (detail) {
		int64 id = Core_QueryInteger(req, "id", 0);
		if (id <= 0) { Core_Reply(resp, 200, Core_Result("id is required")); return; }
		bound = sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK;
	} else {
		limit = Core_QueryInteger(req, "limit", 500);
		if (limit <= 0 || limit > 500) limit = 500;
		int64 status = Core_QueryInteger(req, "status", 999);
		stmt = Core_QueryInteger(req, "summary", 0) == 1 ? G_CompletedTasks.summary : G_CompletedTasks.filtered;
		bound = Core_BindFilter(stmt, 1, req, "taskType", false) && Core_BindFilter(stmt, 2, req, "targetType", false) &&
			sqlite3_bind_int64(stmt, 3, status) == SQLITE_OK && sqlite3_bind_int64(stmt, 4, limit) == SQLITE_OK;
	}
	xvalue* rows = ValueArray();
	bool ok = bound && rows;
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) ok = Content_AppendTask(rows, stmt);
	Core_Reset(stmt);
	xvalue* reply = Core_Result(ok && rc == SQLITE_DONE ? NULL : "could not read tasks");
	if (reply && ok && rc == SQLITE_DONE) {
		ValueSetRef(reply, detail ? "rows" : "data", rows);
		if (!detail) ValueSetInt(reply, "limit", limit);
	}
	xrtValueRelease(rows);
	Core_Reply(resp, 200, reply);
}

static void Content_TaskList(XS_ServerObject server, XS_HostObject host, XS_RequestObject req,
	XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Content_TaskRead(req, resp, false);
}

static void Content_TaskDetail(XS_ServerObject server, XS_HostObject host, XS_RequestObject req,
	XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Content_TaskRead(req, resp, true);
}

#endif
