#ifndef XADMIN_CONTENT_JOB_QUEUE_H
#define XADMIN_CONTENT_JOB_QUEUE_H

typedef struct ContentJobHandler {
	const char* type;
	ContentJobProc run;
	ContentJobAuthorize authorize;
} ContentJobHandler;

enum ContentJobSql {JOB_FIND, JOB_INSERT_TASK, JOB_INSERT, JOB_NEXT, JOB_CLAIM, JOB_RESULT, JOB_RELEASE, JOB_OWNER, JOB_RESET, JOB_SQL_COUNT};

static struct {
	ContentJobHandler handlers[32];
	size_t count, next;
	sqlite3_stmt* sql[JOB_SQL_COUNT];
} ContentJobs;

static bool Content_StartJobs(sqlite3* db)
{
	static const char* const sql[] = {
		"SELECT id FROM content_job_queue WHERE type=?1 AND dedupe=?2 AND active=1",
		"INSERT INTO content_background_task(task_type,target_type,target_id,payload_json,create_time,update_time) VALUES(?1,?2,?3,?4,?5,?5)",
		"INSERT INTO content_job_queue(id,type,dedupe) VALUES(?1,?2,?3)",
		"SELECT q.id,t.target_id,t.payload_json,q.attempts FROM content_job_queue q JOIN content_background_task t ON t.id=q.id "
		"WHERE q.type=?1 AND q.active=1 AND q.due<=?2 AND q.lease<=?2 AND t.status IN(0,1) ORDER BY q.due,q.id LIMIT 1",
		"UPDATE content_job_queue SET lease=?2,attempts=min(attempts+1,3) WHERE id=?1 AND active=1 AND lease<=?3 AND due<=?3 AND attempts=?4 "
		"AND EXISTS(SELECT 1 FROM content_background_task WHERE id=?1 AND status IN(0,1))",
		"UPDATE content_background_task SET status=?2,progress=?3,error_message=?4,update_time=?5,"
		"finish_time=CASE WHEN ?2 IN(2,-1) THEN ?5 ELSE 0 END WHERE id=?1 AND status=1",
		"UPDATE content_job_queue SET active=?2,due=?3,lease=0 WHERE id=?1 AND lease=?4",
		"SELECT type FROM content_job_queue WHERE id=?1",
		"UPDATE content_job_queue SET active=?2,due=0,lease=0,attempts=CASE WHEN ?2=1 THEN 0 ELSE attempts END "
		"WHERE id=?1 AND lease<=?3 AND EXISTS(SELECT 1 FROM content_background_task WHERE id=?1 AND "
		"((?2=0 AND status IN(0,1)) OR (?2=1 AND status IN(-2,-1,2))))",
	};
	/* Run inside startup's write transaction, before enabling the worker.
	 * Old compatibility code changed task status without updating the queue.
	 * Release stale dedupe keys, but never silently re-arm inactive work.
	 * Operators can explicitly retry it through the owning native capability. */
	if (sqlite3_get_autocommit(db) || !Core_Exec(db, "CREATE TABLE IF NOT EXISTS content_job_queue("
		"id INTEGER PRIMARY KEY,type TEXT NOT NULL,dedupe TEXT NOT NULL,active INTEGER NOT NULL DEFAULT 1,"
		"due INTEGER NOT NULL DEFAULT 0,lease INTEGER NOT NULL DEFAULT 0,attempts INTEGER NOT NULL DEFAULT 0);"
		"CREATE UNIQUE INDEX IF NOT EXISTS idx_content_job_dedupe ON content_job_queue(type,dedupe) WHERE active=1;"
		"CREATE INDEX IF NOT EXISTS idx_content_job_due ON content_job_queue(type,due,id) WHERE active=1;"
		"DROP TRIGGER IF EXISTS content_job_claimed;"
		"DROP TRIGGER IF EXISTS content_job_claimed_v2;"
		"CREATE TRIGGER IF NOT EXISTS content_job_claimed_v3 AFTER UPDATE OF lease,attempts ON content_job_queue "
		"WHEN new.lease>0 OR new.attempts<>old.attempts BEGIN "
		"UPDATE content_background_task SET status=CASE WHEN new.lease>0 THEN 1 ELSE status END,"
		"progress=CASE WHEN new.lease>0 THEN 0 ELSE progress END,attempt_count=new.attempts WHERE id=new.id;"
		"SELECT RAISE(ABORT,'could not synchronize task claim') WHERE changes()<>1; END;"
		"UPDATE content_job_queue SET active=0,due=0,lease=0 WHERE active=1 AND NOT EXISTS("
			"SELECT 1 FROM content_background_task t WHERE t.id=content_job_queue.id AND t.status IN(0,1));")) return false;
	sqlite3_stmt* stranded = NULL;
	bool ok = Core_Prepare(db, &stranded, "UPDATE content_background_task INDEXED BY idx_content_background_task_status SET status=-2,"
		"error_message='queue inactive after upgrade; retry from the native capability',update_time=?1,finish_time=?1 "
		"WHERE status IN(0,1) AND EXISTS(SELECT 1 FROM content_job_queue q "
		"WHERE q.id=content_background_task.id AND q.active=0)") &&
		sqlite3_bind_int64(stranded, 1, xrtNow()) == SQLITE_OK && sqlite3_step(stranded) == SQLITE_DONE;
	sqlite3_finalize(stranded);
	if (!ok) return false;
	for (size_t i = 0; i < JOB_SQL_COUNT; i++) if (!Core_Prepare(db, &ContentJobs.sql[i], sql[i])) return false;
	return true;
}

