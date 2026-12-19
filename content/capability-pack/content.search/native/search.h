#ifndef XADMIN_NATIVE_SEARCH_H
#define XADMIN_NATIVE_SEARCH_H

#include "content_pack.h"

bool Search_Configure(const xvalue* options);
bool Search_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void Search_Stop(void);
const char* Search_AfterWrite(sqlite3* db, const ContentMutation* mutation);
/* Synchronize after an explicit SQL edit of a searchable field. */
bool Search_SyncItem(sqlite3* db, int64 id);

void Search_Suggest(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Search_PublicQuery(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Search_AdminQuery(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Search_Rebuild(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Search_Stats(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Search_Page(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

#endif
