#include "workflow_internal.h"
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
#include "packs/content.audit-log/native/audit_log.h"
#endif

const char* const WorkflowActions[] = {"submit", "approve", "reject", "publish", "offline", "schedule", "transfer", "remind", "scheduled-publish"};
const char* const WorkflowPermissions[] = {"workflow.submit", "workflow.review", "workflow.review", "workflow.publish",
	"workflow.publish", "workflow.publish", "workflow.publish", "workflow.publish", "workflow.publish"};

static const char* Workflow_Approve(WorkflowChange* change)
{
	change->approvalCount = 1;
	if (Content_PublicStatus() == 1 || Workflow.options.approvals <= 1) return NULL;
	if (Workflow.options.distinctApprovers) {
		if (change->operatorId <= 0) return "workflow distinct approval requires operatorId";
		sqlite3_stmt* stmt = Workflow.sql[WORKFLOW_APPROVED_BY];
		int rc = Pack_BindInt(stmt, 1, change->id) && Pack_BindInt(stmt, 2, change->operatorId) ?
			sqlite3_step(stmt) : SQLITE_ERROR;
		Pack_Reset(stmt);
		if (rc == SQLITE_ROW) return "operator already approved in current workflow round";
		if (rc != SQLITE_DONE) return "could not check workflow approver";
	}
	sqlite3_stmt* stmt = Workflow.sql[WORKFLOW_APPROVAL_COUNT];
	bool ok = Pack_BindInt(stmt, 1, change->id) && sqlite3_step(stmt) == SQLITE_ROW;
	if (ok) change->approvalCount += sqlite3_column_int(stmt, 0);
	Pack_Reset(stmt);
	change->approvalPending = change->approvalCount < Workflow.options.approvals;
	return ok ? NULL : "could not count workflow approvals";
}

/* Revalidate the whole current round after a reload. Historical approvals
 * cannot silently satisfy a different reviewer sequence. */
static const char* Workflow_Ordered(WorkflowChange* change)
{
	bool dispatch = change->action == WORKFLOW_TRANSFER || change->action == WORKFLOW_REMIND;
	if (!Workflow.options.stageCount) return dispatch ? "ordered review required" : NULL;
	switch (change->action) {
	case WORKFLOW_SUBMIT:
		if (!change->fromDraft && change->fromStatus == 1) return "already in review";
		for (int i = 0; i < Workflow.options.stageCount; i++)
			if (!Content_ReviewerAvailable(Workflow.options.stages[i])) return "reviewer unavailable or missing workflow.review";
		change->assigneeId = Workflow.options.stages[0];
		return NULL;
	case WORKFLOW_OFFLINE:
		return NULL;
	case WORKFLOW_TRANSFER:
	case WORKFLOW_REMIND:
	case WORKFLOW_APPROVE:
	case WORKFLOW_REJECT:
		break;
	default:
		return "ordered review requires approval before publication";
	}
	if (change->fromDraft || change->fromStatus != 1) return "submit the draft first";
	sqlite3_stmt* stmt = Workflow.sql[WORKFLOW_CHAIN];
	int stage = -1;
	int64 assigned = 0, previous[10] = {0};
	int rc = SQLITE_ERROR;
	if (Pack_BindInt(stmt, 1, change->id)) {
		while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
			const char* action = (const char*)sqlite3_column_text(stmt, 0);
			if (stage >= 0 && action && (!strcmp(action, "transfer") || !strcmp(action, "remind"))) {
				assigned = sqlite3_column_int64(stmt, 2);
				continue;
			}
			if (stage + 1 >= Workflow.options.stageCount || !action || strcmp(action, stage < 0 ? "submit" : "approve") ||
				(stage >= 0 && sqlite3_column_int64(stmt, 1) != assigned) ||
				sqlite3_column_int64(stmt, 2) != Workflow.options.stages[stage + 1]) break;
			if (stage >= 0) previous[stage] = assigned;
			assigned = Workflow.options.stages[++stage];
		}
	}
	Pack_Reset(stmt);
	if (rc != SQLITE_DONE || stage < 0) return "review plan changed, return to draft and resubmit";
	if (dispatch) {
		if (change->action == WORKFLOW_REMIND) change->assigneeId = assigned;
		else {
			if (!change->reason || !*change->reason || change->assigneeId == assigned)
				return "transfer requires a different reviewer and a reason";
			for (int i = 0; i < Workflow.options.stageCount; i++) {
				if ((i < stage && previous[i] == change->assigneeId) ||
					(i > stage && Workflow.options.stages[i] == change->assigneeId))
					return "reviewer already participates in this round";
			}
		}
		if (!Content_ReviewerAvailable(change->assigneeId)) return "reviewer unavailable";
		change->approvalPending = true;
		change->approvalCount = stage;
		return NULL;
	}
	if (change->operatorId != assigned || !Content_ReviewerAvailable(change->operatorId)) return "only the assigned reviewer can act at this stage";
	change->assigneeId = change->action == WORKFLOW_APPROVE && stage + 1 < Workflow.options.stageCount ?
		Workflow.options.stages[stage + 1] : 0;
	if (change->assigneeId && !Content_ReviewerAvailable(change->assigneeId)) return "next reviewer unavailable";
	return NULL;
}

