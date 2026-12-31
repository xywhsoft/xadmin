#include "workflow_internal.h"

#define WORKFLOW_LOG_ROWS "SELECT id,content_id,action,from_status,to_status,from_draft,to_draft," \
	"reason,operator_id,assignee_id,create_time FROM content_workflow_log " \
	"WHERE (?3<=0 OR assignee_id=?3) AND (?4='' OR action=?4) "
#define WORKFLOW_NOTICE_ROWS "SELECT id,content_id,action,message,assignee_id,read_status,create_time " \
	"FROM content_workflow_notification WHERE (?3<=0 OR assignee_id=?3) AND (?4='' OR action=?4) " \
	"AND (?5=2147483647 OR read_status=?5) "
#define WORKFLOW_RECENT "ORDER BY id DESC LIMIT ?1"
#define WORKFLOW_BY_CONTENT "AND content_id=?2 " WORKFLOW_RECENT

static const char* const WorkflowReadSql[] = {
	[WORKFLOW_LOG_LIST] = WORKFLOW_LOG_ROWS WORKFLOW_RECENT,
	[WORKFLOW_LOG_CONTENT] = WORKFLOW_LOG_ROWS WORKFLOW_BY_CONTENT,
	[WORKFLOW_NOTIFICATION_LIST] = WORKFLOW_NOTICE_ROWS WORKFLOW_RECENT,
	[WORKFLOW_NOTIFICATION_CONTENT] = WORKFLOW_NOTICE_ROWS WORKFLOW_BY_CONTENT,
	[WORKFLOW_TODO_LIST] = "SELECT c.id,c.title,c.status,c.is_draft,c.update_time,COALESCE(l.assignee_id,0),"
		"COALESCE(l.reason,''),COALESCE(l.action,''),COALESCE(l.create_time,0) FROM content_item c "
		"LEFT JOIN content_workflow_log l ON l.id=(SELECT id FROM content_workflow_log WHERE content_id=c.id ORDER BY id DESC LIMIT 1) "
		"WHERE c.delete_time=0 AND (c.is_draft=1 OR c.status<?6) AND (?3<=0 OR l.assignee_id=?3) AND (?5=2147483647 OR c.status=?5) "
		"ORDER BY c.update_time DESC,c.id DESC LIMIT ?1",
	[WORKFLOW_LOG_SUMMARY] = "SELECT count(*),coalesce(max(create_time),0) FROM content_workflow_log",
	[WORKFLOW_LOG_ACTIONS] = "SELECT action,count(*),max(create_time) FROM content_workflow_log "
		"GROUP BY action ORDER BY count(*) DESC,action",
	[WORKFLOW_NOTIFICATION_SUMMARY] = "SELECT count(*),coalesce(sum(read_status=0),0),coalesce(max(create_time),0) FROM content_workflow_notification",
	[WORKFLOW_NOTIFICATION_ACTIONS] = "SELECT action,count(*),max(create_time) FROM content_workflow_notification "
		"GROUP BY action ORDER BY count(*) DESC,action",
	[WORKFLOW_TODO_COUNT] = "SELECT count(*) FROM content_item WHERE delete_time=0 AND (is_draft=1 OR status<?1)"
};

bool Workflow_PrepareReads(void)
{
	for (size_t i = WORKFLOW_LOG_LIST; i <= WORKFLOW_TODO_COUNT; i++)
		if (sqlite3_prepare_v3(Workflow.db, WorkflowReadSql[i], -1, SQLITE_PREPARE_PERSISTENT,
			&Workflow.sql[i], NULL) != SQLITE_OK) return false;
	return true;
}

