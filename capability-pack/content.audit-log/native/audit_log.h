#ifndef XADMIN_NATIVE_AUDIT_LOG_H
#define XADMIN_NATIVE_AUDIT_LOG_H

#include "content_pack.h"

bool AuditLog_Configure(const xvalue* options);
bool AuditLog_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void AuditLog_Stop(void);
const char* AuditLog_AfterWrite(sqlite3* db, const ContentMutation* mutation);

/* Package actions can record an entry on the current private DB transaction. */
bool AuditLog_Record(const char* target, int64 id, const char* action, const char* summary, const char* detail,
	XS_RequestObject request, xvalue* session);

void AuditLog_List(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void AuditLog_Detail(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void AuditLog_Stats(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void AuditLog_Cleanup(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void AuditLog_Page(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

#endif
