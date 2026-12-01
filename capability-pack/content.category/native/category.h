#ifndef XADMIN_NATIVE_CATEGORY_H
#define XADMIN_NATIVE_CATEGORY_H

#include "content_pack.h"

bool Category_Configure(const xvalue* options);
bool Category_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void Category_Stop(void);
bool Category_IndexData(xvalue* page);
const char* Category_BeforeWrite(sqlite3* db, const ContentMutation* mutation);
const char* Category_AfterWrite(sqlite3* db, const ContentMutation* mutation);

void Category_AdminList(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Category_AdminGet(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Category_PublicList(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Category_PublicDetail(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Category_Contents(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Category_Save(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Category_Delete(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Category_Sort(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Category_BindStatus(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Category_BindBackfill(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

#endif
