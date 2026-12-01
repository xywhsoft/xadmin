#ifndef XADMIN_NATIVE_REDIRECT_H
#define XADMIN_NATIVE_REDIRECT_H

#include "content_pack.h"

bool Redirect_Configure(const xvalue* options);
bool Redirect_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void Redirect_Stop(void);
bool Redirect_SlugChanged(int64 id, const char* source, const char* target);
bool Redirect_TryMissingDetail(const char* key, XS_RequestObject req, XS_ResponseObject resp, xvalue* session);

void Redirect_Resolve(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Redirect_List(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Redirect_Save(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Redirect_Import(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Redirect_Delete(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Redirect_Workbench(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

#endif
