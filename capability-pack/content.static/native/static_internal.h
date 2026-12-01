#ifndef XADMIN_CONTENT_STATIC_INTERNAL_H
#define XADMIN_CONTENT_STATIC_INTERNAL_H

#include "static_pack.h"
#include "static_publish.h"
#include "static_paths.h"
#include "pack_http.h"

extern StaticPublisher StaticPack;

bool StaticPack_Audit(const char* target, int64 id, const char* action, const char* summary,
	XS_RequestObject request, xvalue* session);
bool StaticPack_Authorized(XS_ResponseObject resp, xvalue* session, const char* grant);
bool StaticRules_Start(sqlite3* db);
void StaticRules_Stop(void);
bool StaticRules_Snapshots(int* count);
bool StaticRules_Collect(xvalue* rows, int limit, int64 status, const char* pattern);
bool StaticJobs_Start(sqlite3* db);
void StaticJobs_Stop(void);

#endif
