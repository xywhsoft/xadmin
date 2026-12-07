#ifndef XADMIN_CONTENT_STATIC_PUBLISH_H
#define XADMIN_CONTENT_STATIC_PUBLISH_H

#include "static_artifact.h"
#include "static_render.h"

typedef struct StaticOptions {
	char* outputDir;
	int autoRules, listRows, cleanRows, retryRows, generateBytes, requestBytes;
	bool autoGenerate, autoClean, backgroundPublish;
} StaticOptions;

typedef struct StaticPublisher {
	StaticOptions options;
	StaticRenderer renderer;
	StaticArtifacts artifacts;
	sqlite3* db;
	sqlite3_stmt* rule;
	sqlite3_stmt* automaticRules;
	sqlite3_stmt* task;
	sqlite3_stmt* published;
#ifdef XADMIN_CAP_CONTENT_ACCESS
	sqlite3_stmt* accessNext;
	sqlite3_stmt* accessDone;
	sqlite3_stmt* accessRetry;
	sqlite3_stmt* accessContent;
#ifdef XADMIN_CAP_CONTENT_CATEGORY
	sqlite3_stmt* accessCategory;
#endif
#endif
} StaticPublisher;

typedef struct StaticPublication {
	int64 ruleId, targetId;
	const char* explicitPath;
	const char* auditAction;
	XS_RequestObject request;
	xvalue* session;
	bool backgroundTask;
	bool allowRestricted;
} StaticPublication;

typedef struct StaticPublicationResult {
	int64 taskId, backgroundTaskId, artifactId;
	char* path;
	const char* error;
} StaticPublicationResult;

bool StaticPublisher_Configure(StaticPublisher* publisher, const xvalue* config);
bool StaticPublisher_Start(StaticPublisher* publisher, sqlite3* db, XAdminPluginHandle handle, const char* xid);
void StaticPublisher_Stop(StaticPublisher* publisher);
bool StaticPublisher_Backfill(StaticPublisher* publisher);
#ifdef XADMIN_CAP_CONTENT_ACCESS
bool StaticPublisher_QueueAccess(StaticPublisher* publisher, int64 target);
void StaticPublisher_RefreshAccess(StaticPublisher* publisher, int64 now);
#endif
/* The result owns its path. Failure may still return a recorded task. */
bool StaticPublisher_Generate(StaticPublisher* publisher, const StaticPublication* publication, StaticPublicationResult* result);
bool StaticPublisher_Invalidate(StaticPublisher* publisher, const ContentMutation* mutation);
bool StaticPublisher_Enqueue(StaticPublisher* publisher, const ContentMutation* mutation);
const char* StaticPublisher_RunJob(StaticPublisher* publisher, int64 target, const char* payload);
void StaticPublisher_AfterCommit(StaticPublisher* publisher, const ContentMutation* mutation);

#endif