static const char* Workflow_Transition(WorkflowChange* change)
{
	const char* ordered = Workflow_Ordered(change);
	if (ordered) return ordered;
	int publicStatus = Content_PublicStatus();
	bool online = !change->fromDraft && change->fromStatus >= publicStatus;
	bool review = publicStatus > 1;
	change->toStatus = 0;
	change->toDraft = false;
	switch (change->action) {
	case WORKFLOW_TRANSFER:
	case WORKFLOW_REMIND:
		change->toStatus = 1;
		break;
	case WORKFLOW_SUBMIT:
		if (online) return "published content cannot be submitted again";
		change->toStatus = review ? 1 : publicStatus;
		break;
	case WORKFLOW_APPROVE:
	case WORKFLOW_PUBLISH:
		if (online) return "content is already published";
		if (review && change->fromStatus != 1) return "content must be waiting for review before approve";
		change->approvalCount = 1;
		if (change->action == WORKFLOW_APPROVE) {
			const char* error = Workflow_Approve(change);
			if (error) return error;
		}
		change->toStatus = change->approvalPending ? 1 : publicStatus;
		break;
	case WORKFLOW_REJECT:
		if (review && change->fromStatus != 1) return "only waiting-review content can be rejected";
		change->toDraft = true;
		break;
	case WORKFLOW_OFFLINE:
		if (change->fromDraft && change->fromStatus < publicStatus) return "draft content is not online";
		break;
	case WORKFLOW_SCHEDULE:
		if (!XAdmin_IsContentScheduleTime(change->publishAt)) return "publishAt must use XRT UTC milliseconds";
		if (change->publishAt <= change->now) return "publishAt must be a future timestamp";
		if (online) return "published content cannot be scheduled";
		change->toDraft = true;
		break;
	case WORKFLOW_SCHEDULED:
		if (!change->fromDraft) return "content is no longer scheduled";
		change->toStatus = publicStatus;
		break;
	default:
		return "unsupported workflow action";
	}
	return NULL;
}

static bool Workflow_Record(const WorkflowChange* change)
{
	const char* action = WorkflowActions[change->action];
	sqlite3_stmt* log = Workflow.sql[WORKFLOW_LOG_ADD];
	if (!Pack_Done(log, Pack_BindInt(log, 1, change->id) && Pack_BindText(log, 2, action) &&
		Pack_BindInt(log, 3, change->fromStatus) && Pack_BindInt(log, 4, change->toStatus) &&
		Pack_BindInt(log, 5, change->fromDraft) && Pack_BindInt(log, 6, change->toDraft) &&
		Pack_BindText(log, 7, change->reason) && Pack_BindInt(log, 8, change->operatorId) &&
		Pack_BindInt(log, 9, change->assigneeId) && Pack_BindInt(log, 10, change->now)) ||
		sqlite3_changes(Workflow.db) != 1) return false;
	str message = change->reason && *change->reason ?
		xrtFormat("workflow %s for content #%lld: %s", action, (long long)change->id, change->reason) :
		xrtFormat("workflow %s for content #%lld", action, (long long)change->id);
	sqlite3_stmt* notification = Workflow.sql[WORKFLOW_NOTIFY_ADD];
	bool ok = message && Pack_Done(notification, Pack_BindInt(notification, 1, change->id) &&
		Pack_BindText(notification, 2, action) && Pack_BindText(notification, 3, message) &&
		Pack_BindInt(notification, 4, change->assigneeId) && Pack_BindInt(notification, 5, change->now)) &&
		sqlite3_changes(Workflow.db) == 1;
	xrtFree(message);
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
	char audit[64];
	snprintf(audit, sizeof(audit), "workflow.%s", action);
	ok = ok && AuditLog_Record("content", change->id, audit, change->reason, NULL, change->request, change->session);
#endif
	return ok;
}

