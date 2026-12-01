#ifndef XADMIN_NATIVE_RELATED_H
#define XADMIN_NATIVE_RELATED_H

#include "content_pack.h"

bool Related_Configure(const xvalue* options);
bool Related_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void Related_Stop(void);
const char* Related_BeforeWrite(sqlite3* db, const ContentMutation* mutation);
const char* Related_AfterWrite(sqlite3* db, const ContentMutation* mutation);
bool Related_DetailFields(xvalue* item, XS_RequestObject req, xvalue* session, bool admin);

void Related_PublicList(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Related_AdminList(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Related_Stats(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Related_Save(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Related_Delete(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Related_Rebuild(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Related_Preview(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Related_Page(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

#endif
