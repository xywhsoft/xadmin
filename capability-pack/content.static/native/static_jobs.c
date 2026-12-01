#include "static_internal.h"

#define STATIC_TASK_FIELDS "id,rule_id,target_type,target_id,status,message,create_time,finish_time"
#define STATIC_ARTIFACT_FIELDS "id,rule_id,target_type,target_id,path,hash,create_time,update_time"

enum StaticJobQuery {JOB_LIST, JOB_DETAIL, JOB_FAILED, ARTIFACT_LIST, ARTIFACT_PREVIEW, ARTIFACT_CLEAN,
	RULE_TOTAL, JOB_TOTAL, ARTIFACT_TOTAL, RULE_STATUS, JOB_STATUS, STATIC_JOB_QUERY_COUNT};
static sqlite3_stmt* JobSQL[STATIC_JOB_QUERY_COUNT];

bool StaticJobs_Start(sqlite3* db)
{
	static const char* const sql[] = {
		[JOB_LIST] = "SELECT " STATIC_TASK_FIELDS " FROM static_task WHERE (?2=999 OR status=?2) "
			"AND (?3<=0 OR rule_id=?3) AND (?4<=0 OR (target_type='content' AND target_id=?4)) "
			"ORDER BY create_time DESC,id DESC LIMIT ?1",
		[JOB_DETAIL] = "SELECT " STATIC_TASK_FIELDS " FROM static_task WHERE id=?1",
		[JOB_FAILED] = "SELECT id,rule_id,target_id FROM static_task WHERE status=-1 AND target_type IN('content','') "
			"ORDER BY create_time,id LIMIT ?1",
		[ARTIFACT_LIST] = "SELECT " STATIC_ARTIFACT_FIELDS " FROM static_artifact "
			"WHERE (?2<=0 OR (target_type='content' AND target_id=?2)) AND (?3='' OR instr(lower(path),lower(?3))>0) "
			"ORDER BY update_time DESC,id DESC LIMIT ?1",
		[ARTIFACT_PREVIEW] = "SELECT " STATIC_ARTIFACT_FIELDS " FROM static_artifact "
			"WHERE target_type='content' AND target_id=?1 AND EXISTS(SELECT 1 FROM static_artifact_file f "
			"WHERE f.artifact_id=static_artifact.id AND f.valid=1 AND f.restricted=0) ORDER BY update_time DESC,id DESC LIMIT 1",
		[ARTIFACT_CLEAN] = "DELETE FROM static_artifact WHERE id IN (SELECT id FROM static_artifact "
			"WHERE (?2<=0 OR target_id=?2) AND (?3<=0 OR rule_id=?3) ORDER BY id LIMIT ?1) "
			"RETURNING id,rule_id,target_type,target_id,path",
		[RULE_TOTAL] = "SELECT count(*),coalesce(sum(status=1),0),coalesce(sum(status<>1),0),coalesce(max(update_time),0) FROM static_rule",
		[JOB_TOTAL] = "SELECT count(*),coalesce(sum(status=1),0),coalesce(sum(status=-1),0),coalesce(sum(status=0),0),"
			"coalesce(max(create_time),0),coalesce(max(finish_time),0) FROM static_task",
		[ARTIFACT_TOTAL] = "SELECT count(*),count(DISTINCT target_type||':'||target_id),coalesce(max(update_time),0) FROM static_artifact",
		[RULE_STATUS] = "SELECT status,count(*),max(update_time) FROM static_rule GROUP BY status ORDER BY status DESC",
		[JOB_STATUS] = "SELECT status,count(*),max(create_time) FROM static_task GROUP BY status ORDER BY status DESC"
	};
	for (size_t i = 0; i < STATIC_JOB_QUERY_COUNT; i++)
		if (!(JobSQL[i] = XP_SQL(db, sql[i]))) return false;
	return true;
}

void StaticJobs_Stop(void)
{
	for (size_t i = 0; i < STATIC_JOB_QUERY_COUNT; i++) sqlite3_finalize(JobSQL[i]);
	memset(JobSQL, 0, sizeof(JobSQL));
}

static bool StaticJobs_Row(xvalue* row, sqlite3_stmt* stmt, bool artifact, bool times)
{
	static const char* const taskCols[] = {"id", "ruleId", "targetType", "targetId", "status", "message", "createTime", "finishTime"};
	static const char* const artifactCols[] = {"id", "ruleId", "targetType", "targetId", "path", "hash", "createTime", "updateTime"};
	return row && Pack_ReadColumns(row, stmt, artifact ? artifactCols : taskCols, 8, artifact ? 52 : 36) &&
		(!times || (Pack_SetTime(row, "createTimeText", sqlite3_column_int64(stmt, 6)) &&
		Pack_SetTime(row, artifact ? "updateTimeText" : "finishTimeText", sqlite3_column_int64(stmt, 7))));
}

