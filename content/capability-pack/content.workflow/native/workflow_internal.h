#ifndef XADMIN_CONTENT_WORKFLOW_INTERNAL_H
#define XADMIN_CONTENT_WORKFLOW_INTERNAL_H

#include "workflow.h"
#include "pack_http.h"
#include "xadmin/content_schedule_time.h"

typedef enum WorkflowAction {
	WORKFLOW_SUBMIT, WORKFLOW_APPROVE, WORKFLOW_REJECT, WORKFLOW_PUBLISH,
	WORKFLOW_OFFLINE, WORKFLOW_SCHEDULE, WORKFLOW_TRANSFER, WORKFLOW_REMIND, WORKFLOW_SCHEDULED, WORKFLOW_ACTION_COUNT
} WorkflowAction;

typedef enum WorkflowQuery {
	WORKFLOW_ITEM, WORKFLOW_LOG_ADD, WORKFLOW_NOTIFY_ADD, WORKFLOW_APPROVAL_COUNT, WORKFLOW_APPROVED_BY, WORKFLOW_CHAIN,
	WORKFLOW_DUE, WORKFLOW_BLOCKED, WORKFLOW_SCHEDULE_ADD, WORKFLOW_SCHEDULE_REMOVE,
	WORKFLOW_LOG_LIST, WORKFLOW_LOG_CONTENT, WORKFLOW_NOTIFICATION_LIST, WORKFLOW_NOTIFICATION_CONTENT, WORKFLOW_TODO_LIST,
	WORKFLOW_LOG_SUMMARY, WORKFLOW_LOG_ACTIONS, WORKFLOW_NOTIFICATION_SUMMARY,
	WORKFLOW_NOTIFICATION_ACTIONS, WORKFLOW_TODO_COUNT, WORKFLOW_QUERY_COUNT
} WorkflowQuery;

typedef struct WorkflowOptions {
	int runLimit, listLimit, reasonLimit, bodyLimit, approvals, pollSeconds;
	bool distinctApprovers;
	int stageCount;
	int64 stages[10];
} WorkflowOptions;

typedef struct WorkflowStore {
	sqlite3* db;
	sqlite3_stmt* sql[WORKFLOW_QUERY_COUNT];
	ContentStateWrite state, scheduledState;
	WorkflowOptions options;
} WorkflowStore;

typedef struct WorkflowChange {
	WorkflowAction action;
	int64 id, operatorId, assigneeId, publishAt, now;
	const char* reason;
	int64 fromStatus, toStatus;
	bool fromDraft, toDraft, approvalPending;
	int approvalCount;
	XS_RequestObject request;
	xvalue* session;
} WorkflowChange;

extern WorkflowStore Workflow;
extern const char* const WorkflowActions[WORKFLOW_ACTION_COUNT];
extern const char* const WorkflowPermissions[WORKFLOW_ACTION_COUNT];

bool Workflow_PrepareReads(void);
const char* Workflow_Apply(ContentMutationBatch* batch, WorkflowChange* change);
bool Workflow_CollectDue(int64 now, int limit, int64* due, int* count);
bool Workflow_CountBlocked(int64* count);
int64 Workflow_NativeTime(int64 unixTimeUs);
void Workflow_RunPeriodic(int64 nowUs);

#endif