const char* Workflow_Apply(ContentMutationBatch* batch, WorkflowChange* change)
{
	sqlite3_stmt* item = Workflow.sql[WORKFLOW_ITEM];
	int rc = Pack_BindInt(item, 1, change->id) ? sqlite3_step(item) : SQLITE_ERROR;
	int64 category = 0;
	if (rc == SQLITE_ROW) {
		change->fromStatus = sqlite3_column_int64(item, 0);
		change->fromDraft = sqlite3_column_int(item, 1) != 0;
		category = sqlite3_column_int64(item, 2);
	}
	Pack_Reset(item);
	if (rc != SQLITE_ROW) return rc == SQLITE_DONE ? "content not found" : "could not read content state";

	const char* error = Workflow_Transition(change);
	if (error) return error;
	if (change->action == WORKFLOW_TRANSFER || change->action == WORKFLOW_REMIND)
		return Workflow_Record(change) ? NULL : "could not record workflow assignment";
	bool scheduled = change->action == WORKFLOW_SCHEDULE;
	bool setField = scheduled && Workflow.scheduledState.statement;
	ContentMutation mutation = {.kind = CONTENT_SAVE_ITEM, .origin = CONTENT_MUTATION_WORKFLOW, .id = change->id,
		.status = change->toStatus, .draft = change->toDraft, .categoryId = category,
		.request = change->request, .session = change->session};
	if (!Content_ApplyStateMutation(batch, &mutation, setField ? &Workflow.scheduledState : &Workflow.state,
		setField ? change->publishAt : 0)) return mutation.error;
	change->toStatus = mutation.status;
	change->toDraft = mutation.draft;
	if (scheduled && !setField) {
		sqlite3_stmt* add = Workflow.sql[WORKFLOW_SCHEDULE_ADD];
		if (!Pack_Done(add, Pack_BindInt(add, 1, change->id) && Pack_BindInt(add, 2, change->publishAt)))
			return "could not save workflow schedule";
	}
	return Workflow_Record(change) ? NULL : "could not record workflow action";
}

static bool Workflow_ActionResult(xvalue* result, const WorkflowChange* change)
{
	return ValueSetInt(result, "id", change->id) && ValueSetText(result, "action", WorkflowActions[change->action]) &&
		ValueSetInt(result, "status", change->toStatus) && ValueSetBool(result, "isDraft", change->toDraft) &&
		ValueSetInt(result, "assigneeId", change->assigneeId) && ValueSetInt(result, "operatorId", change->operatorId) &&
		ValueSetInt(result, "requiredApprovals", Workflow.options.approvals) &&
		ValueSetInt(result, "approvalCount", change->approvalCount) &&
		ValueSetBool(result, "approvalPending", change->approvalPending) &&
		ValueSetBool(result, "requireDistinctApprovers", Workflow.options.distinctApprovers) &&
		ValueSetBool(result, "logSaved", true) && ValueSetBool(result, "notificationSaved", true) &&
		(change->action != WORKFLOW_SCHEDULE || (ValueSetInt(result, "publishAt", change->publishAt) &&
			Pack_SetTime(result, "publishAtText", change->publishAt)));
}

static bool Workflow_MayAct(xvalue* session, WorkflowAction action)
{
	return Content_PackHasPermission(session, WorkflowPermissions[action]) ||
		Content_PackHasPermission(session, "workflow.manage");
}