static bool Workflow_ReadRow(xvalue* row, sqlite3_stmt* stmt, WorkflowQuery kind)
{
	static const char* const log[] = {"id", "contentId", "action", "fromStatus", "toStatus", "fromDraft",
		"toDraft", "reason", "operatorId", "assigneeId", "createTime"};
	static const char* const notifications[] = {"id", "contentId", "action", "message", "assigneeId", "readStatus", "createTime"};
	static const char* const todo[] = {"id", "title", "status", "isDraft", "updateTime", "assigneeId", "lastReason", "lastAction", "logTime"};
	switch (kind) {
	case WORKFLOW_LOG_LIST:
		return Pack_ReadColumns(row, stmt, log, 11, (1u << 2) | (1u << 7)) &&
			ValueSetBool(row, "fromDraft", sqlite3_column_int(stmt, 5) != 0) &&
			ValueSetBool(row, "toDraft", sqlite3_column_int(stmt, 6) != 0) &&
			Pack_SetTime(row, "createTimeText", sqlite3_column_int64(stmt, 10));
	case WORKFLOW_NOTIFICATION_LIST:
		return Pack_ReadColumns(row, stmt, notifications, 7, (1u << 2) | (1u << 3)) &&
			Pack_SetTime(row, "createTimeText", sqlite3_column_int64(stmt, 6));
	default: {
		xtime updated = sqlite3_column_int64(stmt, 4);
		return Pack_ReadColumns(row, stmt, todo, 9, (1u << 1) | (1u << 6) | (1u << 7)) &&
			ValueSetBool(row, "isDraft", sqlite3_column_int(stmt, 3) != 0) &&
			Pack_SetTime(row, "updateTimeText", updated) &&
			Pack_SetTime(row, "logTimeText", sqlite3_column_int64(stmt, 8));
	}
	}
}

static void Workflow_List(XS_RequestObject req, XS_ResponseObject resp, WorkflowQuery kind)
{
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	bool todo = kind == WORKFLOW_TODO_LIST, notification = kind == WORKFLOW_NOTIFICATION_LIST;
	int limit = Pack_Limit(Pack_Query(req, "limit", 0), Workflow.options.listLimit, Workflow.options.listLimit);
	int64 assignee = Pack_Query(req, "assigneeId", 0), contentId = Pack_Query(req, "contentId", 0);
	int64 status = Pack_Query(req, todo ? "status" : "readStatus", INT32_MAX);
	char local[48];
	char* action = todo ? local : Core_QueryText(req, "action", local, sizeof(local));
	if (!action) { Pack_Reply(resp, 500, NULL, false, "could not read workflow action"); return; }
	bool byContent = !todo && contentId > 0;
	WorkflowQuery query = byContent ? (notification ? WORKFLOW_NOTIFICATION_CONTENT : WORKFLOW_LOG_CONTENT) : kind;
	sqlite3_stmt* stmt = Workflow.sql[query];
	xvalue* rows = ValueArray(), *reply = ValueObject();
	bool ok = rows && reply && Pack_BindInt(stmt, 1, limit) && Pack_BindInt(stmt, 3, assignee) &&
		(!byContent || Pack_BindInt(stmt, 2, contentId)) && (todo || Pack_BindText(stmt, 4, action)) &&
		((!todo && !notification) || Pack_BindInt(stmt, 5, status)) &&
		(!todo || Pack_BindInt(stmt, 6, Content_PublicStatus()));
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = row && Workflow_ReadRow(row, stmt, kind) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	Pack_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetRef(reply, "data", rows) &&
		ValueSetInt(reply, "limit", limit) && ValueSetInt(reply, "maxListRows", Workflow.options.listLimit) &&
		ValueSetInt(reply, "assigneeIdFilter", assignee) &&
		(todo || (ValueSetInt(reply, "contentIdFilter", contentId) && ValueSetText(reply, "actionFilter", action))) &&
		((!todo && !notification) || status == INT32_MAX || ValueSetInt(reply, todo ? "statusFilter" : "readStatusFilter", status)) &&
		(!notification || ValueSetInt(reply, "count", ValueCount(rows)));
	if (action != local) xrtFree(action);
	xrtValueRelease(rows);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : "could not read workflow records");
}

void Workflow_Log(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Workflow_List(req, resp, WORKFLOW_LOG_LIST);
}

