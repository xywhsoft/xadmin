#include "workflow_internal.h"
#include "xadmin/content_review.h"

WorkflowStore Workflow;

#define WORKFLOW_ROUND "COALESCE((SELECT id FROM content_workflow_log WHERE content_id=?1 " \
	"AND action IN ('submit','reject','offline','schedule','publish','scheduled-publish') ORDER BY id DESC LIMIT 1),0)"

static const char* const WorkflowWriteSql[] = {
	[WORKFLOW_CHAIN] = "SELECT action,operator_id,assignee_id FROM content_workflow_log WHERE content_id=?1 AND id>="
		WORKFLOW_ROUND " ORDER BY id LIMIT 11",
	[WORKFLOW_ITEM] = "SELECT status,is_draft,category_id FROM content_item WHERE id=?1 AND delete_time=0",
	[WORKFLOW_LOG_ADD] = "INSERT INTO content_workflow_log(content_id,action,from_status,to_status,from_draft,to_draft,"
		"reason,operator_id,assignee_id,create_time) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10)",
	[WORKFLOW_NOTIFY_ADD] = "INSERT INTO content_workflow_notification(content_id,action,message,assignee_id,create_time) "
		"VALUES(?1,?2,?3,?4,?5)",
	[WORKFLOW_APPROVAL_COUNT] = "SELECT count(*) FROM content_workflow_log WHERE content_id=?1 AND action='approve' "
		"AND id>" WORKFLOW_ROUND,
	[WORKFLOW_APPROVED_BY] = "SELECT 1 FROM content_workflow_log WHERE content_id=?1 AND action='approve' "
		"AND id>" WORKFLOW_ROUND " AND operator_id=?2 LIMIT 1"
};

static bool Workflow_Prepare(WorkflowQuery index, const char* sql)
{
	return sql && sqlite3_prepare_v3(Workflow.db, sql, -1, SQLITE_PREPARE_PERSISTENT, &Workflow.sql[index], NULL) == SQLITE_OK;
}

bool Workflow_Configure(const xvalue* config)
{
	Workflow.options = (WorkflowOptions){
		.runLimit = Pack_Limit(ValueInt(config, "defaultScheduledLimit"), 100, 1000),
		.listLimit = Pack_Limit(ValueInt(config, "maxListRows"), 200, 1000),
		.reasonLimit = Pack_Limit(ValueInt(config, "maxReasonLength"), 1000, 5000),
		.bodyLimit = Pack_Limit(ValueInt(config, "maxRequestBytes"), 65536, 262144),
		.approvals = Pack_Limit(ValueInt(config, "requiredApprovals"), 1, 10),
		.pollSeconds = Pack_Limit(ValueInt(config, "schedulePollSeconds"), 0, 3600),
		.distinctApprovers = ValueBool(config, "requireDistinctApprovers")
	};
	Workflow.options.stageCount = XAdmin_ReviewStages(ValueText(config, "reviewStages"), Workflow.options.stages);
	if (Workflow.options.stageCount < 0) return false;
	if (Workflow.options.stageCount) {
		if (Content_PublicStatus() <= 1) return false;
		Workflow.options.approvals = Workflow.options.stageCount;
		Workflow.options.distinctApprovers = true;
		Workflow.options.pollSeconds = 0;
	}
	if (Workflow.options.bodyLimit < 512) Workflow.options.bodyLimit = 512;
	return true;
}