static void StaticJobs_ListResponse(XS_RequestObject req, XS_ResponseObject resp, bool artifact)
{
	int maximum = StaticPack.options.listRows, limit = Pack_Limit(Pack_Query(req, "limit", 0), maximum, maximum);
	int64 target = Pack_Query(req, "targetId", 0), rule = Pack_Query(req, "ruleId", 0), status = Pack_Query(req, "status", 999);
	if (status < -1 || status > 1) status = 999;
	char path[256] = {0};
	if (artifact) xsReqQueryValue(req, "path", path, sizeof(path));
	sqlite3_stmt* stmt = JobSQL[artifact ? ARTIFACT_LIST : JOB_LIST];
	xvalue* reply = ValueObject(), *rows = ValueArray();
	bool ok = reply && rows && Pack_BindInt(stmt, 1, limit) &&
		(artifact ? Pack_BindInt(stmt, 2, target) && Pack_BindText(stmt, 3, path) :
		Pack_BindInt(stmt, 2, status) && Pack_BindInt(stmt, 3, rule) && Pack_BindInt(stmt, 4, target));
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = StaticJobs_Row(row, stmt, artifact, true) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	Pack_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetRef(reply, "data", rows) && ValueSetInt(reply, "limit", limit) &&
		ValueSetInt(reply, "maxListRows", maximum) && ValueSetInt(reply, "targetIdFilter", target) &&
		(artifact ? ValueSetText(reply, "pathFilter", path) :
		ValueSetInt(reply, "ruleIdFilter", rule) && ValueSetInt(reply, "statusFilter", status));
	xrtValueRelease(rows);
	Pack_Reply(resp, 200, reply, ok, ok ? "ok" : "could not list static records");
}

void StaticJobs_List(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (Pack_Method(req, resp, XHTTP_METHOD_GET) && StaticPack_Authorized(resp, session, "static.view"))
		StaticJobs_ListResponse(req, resp, false);
}

void StaticJobs_Artifacts(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (Pack_Method(req, resp, XHTTP_METHOD_GET) && StaticPack_Authorized(resp, session, "static.view"))
		StaticJobs_ListResponse(req, resp, true);
}

void StaticPack_PublicPreview(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 id = Pack_Query(req, "targetId", 0);
	xvalue* reply = ValueObject();
	bool ok = reply != NULL;
	if (ok && Content_CanReadPublic(id, NULL, NULL)) {
		sqlite3_stmt* stmt = JobSQL[ARTIFACT_PREVIEW];
		int rc = Pack_BindInt(stmt, 1, id) ? sqlite3_step(stmt) : SQLITE_ERROR;
		if (rc == SQLITE_ROW) {
			xvalue* data = ValueObject();
			ok = StaticJobs_Row(data, stmt, true, false) && ValueSetRef(reply, "data", data);
			xrtValueRelease(data);
		} else ok = rc == SQLITE_DONE;
		Pack_Reset(stmt);
	}
	Pack_Reply(resp, ok ? 200 : 500, reply, ok, ok ? "ok" : "could not read static artifact");
}

void StaticJobs_Detail(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET) || !StaticPack_Authorized(resp, session, "static.view")) return;
	int64 id = Pack_Query(req, "id", 0);
	sqlite3_stmt* stmt = JobSQL[JOB_DETAIL];
	xvalue* data = ValueObject(), *reply = ValueObject();
	bool ok = reply && id > 0 && Pack_BindInt(stmt, 1, id) && sqlite3_step(stmt) == SQLITE_ROW &&
		StaticJobs_Row(data, stmt, false, true) && ValueSetRef(reply, "data", data);
	Pack_Reset(stmt);
	xrtValueRelease(data);
	Pack_Reply(resp, 200, reply, ok, ok ? "ok" : id > 0 ? "static task not found" : "invalid task id");
}

typedef struct StaticRetry {
	int64 source, rule, target;
} StaticRetry;

static bool StaticJobs_RunRetry(const StaticRetry* retry, XS_RequestObject req, xvalue* session, xvalue* row, bool* generated)
{
	StaticPublication task = {.ruleId = retry->rule, .targetId = retry->target, .auditAction = "static.task.retry",
		.request = req, .session = session, .allowRestricted = true};
	StaticPublicationResult result;
	*generated = StaticPublisher_Generate(&StaticPack, &task, &result);
	bool ok = ValueSetInt(row, "sourceTaskId", retry->source) && ValueSetInt(row, "taskId", result.taskId) &&
		ValueSetInt(row, "targetId", retry->target) && ValueSetBool(row, "result", *generated) &&
		ValueSetText(row, "path", result.path ? result.path : "");
	xrtFree(result.path);
	return ok;
}