void Workflow_Todo(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Workflow_List(req, resp, WORKFLOW_TODO_LIST);
}

void Workflow_Notifications(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Workflow_List(req, resp, WORKFLOW_NOTIFICATION_LIST);
}

static bool Workflow_StatsSummary(xvalue* stats, WorkflowQuery kind)
{
	sqlite3_stmt* stmt = Workflow.sql[kind];
	bool log = kind == WORKFLOW_LOG_SUMMARY;
	bool ok = sqlite3_step(stmt) == SQLITE_ROW &&
		ValueSetInt(stats, log ? "logCount" : "notificationCount", sqlite3_column_int64(stmt, 0)) &&
		(log || ValueSetInt(stats, "unreadNotificationCount", sqlite3_column_int64(stmt, 1)));
	int64 last = ok ? sqlite3_column_int64(stmt, log ? 1 : 2) : 0;
	Pack_Reset(stmt);
	return ok && ValueSetInt(stats, log ? "lastLogTime" : "lastNotificationTime", last) &&
		Pack_SetTime(stats, log ? "lastLogTimeText" : "lastNotificationTimeText", last);
}

static bool Workflow_StatsActions(xvalue* stats, WorkflowQuery kind)
{
	static const char* const columns[] = {"action", "count", "lastTime"};
	xvalue* rows = ValueArray();
	sqlite3_stmt* stmt = Workflow.sql[kind];
	bool ok = rows != NULL;
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = row && Pack_ReadColumns(row, stmt, columns, 3, 1) &&
			Pack_SetTime(row, "lastTimeText", sqlite3_column_int64(stmt, 2)) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	Pack_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetRef(stats,
		kind == WORKFLOW_LOG_ACTIONS ? "actionStats" : "notificationActionStats", rows);
	xrtValueRelease(rows);
	return ok;
}

static bool Workflow_BuildPlan(xvalue* stats)
{
	static const struct {const char* key; const char* owner; int status; bool draft;} nodes[] = {
		{"draft", "author", 0, true}, {"review", "assignee", 1, false}, {"approved", "publisher", -1, false},
		{"scheduled", "publisher", 0, true}, {"offline", "publisher", 0, false}
	};
	const char* from[] = {"draft", "review", "review", "review", "approved", "draft|review", "review", "review", "scheduled"};
	const char* to[] = {Content_PublicStatus() > 1 ? "review" : "approved",
		Workflow.options.approvals > 1 && Content_PublicStatus() > 1 ? "review|approved" : "approved",
		"draft", "approved", "offline", "scheduled", "review", "review", "approved"};
	xvalue* plan = ValueObject(), *nodeList = ValueArray(), *transitions = ValueArray();
	bool ok = plan && nodeList && transitions;
	for (size_t i = 0; ok && i < sizeof(nodes) / sizeof(*nodes); i++) {
		xvalue* row = ValueObject();
		ok = row && ValueSetText(row, "key", nodes[i].key) && ValueSetText(row, "title", nodes[i].key) &&
			ValueSetText(row, "owner", nodes[i].owner) && ValueSetBool(row, "isDraft", nodes[i].draft) &&
			ValueSetInt(row, "status", nodes[i].status < 0 ? Content_PublicStatus() : nodes[i].status) && ValueArrayRef(nodeList, row);
		xrtValueRelease(row);
	}
	for (size_t i = 0; ok && i < WORKFLOW_ACTION_COUNT; i++) {
		if (!Workflow.options.stageCount && (i == WORKFLOW_TRANSFER || i == WORKFLOW_REMIND)) continue;
		if (Workflow.options.stageCount && (i == WORKFLOW_PUBLISH || i == WORKFLOW_SCHEDULE || i == WORKFLOW_SCHEDULED)) continue;
		xvalue* row = ValueObject();
		ok = row && ValueSetText(row, "action", WorkflowActions[i]) && ValueSetText(row, "fromNode", from[i]) &&
			ValueSetText(row, "toNode", to[i]) && ValueSetText(row, "permission", WorkflowPermissions[i]) &&
			ValueSetBool(row, "automatic", i == WORKFLOW_SCHEDULED) && ValueArrayRef(transitions, row);
		xrtValueRelease(row);
	}
	xvalue* stages = ValueArray();
	for (int i = 0; ok && i < Workflow.options.stageCount; i++)
		ok = stages && ValueArrayOwn(stages, xrtValueInt(Workflow.options.stages[i]));
	ok = ok && stages && ValueSetRef(plan, "reviewStages", stages);
	xrtValueRelease(stages);
	ok = ok && ValueSetText(plan, "modelVersion", Workflow.options.stageCount ? "workflow-v2-ordered" : "workflow-v1-requiredApprovals-compatible") &&
		ValueSetInt(plan, "requiredApprovals", Workflow.options.approvals) &&
		ValueSetBool(plan, "requireDistinctApprovers", Workflow.options.distinctApprovers) &&
		ValueSetRef(plan, "nodes", nodeList) && ValueSetRef(plan, "transitions", transitions) && ValueSetRef(stats, "workflowPlan", plan);
	xrtValueRelease(nodeList);
	xrtValueRelease(transitions);
	xrtValueRelease(plan);
	return ok;
}