static bool Workflow_PrepareColumnSchedule(const ContentModelColumn* field)
{
	const char* drafts = "delete_time=0 AND is_draft=1";
	char* timestamp = field->storage == CONTENT_VALUE_INTEGER ? sqlite3_mprintf("\"%w\"", field->column) :
		sqlite3_mprintf("CAST(\"%w\" AS INTEGER)", field->column);
	/* The index name changes when the model maps the date to a new storage
	 * column. Existing columns, indexes and payloads remain readable. */
	char* index = sqlite3_mprintf("idx_content_due_%s", field->column);
	char* create = timestamp && index ? sqlite3_mprintf("CREATE INDEX IF NOT EXISTS \"%w\" ON content_item(%s,id) "
		"WHERE %s AND %s>0", index, timestamp, drafts, timestamp) : NULL;
	char* valid = timestamp ? sqlite3_mprintf(field->storage == CONTENT_VALUE_INTEGER ?
		"typeof(\"%w\")='integer'" : "\"%w\"=CAST(CAST(\"%w\" AS INTEGER) AS TEXT)", field->column, field->column) : NULL;
	char* due = valid && index ? sqlite3_mprintf("SELECT id FROM content_item INDEXED BY \"%w\" "
		"WHERE %s AND %s>0 AND %s>=?3 AND %s<=?1 AND %s ORDER BY %s,id LIMIT ?2",
		index, drafts, timestamp, timestamp, timestamp, valid, timestamp) : NULL;
	char* blocked = valid ? sqlite3_mprintf("SELECT count(*) FROM content_item WHERE %s "
		"AND \"%w\" IS NOT NULL AND CAST(\"%w\" AS TEXT) NOT IN ('','0') AND NOT (%s AND %s BETWEEN ?1 AND ?2)",
		drafts, field->column, field->column, valid, timestamp) : NULL;
	bool ok = create && Pack_Exec(Workflow.db, create) && Workflow_Prepare(WORKFLOW_DUE, due) &&
		Workflow_Prepare(WORKFLOW_BLOCKED, blocked) && Content_PrepareStateWrite(&Workflow.scheduledState, field->name);
	sqlite3_free(blocked);
	sqlite3_free(valid);
	sqlite3_free(due);
	sqlite3_free(create);
	sqlite3_free(index);
	sqlite3_free(timestamp);
	return ok;
}

static bool Workflow_PrepareSchedule(void)
{
	const ContentModelColumn* field = NULL, *defaultField = NULL;
	xvalue* metadata = JsonParseN(Content_ModelMetadata(), 0);
	if (!metadata) return false;
	const char* name = ValueText(ValueGet(ValueGet(ValueGet(metadata, "data"), "spec"), "entity"), "publishedAtField");
	for (const ContentModelColumn* column = Content_ModelColumns(); column->name; column++) {
		if (name && *name && !strcmp(column->name, name)) { field = column; break; }
		if (!strcmp(column->role, "publishedAt")) field = column;
		if (!strcmp(column->name, "publishedAt") || !strcmp(column->name, "published_at")) defaultField = column;
	}
	xrtValueRelease(metadata);
	if (!field) field = defaultField;
	if (field && !strncmp(field->column, "f_", 2) &&
		(field->storage == CONTENT_VALUE_INTEGER || field->storage == CONTENT_VALUE_TEXT))
		return Workflow_PrepareColumnSchedule(field);
	return Workflow_Prepare(WORKFLOW_DUE, "SELECT q.content_id FROM content_workflow_schedule q "
			"JOIN content_item c ON c.id=q.content_id WHERE q.publish_at BETWEEN ?3 AND ?1 "
			"AND typeof(q.publish_at)='integer' AND c.delete_time=0 AND c.is_draft=1 ORDER BY q.publish_at,q.content_id LIMIT ?2") &&
		Workflow_Prepare(WORKFLOW_BLOCKED, "SELECT count(*) FROM content_workflow_schedule q JOIN content_item c ON c.id=q.content_id "
			"WHERE c.delete_time=0 AND c.is_draft=1 AND (typeof(q.publish_at)<>'integer' OR q.publish_at NOT BETWEEN ?1 AND ?2)") &&
		Workflow_Prepare(WORKFLOW_SCHEDULE_ADD, "INSERT INTO content_workflow_schedule VALUES(?1,?2) "
			"ON CONFLICT(content_id) DO UPDATE SET publish_at=excluded.publish_at") &&
		Workflow_Prepare(WORKFLOW_SCHEDULE_REMOVE, "DELETE FROM content_workflow_schedule WHERE content_id=?1");
}

