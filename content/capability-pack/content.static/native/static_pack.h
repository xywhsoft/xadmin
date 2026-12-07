#ifndef XADMIN_CONTENT_STATIC_PACK_H
#define XADMIN_CONTENT_STATIC_PACK_H

#include "content_pack.h"

#ifdef XADMIN_CAP_CONTENT_ACCESS
bool StaticPack_QueueAccess(sqlite3* db, int64 target);
#endif

bool StaticPack_Configure(const xvalue* config);
bool StaticPack_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void StaticPack_Ready(void);
void StaticPack_Stop(void);
const char* StaticPack_AfterWrite(sqlite3* db, const ContentMutation* mutation);
void StaticPack_AfterCommit(sqlite3* db, const ContentMutation* mutation);

void StaticPack_Page(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void StaticPack_Generate(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void StaticPack_PublicGenerate(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void StaticPack_PublicPreview(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void StaticRules_List(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void StaticRules_Save(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void StaticRules_Delete(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void StaticRules_Preview(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void StaticJobs_List(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void StaticJobs_Detail(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void StaticJobs_Retry(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void StaticJobs_RetryFailed(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void StaticJobs_Artifacts(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void StaticJobs_Clean(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void StaticJobs_Stats(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

extern const char StaticWorkbench[];
#endif
