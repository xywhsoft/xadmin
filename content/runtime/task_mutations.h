#ifndef XADMIN_CONTENT_TASK_MUTATIONS_H
#define XADMIN_CONTENT_TASK_MUTATIONS_H
#include "plugin_support.h"

enum ContentTaskOperation {TASK_CREATE, TASK_CANCEL, TASK_RETRY, TASK_MUTATION_COUNT};
static sqlite3_stmt* G_TaskMutations[TASK_MUTATION_COUNT];

static bool Content_StartTaskMutations(sqlite3* db)
{
	return Core_Prepare(db, &G_TaskMutations[TASK_CREATE], "INSERT INTO content_background_task("
		"task_type,target_type,target_id,payload_json,create_time,update_time) VALUES(?1,?2,?3,?4,?5,?5)") &&
		Core_Prepare(db, &G_TaskMutations[TASK_CANCEL], "UPDATE content_background_task "
			"SET status=-2,error_message='cancelled',update_time=?1,finish_time=?1 WHERE id=?2 AND status IN(0,1)") &&
		Core_Prepare(db, &G_TaskMutations[TASK_RETRY], "UPDATE content_background_task "
			"SET status=0,progress=0,error_message='',retry_count=retry_count+1,update_time=?1,finish_time=0 WHERE id=?2");
}

static void Content_StopTaskMutations(void)
{
	for (size_t i = 0; i < TASK_MUTATION_COUNT; i++) sqlite3_finalize(G_TaskMutations[i]);
	memset(G_TaskMutations, 0, sizeof(G_TaskMutations));
}

static void Content_ChangeTask(XS_RequestObject req, XS_ResponseObject resp, xvalue* session, enum ContentTaskOperation operation)
{
	static const char* const actions[] = {"created", "cancelled", "retried"};
	if (xsReqMethodID(req) != XHTTP_METHOD_POST) { Core_Reply(resp, 405, Core_Result("method not allowed")); return; }
	const size_t limit = 65536;
	if (XAdmin_ReqBodyLen(req) > limit) { Core_Reply(resp, 200, Core_Result("task request body is too large")); return; }
	xvalue* input = Core_Body(req);
	if (xrtValueType(input) != XVALUE_OBJECT) {
		xrtValueRelease(input);
		Core_Reply(resp, 200, Core_Result("invalid request body"));
		return;
	}
	const char* type = NULL, *target = NULL, *payload = NULL, *error = NULL;
	int64 id = 0, targetId = 0;
	bool create = operation == TASK_CREATE;
	if (create) {
		type = XP_Text(input, "taskType", limit);
		target = XP_Text(input, "targetType", limit);
		payload = ValueHas(input, "payload") ? XP_Text(input, "payload", limit) : "";
		if (!type || !*type || !target || !*target) error = "taskType and targetType are required";
		else if (!payload || (ValueHas(input, "targetId") && !xrtValueGetInt(ValueGet(input, "targetId"), &targetId)))
			error = "invalid task payload or targetId";
		else if (Content_FindJob(type)) error = "use the capability's task producer";
	} else {
		id = ValueInt(input, "id");
		if (id <= 0) error = "id is required";
	}
	xvalue* reply = Core_Result(NULL);
	if (!error && reply && Core_Exec(G_Content.db, "BEGIN IMMEDIATE")) {
		sqlite3_stmt* stmt = G_TaskMutations[operation];
		int64 now = xrtNow();
		bool changed = create || Content_ResetQueuedJob(id, session, operation == TASK_RETRY);
		bool bound = changed && (create ? sqlite3_bind_text(stmt, 1, type, -1, SQLITE_STATIC) == SQLITE_OK &&
			sqlite3_bind_text(stmt, 2, target, -1, SQLITE_STATIC) == SQLITE_OK &&
			sqlite3_bind_int64(stmt, 3, targetId) == SQLITE_OK &&
			sqlite3_bind_text(stmt, 4, *payload ? payload : "{}", -1, SQLITE_STATIC) == SQLITE_OK &&
			sqlite3_bind_int64(stmt, 5, now) == SQLITE_OK :
			sqlite3_bind_int64(stmt, 1, now) == SQLITE_OK && sqlite3_bind_int64(stmt, 2, id) == SQLITE_OK);
		bool ok = bound && sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(G_Content.db) == 1;
		Core_Reset(stmt);
		if (create && ok) id = sqlite3_last_insert_rowid(G_Content.db);
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
		static const char* const audit[] = {"task.create", "task.cancel", "task.retry"};
		ok = ok && AuditLog_Record("content_background_task", id, audit[operation], create ? type : actions[operation], NULL, req, session);
#else
		(void)session;
#endif
		ok = ok && ValueSetInt(reply, "id", id) && ValueSetText(reply, "message", actions[operation]);
		if (!ok || !Core_Exec(G_Content.db, "COMMIT")) {
			Core_Exec(G_Content.db, "ROLLBACK");
			error = "could not change task";
		}
	} else if (!error) error = "could not change task";
	xrtValueRelease(input);
	if (error) {
		xrtValueRelease(reply);
		reply = Core_Result(error);
	}
	Core_Reply(resp, 200, reply);
}

static void Content_TaskCreate(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	Content_ChangeTask(req, resp, session, TASK_CREATE);
}

static void Content_TaskCancel(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	Content_ChangeTask(req, resp, session, TASK_CANCEL);
}

static void Content_TaskRetry(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	Content_ChangeTask(req, resp, session, TASK_RETRY);
}

#endif