static xvalue* StaticJobs_Input(XS_RequestObject req, XS_ResponseObject resp, xvalue* session, const char* grant)
{
	if (!StaticPack_Authorized(resp, session, grant)) return NULL;
	return Pack_Body(req, resp, StaticPack.options.requestBytes, "static request body is too large");
}

void StaticJobs_Retry(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = StaticJobs_Input(req, resp, session, "static.generate");
	if (!input) return;
	StaticRetry retry = {.source = ValueInt(input, "id")};
	xrtValueRelease(input);
	sqlite3_stmt* stmt = JobSQL[JOB_DETAIL];
	bool found = retry.source > 0 && Pack_BindInt(stmt, 1, retry.source) && sqlite3_step(stmt) == SQLITE_ROW;
	if (found) {
		const char* type = (const char*)sqlite3_column_text(stmt, 2);
		retry.rule = sqlite3_column_int64(stmt, 1);
		retry.target = sqlite3_column_int64(stmt, 3);
		found = type && (!*type || !strcmp(type, "content")) && retry.target > 0;
	}
	Pack_Reset(stmt);
	xvalue* reply = ValueObject();
	bool generated = false;
	bool ok = found && reply && StaticJobs_RunRetry(&retry, req, session, reply, &generated) && generated;
	Pack_Reply(resp, 200, reply, ok, ok ? "retried" : found ? "static task retry failed" : "static task not found");
}

void StaticJobs_RetryFailed(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = StaticJobs_Input(req, resp, session, "static.generate");
	if (!input) return;
	int maximum = StaticPack.options.retryRows, limit = Pack_Limit(ValueInt(input, "limit"), maximum, maximum);
	xrtValueRelease(input);
	StaticRetry retries[100];
	int count = 0, rc = SQLITE_ERROR;
	sqlite3_stmt* stmt = JobSQL[JOB_FAILED];
	if (Pack_BindInt(stmt, 1, limit)) while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
		retries[count++] = (StaticRetry){sqlite3_column_int64(stmt, 0), sqlite3_column_int64(stmt, 1), sqlite3_column_int64(stmt, 2)};
	Pack_Reset(stmt);
	xvalue* reply = ValueObject(), *rows = ValueArray();
	bool ok = reply && rows && rc == SQLITE_DONE;
	int succeeded = 0;
	for (int i = 0; ok && i < count; i++) {
		xvalue* row = ValueObject();
		bool generated = false;
		ok = row && StaticJobs_RunRetry(&retries[i], req, session, row, &generated) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
		if (generated) succeeded++;
	}
	if (ok && Pack_Exec(StaticPack.db, "BEGIN IMMEDIATE")) {
		int failed = count - succeeded;
		char payload[48], result[88];
		snprintf(payload, sizeof(payload), "{\"limit\":%d,\"sync\":true}", limit);
		snprintf(result, sizeof(result), "{\"retried\":%d,\"succeeded\":%d,\"failed\":%d}", count, succeeded, failed);
		int64 job = Content_RecordTaskResult("content.static.retryFailed", "static_task", 0, payload, result,
			failed ? "some static retries failed" : NULL);
		ok = job > 0 && StaticPack_Audit("static_task", 0, "static.task.retryFailed", "retry failed static tasks", req, session) &&
			ValueSetInt(reply, "limit", limit) && ValueSetInt(reply, "maxTaskRetryRows", maximum) && ValueSetInt(reply, "retried", count) &&
			ValueSetInt(reply, "succeeded", succeeded) && ValueSetInt(reply, "failed", failed) &&
			ValueSetInt(reply, "backgroundTaskId", job) && ValueSetBool(reply, "queued", true) && ValueSetRef(reply, "data", rows);
		ok = Pack_Commit(StaticPack.db, ok);
	} else ok = false;
	xrtValueRelease(rows);
	Pack_Reply(resp, 200, reply, ok, ok ? "retried" : "could not record static retry batch");
}