bool Workflow_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	Workflow.db = db;
	/* Archived versions of the existing log predate assignee tracking. */
	if (sqlite3_table_column_metadata(db, NULL, "content_workflow_log", "assignee_id", NULL, NULL, NULL, NULL, NULL) != SQLITE_OK &&
		!Pack_Exec(db, "ALTER TABLE content_workflow_log ADD COLUMN assignee_id INTEGER NOT NULL DEFAULT 0")) return false;
	for (size_t i = 0; i < sizeof(WorkflowWriteSql) / sizeof(*WorkflowWriteSql); i++)
		if (!Workflow_Prepare((WorkflowQuery)i, WorkflowWriteSql[i])) return false;
	if (Workflow.options.distinctApprovers) {
		sqlite3_finalize(Workflow.sql[WORKFLOW_APPROVAL_COUNT]);
		Workflow.sql[WORKFLOW_APPROVAL_COUNT] = NULL;
		if (!Workflow_Prepare(WORKFLOW_APPROVAL_COUNT, "SELECT count(DISTINCT operator_id) FROM content_workflow_log "
			"WHERE content_id=?1 AND action='approve' AND id>" WORKFLOW_ROUND " AND operator_id>0")) return false;
	}
	if (!Content_PrepareStateWrite(&Workflow.state, NULL) || !Workflow_PrepareSchedule() || !Workflow_PrepareReads()) return false;
	int64 blocked;
	if (!Workflow_CountBlocked(&blocked)) return false;
	if (blocked) printf("[content.workflow] %s: %lld schedule values blocked; review and reschedule in XRT UTC milliseconds\n",
		xid, (long long)blocked);
	char* href = xrtFormat("/admin/view/plugin/%s/pack/content_workflow", xid);
	XAdminMenuDecl menu = {.key = "content.workflow", .parent_id = Content_PackMenuParent(), .title = "审核流程",
		.type = 1, .open_type = "_component", .href = href, .sort = 260, .visible = true};
	bool ok = href && XAdmin_RegisterMenu(handle, &menu, NULL, NULL) == 0;
	xrtFree(href);
	return ok && (!Workflow.options.pollSeconds ||
		XAdmin_RegisterIsolatedPeriodicTask(handle, Workflow.options.pollSeconds, Workflow_RunPeriodic) == 0);
}

void Workflow_Stop(void)
{
	for (size_t i = 0; i < WORKFLOW_QUERY_COUNT; i++) sqlite3_finalize(Workflow.sql[i]);
	sqlite3_finalize(Workflow.state.statement);
	sqlite3_finalize(Workflow.scheduledState.statement);
	memset(&Workflow, 0, sizeof(Workflow));
}

const char* Workflow_AfterWrite(sqlite3* db, const ContentMutation* mutation)
{
	if (Workflow.options.stageCount && mutation->kind == CONTENT_SAVE_ITEM &&
		mutation->origin != CONTENT_MUTATION_WORKFLOW && !mutation->draft && mutation->status >= 1)
		return "save as draft and submit to the ordered reviewers";
	sqlite3_stmt* wipe = Workflow.sql[WORKFLOW_SCHEDULE_REMOVE];
	if (db != Workflow.db || (wipe && (mutation->kind == CONTENT_REMOVE_ITEM || !mutation->draft) &&
		!Pack_Done(wipe, Pack_BindInt(wipe, 1, mutation->id)))) return "could not clear workflow schedule";
	return NULL;
}

bool Workflow_CollectDue(int64 now, int limit, int64* due, int* count)
{
	sqlite3_stmt* stmt = Workflow.sql[WORKFLOW_DUE];
	int rc = SQLITE_ERROR;
	*count = 0;
	if (XAdmin_IsContentScheduleTime(now) && Pack_BindInt(stmt, 1, now) && Pack_BindInt(stmt, 2, limit) &&
		Pack_BindInt(stmt, 3, XADMIN_SCHEDULE_TIME_MIN))
		while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) due[(*count)++] = sqlite3_column_int64(stmt, 0);
	Pack_Reset(stmt);
	return rc == SQLITE_DONE;
}

bool Workflow_CountBlocked(int64* count)
{
	sqlite3_stmt* stmt = Workflow.sql[WORKFLOW_BLOCKED];
	bool ok = Pack_BindInt(stmt, 1, XADMIN_SCHEDULE_TIME_MIN) && Pack_BindInt(stmt, 2, XADMIN_SCHEDULE_TIME_MAX) &&
		sqlite3_step(stmt) == SQLITE_ROW;
	if (ok) *count = sqlite3_column_int64(stmt, 0);
	Pack_Reset(stmt);
	return ok;
}

int64 Workflow_NativeTime(int64 unixTimeUs)
{
	int64 value = 0;
	if (unixTimeUs > 0) xrtTimeFromUnixMs(unixTimeUs / 1000, &value);
	return value;
}