static void Content_StopJobs(void)
{
	for (size_t i = 0; i < JOB_SQL_COUNT; i++) sqlite3_finalize(ContentJobs.sql[i]);
	memset(&ContentJobs, 0, sizeof(ContentJobs));
}

static const ContentJobHandler* Content_FindJob(const char* type)
{
	if (type) for (size_t i = 0; i < ContentJobs.count; i++)
		if (!strcmp(ContentJobs.handlers[i].type, type)) return &ContentJobs.handlers[i];
	return NULL;
}

bool Content_RegisterJob(const char* type, ContentJobProc run, ContentJobAuthorize authorize)
{
	if (!ContentJobs.sql[JOB_FIND] || !type || !*type || !run || !authorize || Content_FindJob(type) ||
		ContentJobs.count == sizeof(ContentJobs.handlers) / sizeof(*ContentJobs.handlers)) return false;
	ContentJobs.handlers[ContentJobs.count++] = (ContentJobHandler){type, run, authorize};
	return true;
}

static bool Content_JobDone(sqlite3_stmt* stmt, bool bound)
{
	bool ok = bound && sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(G_Content.db) == 1;
	Core_Reset(stmt);
	return ok;
}

static bool Content_JobText(sqlite3_stmt* stmt, int index, const char* value)
{
	return sqlite3_bind_text(stmt, index, value, -1, SQLITE_STATIC) == SQLITE_OK;
}

int64 Content_EnqueueJob(const char* type, const char* target, int64 targetId, const char* dedupe, const char* payload)
{
	if (sqlite3_get_autocommit(G_Content.db) || !Content_FindJob(type) || !target || !*target || !dedupe || !*dedupe) return 0;
	sqlite3_stmt* stmt = ContentJobs.sql[JOB_FIND];
	int rc = Content_JobText(stmt, 1, type) && Content_JobText(stmt, 2, dedupe) ? sqlite3_step(stmt) : SQLITE_ERROR;
	int64 id = rc == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : 0;
	Core_Reset(stmt);
	if (rc != SQLITE_DONE) return id;
	stmt = ContentJobs.sql[JOB_INSERT_TASK];
	if (!Content_JobDone(stmt, Content_JobText(stmt, 1, type) && Content_JobText(stmt, 2, target) &&
		sqlite3_bind_int64(stmt, 3, targetId) == SQLITE_OK && Content_JobText(stmt, 4, payload ? payload : "{}") &&
		sqlite3_bind_int64(stmt, 5, xrtNow()) == SQLITE_OK)) return 0;
	id = sqlite3_last_insert_rowid(G_Content.db);
	stmt = ContentJobs.sql[JOB_INSERT];
	return Content_JobDone(stmt, sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK &&
		Content_JobText(stmt, 2, type) && Content_JobText(stmt, 3, dedupe)) ? id : 0;
}

