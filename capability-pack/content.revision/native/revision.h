#ifndef XADMIN_CONTENT_REVISION_H
#define XADMIN_CONTENT_REVISION_H

#include "content_pack.h"

bool Revision_Configure(const xvalue* config);
bool Revision_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void Revision_Stop(void);
const char* Revision_AfterWrite(sqlite3* db, const ContentMutation* mutation);

void Revision_List(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Revision_Detail(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Revision_Diff(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Revision_RestorePreview(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Revision_Restore(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Revision_Stats(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Revision_Page(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

extern const char RevisionWorkbench[];

#endif
