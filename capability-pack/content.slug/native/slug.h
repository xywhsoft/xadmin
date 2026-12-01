#ifndef XADMIN_NATIVE_SLUG_H
#define XADMIN_NATIVE_SLUG_H

#include "content_pack.h"

const char* Slug_RoutePrefix(void);

bool Slug_Configure(const xvalue* options);
bool Slug_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void Slug_Stop(void);
const char* Slug_BeforeWrite(sqlite3* db, const ContentMutation* mutation);
const char* Slug_AfterWrite(sqlite3* db, const ContentMutation* mutation);
char* Slug_PublicUrl(const char* slug);

void Slug_Resolve(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Slug_Check(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Slug_Preview(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Slug_History(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Slug_Repair(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Slug_Workbench(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

#endif