static bool Content_ResetQueuedJob(int64 id, xvalue* session, bool retry)
{
	sqlite3_stmt* stmt = ContentJobs.sql[JOB_OWNER];
	int rc = sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK ? sqlite3_step(stmt) : SQLITE_ERROR;
	const ContentJobHandler* handler = rc == SQLITE_ROW ? Content_FindJob((const char*)sqlite3_column_text(stmt, 0)) : NULL;
	Core_Reset(stmt);
	if (rc != SQLITE_ROW) return rc == SQLITE_DONE;
	if (!handler || !handler->authorize(session)) return false;
	stmt = ContentJobs.sql[JOB_RESET];
	return Content_JobDone(stmt, sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK && sqlite3_bind_int(stmt, 2, retry) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 3, XAdmin_UnixNowUs()) == SQLITE_OK);
}

static void Content_FinishJob(int64 id, int64 lease, unsigned attempts, const char* error)
{
	bool repeat = error && attempts < 3;
	if (!Core_Exec(G_Content.db, "BEGIN IMMEDIATE")) return;
	sqlite3_stmt* result = ContentJobs.sql[JOB_RESULT];
	bool ok = Content_JobDone(result, sqlite3_bind_int64(result, 1, id) == SQLITE_OK &&
		sqlite3_bind_int(result, 2, repeat ? 0 : error ? -1 : 2) == SQLITE_OK &&
		sqlite3_bind_int(result, 3, error ? 0 : 100) == SQLITE_OK && Content_JobText(result, 4, error ? error : "") &&
		sqlite3_bind_int64(result, 5, xrtNow()) == SQLITE_OK);
	sqlite3_stmt* release = ContentJobs.sql[JOB_RELEASE];
	ok = ok && Content_JobDone(release, sqlite3_bind_int64(release, 1, id) == SQLITE_OK &&
		sqlite3_bind_int(release, 2, repeat) == SQLITE_OK &&
		sqlite3_bind_int64(release, 3, repeat ? XAdmin_UnixNowUs() + attempts * 1000000LL : 0) == SQLITE_OK &&
		sqlite3_bind_int64(release, 4, lease) == SQLITE_OK);
	if (!ok || !Core_Exec(G_Content.db, "COMMIT")) Core_Exec(G_Content.db, "ROLLBACK");
}

static bool Content_RunJob(const ContentJobHandler* handler, int64 now)
{
	sqlite3_stmt* stmt = ContentJobs.sql[JOB_NEXT];
	bool row = Content_JobText(stmt, 1, handler->type) && sqlite3_bind_int64(stmt, 2, now) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW;
	int64 id = row ? sqlite3_column_int64(stmt, 0) : 0;
	int64 target = row ? sqlite3_column_int64(stmt, 1) : 0;
	char* payload = row ? xrtStrDup((const char*)sqlite3_column_text(stmt, 2)) : NULL;
	unsigned attempts = row ? (unsigned)sqlite3_column_int(stmt, 3) : 0;
	Core_Reset(stmt);
	if (!payload) return false;
	int64 lease = now + 60000000;
	stmt = ContentJobs.sql[JOB_CLAIM];
	bool claimed = Content_JobDone(stmt, sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 2, lease) == SQLITE_OK && sqlite3_bind_int64(stmt, 3, now) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 4, (int)attempts) == SQLITE_OK);
	if (claimed) {
		const char* error = attempts >= 3 ? "task lease expired after final attempt" : handler->run(target, payload);
		Content_FinishJob(id, lease, attempts + 1, error);
	}
	xrtFree(payload);
	return claimed;
}

static void Content_PollJobs(int64 now)
{
	for (size_t i = 0; i < ContentJobs.count; i++) {
		size_t next = ContentJobs.next++ % ContentJobs.count;
		if (Content_RunJob(&ContentJobs.handlers[next], now)) return;
	}
}

static bool Content_EnableJobs(XAdminPluginHandle handle)
{
	return !ContentJobs.count || XAdmin_RegisterIsolatedPeriodicTask(handle, 1, Content_PollJobs) == 0;
}

#endif