void StaticJobs_Clean(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = StaticJobs_Input(req, resp, session, "static.manage");
	if (!input) return;
	int maximum = StaticPack.options.cleanRows, limit = Pack_Limit(ValueInt(input, "limit"), maximum, maximum);
	int64 target = ValueInt(input, "targetId"), rule = ValueInt(input, "ruleId");
	xrtValueRelease(input);
	xvalue* reply = ValueObject(), *rows = ValueArray();
	bool ok = reply && rows && Pack_Exec(StaticPack.db, "BEGIN IMMEDIATE");
	if (ok) {
		static const char* const cols[] = {"artifactId", "ruleId", "targetType", "targetId", "path"};
		sqlite3_stmt* stmt = JobSQL[ARTIFACT_CLEAN];
		ok = Pack_BindInt(stmt, 1, limit) && Pack_BindInt(stmt, 2, target) && Pack_BindInt(stmt, 3, rule);
		int rc = SQLITE_ERROR;
		while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
			xvalue* row = ValueObject();
			ok = row && Pack_ReadColumns(row, stmt, cols, 5, 20) &&
				ValueSetBool(row, "fileDeleteAttempted", true) && ValueArrayRef(rows, row);
			xrtValueRelease(row);
		}
		Pack_Reset(stmt);
		int cleaned = (int)ValueCount(rows);
		char payload[112], result[80];
		snprintf(payload, sizeof(payload), "{\"targetId\":%lld,\"ruleId\":%lld,\"limit\":%d}", (long long)target, (long long)rule, limit);
		snprintf(result, sizeof(result), "{\"cleaned\":%d,\"maxCleanRows\":%d}", cleaned, maximum);
		int64 id = ok && rc == SQLITE_DONE ? Content_RecordCompletedTask("content.static.clean", "static_artifact",
			target > 0 ? target : rule, payload, result) : 0;
		ok = id > 0 && StaticPack_Audit("static_artifact", target, "static.clean", "clean static artifacts", req, session) &&
			ValueSetInt(reply, "cleaned", cleaned) && ValueSetInt(reply, "limit", limit) && ValueSetInt(reply, "maxCleanRows", maximum) &&
			ValueSetInt(reply, "backgroundTaskId", id) && ValueSetBool(reply, "queued", true) &&
			ValueSetInt(reply, "targetId", target) && ValueSetInt(reply, "ruleId", rule) && ValueSetRef(reply, "rows", rows);
		ok = Pack_Commit(StaticPack.db, ok);
		if (ok) {
			int removed = 0;
			bool pruned = StaticArtifacts_Prune(&StaticPack.artifacts, maximum, &removed);
			ValueSetInt(reply, "filesRemoved", removed);
			ValueSetBool(reply, "cleanupPending", !pruned);
		}
	}
	xrtValueRelease(rows);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? "cleaned" : "static cleanup rolled back");
}

static bool StaticJobs_Totals(xvalue* data, enum StaticJobQuery query, const char* const* columns, int count)
{
	sqlite3_stmt* stmt = JobSQL[query];
	bool ok = sqlite3_step(stmt) == SQLITE_ROW && Pack_ReadColumns(data, stmt, columns, count, 0);
	for (int i = query == JOB_TOTAL ? 4 : count - 1; ok && i < count; i++) {
		char key[48];
		snprintf(key, sizeof(key), "%sText", columns[i]);
		ok = Pack_SetTime(data, key, sqlite3_column_int64(stmt, i));
	}
	Pack_Reset(stmt);
	return ok;
}

static bool StaticJobs_ByStatus(xvalue* data, enum StaticJobQuery query, const char* name)
{
	static const char* const cols[] = {"status", "count", "lastTime"};
	xvalue* rows = ValueArray();
	sqlite3_stmt* stmt = JobSQL[query];
	bool ok = rows != NULL;
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = row && Pack_ReadColumns(row, stmt, cols, 3, 0) &&
			Pack_SetTime(row, "lastTimeText", sqlite3_column_int64(stmt, 2)) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	Pack_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetRef(data, name, rows);
	xrtValueRelease(rows);
	return ok;
}

void StaticJobs_Stats(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET) || !StaticPack_Authorized(resp, session, "static.view")) return;
	static const char* const rules[] = {"ruleCount", "enabledRuleCount", "disabledRuleCount", "lastRuleUpdateTime"};
	static const char* const jobs[] = {"taskCount", "successTaskCount", "failedTaskCount", "pendingTaskCount", "lastTaskCreateTime", "lastTaskFinishTime"};
	static const char* const artifacts[] = {"artifactCount", "artifactTargetCount", "lastArtifactUpdateTime"};
	xvalue* reply = ValueObject(), *data = ValueObject();
	bool ok = reply && data && Pack_Exec(StaticPack.db, "BEGIN");
	if (ok) {
		ok = StaticJobs_Totals(data, RULE_TOTAL, rules, 4) && StaticJobs_Totals(data, JOB_TOTAL, jobs, 6) &&
			StaticJobs_Totals(data, ARTIFACT_TOTAL, artifacts, 3) && StaticJobs_ByStatus(data, RULE_STATUS, "ruleStatusStats") &&
			StaticJobs_ByStatus(data, JOB_STATUS, "taskStatusStats") && ValueSetRef(reply, "data", data);
		ok = Pack_Commit(StaticPack.db, ok);
	}
	xrtValueRelease(data);
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : "could not read static statistics");
}
