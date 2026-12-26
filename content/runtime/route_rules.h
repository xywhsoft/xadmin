#ifndef XADMIN_CONTENT_ROUTE_RULES_H
#define XADMIN_CONTENT_ROUTE_RULES_H

#include "content_pack.h"

typedef struct ContentRouteRuleProvider {
	const char* package;
	const char* type;
	const char* prefix;
	const char* capture;
	const char* description;
	const char* warning;
	void* handler;
	void* defaultHandler;
	int priority;
	bool tail;
	bool enabled;
	bool (*snapshot)(int* count);
	bool (*list)(xvalue* rows, int limit, int64 status, const char* pattern);
} ContentRouteRuleProvider;

/* Providers borrow their configuration for the lifetime of the plugin. */
bool RouteRules_AddProvider(const ContentRouteRuleProvider* provider);
char* RouteRules_Prefix(const char* option, const char* xid, const char* suffix);
bool RouteRules_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void RouteRules_Stop(void);

/* Changes to generated snapshots join the existing private database transaction.
 * Prepare sees pending SQL writes and builds the matcher before COMMIT. */
bool RouteRules_Sync(int* count);
XAdminDynamicRoutePlan RouteRules_Prepare(bool allowUnsupported, int* count);
bool RouteRules_CommitPlan(XAdminDynamicRoutePlan plan, int count);
bool RouteRules_Commit(xvalue* reply, bool ok, bool allowUnsupported);

#endif