static bool Workflow_StatsDue(xvalue* stats)
{
	int64 due[1001];
	int count, limit = Workflow.options.listLimit;
	int64 blocked;
	xvalue* info = ValueObject();
	bool ok = info && Workflow_CollectDue(xrtNow(), limit + 1, due, &count) && Workflow_CountBlocked(&blocked);
	if (ok) {
		int visible = count > limit ? limit : count;
		ok = ValueSetInt(info, "dueCount", visible) && ValueSetInt(info, "scannedDraftCount", visible) &&
			ValueSetInt(info, "scanLimit", limit) && ValueSetBool(info, "truncated", count > limit) &&
			ValueSetInt(info, "blockedTimestampCount", blocked) &&
			ValueSetText(info, "diagnosticMode", "read-only") && ValueSetRef(stats, "scheduledDue", info);
	}
	xrtValueRelease(info);
	return ok;
}

void Workflow_Stats(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	xvalue* data = ValueObject(), *config = ValueObject(), *reply = ValueObject();
	bool ok = data && config && reply && Pack_Exec(Workflow.db, "BEGIN");
	if (ok) {
		sqlite3_stmt* todo = Workflow.sql[WORKFLOW_TODO_COUNT];
		ok = Pack_BindInt(todo, 1, Content_PublicStatus()) && sqlite3_step(todo) == SQLITE_ROW &&
			ValueSetInt(data, "todoCount", sqlite3_column_int64(todo, 0));
		Pack_Reset(todo);
		ok = ok && Workflow_StatsSummary(data, WORKFLOW_LOG_SUMMARY) && Workflow_StatsSummary(data, WORKFLOW_NOTIFICATION_SUMMARY) &&
			Workflow_StatsActions(data, WORKFLOW_LOG_ACTIONS) && Workflow_StatsActions(data, WORKFLOW_NOTIFICATION_ACTIONS) &&
			Workflow_StatsDue(data) && Workflow_BuildPlan(data);
		ok = Pack_Commit(Workflow.db, ok);
	}
	ok = ok && ValueSetInt(config, "requiredApprovals", Workflow.options.approvals) &&
		ValueSetBool(config, "requireDistinctApprovers", Workflow.options.distinctApprovers) &&
		ValueSetBool(config, "multiApprovalEnabled", Workflow.options.approvals > 1) &&
		ValueSetText(config, "diagnosticMode", "read-only") && ValueSetRef(data, "approvalConfig", config) && ValueSetRef(reply, "data", data);
	xrtValueRelease(config);
	xrtValueRelease(data);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : "could not read workflow statistics");
}

void Workflow_Page(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (Pack_Method(req, resp, XHTTP_METHOD_GET))
		xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\n",
			WorkflowWorkbench, strlen(WorkflowWorkbench));
}