void Workflow_Action(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = Pack_Body(req, resp, Workflow.options.bodyLimit, "workflow request body is too large");
	if (!input) return;
	const char* requested = XP_Text(input, "action", Workflow.options.bodyLimit);
	WorkflowAction action = WORKFLOW_ACTION_COUNT;
	if (requested) for (int i = 0; i < WORKFLOW_SCHEDULED; i++)
		if (!strcmp(requested, WorkflowActions[i])) { action = (WorkflowAction)i; break; }
	int64 id = ValueInt(input, "id");
	const char* error = id <= 0 || !requested || !*requested ? "id and action are required" :
		action == WORKFLOW_ACTION_COUNT ? "unsupported workflow action" : NULL;
	if (!error && !Workflow_MayAct(session, action)) {
		xrtValueRelease(input);
		Pack_Reply(resp, 403, NULL, false, "workflow action denied");
		return;
	}
	const char* reason = ValueHas(input, "reason") ? XP_Text(input, "reason", Workflow.options.bodyLimit) : "";
	int64 assignee = 0;
	if (!error && (!reason ||
		(ValueHas(input, "assigneeId") && !XP_Int(input, "assigneeId", 0, INT64_MAX, &assignee)) ||
		(!assignee && ValueHas(input, "reviewerId") && !XP_Int(input, "reviewerId", 0, INT64_MAX, &assignee))))
		error = "invalid workflow reason or assignee";
	char reasonError[80];
	if (!error && strlen(reason) > (size_t)Workflow.options.reasonLimit) {
		snprintf(reasonError, sizeof(reasonError), "workflow reason maxLength is %d", Workflow.options.reasonLimit);
		error = reasonError;
	}
	WorkflowChange change = {.id = id, .action = action, .now = xrtNow(), .reason = reason,
		.assigneeId = assignee, .operatorId = ValueInt(session, "id"), .publishAt = ValueInt(input, "publishAt"),
		.request = req, .session = session};
	xvalue* result = error ? NULL : ValueObject();
	ContentMutationBatch batch;
	if (!error) {
		if (!result || !Content_BeginMutationBatch(&batch, 1)) error = "could not begin workflow action";
		else {
			error = Workflow_Apply(&batch, &change);
			bool ok = !error && Workflow_ActionResult(result, &change);
			if (!Content_EndMutationBatch(&batch, ok) && !error) error = "workflow action rolled back";
		}
	}
	xrtValueRelease(input);
	if (error) { xrtValueRelease(result); result = NULL; }
	Pack_Reply(resp, 200, result, !error, error ? error : "workflow action saved");
}

static bool Workflow_PublishDue(int limit, int64 now, XS_RequestObject req, xvalue* session, xvalue* reply)
{
	int64 due[1000];
	int count = 0, published = 0;
	ContentMutationBatch batch;
	if (!Content_BeginMutationBatch(&batch, (size_t)limit)) return false;
	bool ok = Workflow_CollectDue(now, limit, due, &count);
	for (int i = 0; ok && i < count; i++) {
		WorkflowChange change = {.id = due[i], .action = WORKFLOW_SCHEDULED, .now = now,
			.reason = "scheduled publish due"};
		ok = !Workflow_Apply(&batch, &change);
		if (ok && !change.toDraft && change.toStatus >= Content_PublicStatus()) published++;
	}
	char payload[40], result[40];
	snprintf(payload, sizeof(payload), "{\"limit\":%d}", limit);
	snprintf(result, sizeof(result), "{\"published\":%d}", published);
	ok = ok && Content_RecordCompletedTask("workflow.scheduledPublish", "workflow", 0, payload, result) > 0;
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
	ok = ok && AuditLog_Record("workflow_task", 0, "workflow.scheduled-run", "run scheduled publish", result, req, session);
#else
	(void)req; (void)session;
#endif
	ok = ok && (!reply || (ValueSetInt(reply, "published", published) && ValueSetInt(reply, "limit", limit) &&
		Pack_SetTime(reply, "processTimeText", now)));
	return Content_EndMutationBatch(&batch, ok);
}

void Workflow_RunPeriodic(int64 nowUs)
{
	int64 now = Workflow_NativeTime(nowUs), first;
	int count;
	if (!now || !Workflow_CollectDue(now, 1, &first, &count) ||
		(count && !Workflow_PublishDue(Workflow.options.runLimit, now, NULL, NULL, NULL)))
		printf("[content.workflow] scheduled publication failed\n");
}

void Workflow_RunDue(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Workflow_MayAct(session, WORKFLOW_SCHEDULED)) { Pack_Reply(resp, 403, NULL, false, "workflow action denied"); return; }
	xvalue* input = Pack_Body(req, resp, Workflow.options.bodyLimit, "workflow request body is too large");
	if (!input) return;
	int64 requested = 0;
	bool valid = !ValueHas(input, "limit") || XP_Int(input, "limit", 0, INT64_MAX, &requested);
	xrtValueRelease(input);
	if (!valid) { Pack_Reply(resp, 200, NULL, false, "invalid scheduled publish limit"); return; }
	int limit = Pack_Limit(requested, Workflow.options.runLimit, 1000);
	xvalue* reply = ValueObject();
	bool ok = reply && Workflow_PublishDue(limit, xrtNow(), req, session, reply);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? "scheduled publish processed" : "workflow scheduled publish rolled back");
}
