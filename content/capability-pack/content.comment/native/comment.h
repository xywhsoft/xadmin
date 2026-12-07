#ifndef XADMIN_NATIVE_COMMENT_H
#define XADMIN_NATIVE_COMMENT_H

#include "content_pack.h"

#define COMMENT_COUNT_SQL "coalesce((SELECT comment_count FROM comment_thread WHERE content_id=content_item.id),0)"
#define COMMENT_VISIBLE_COUNT_SQL "coalesce((SELECT visible_count FROM comment_thread WHERE content_id=content_item.id),0)"

bool Comment_Configure(const xvalue* options);
bool Comment_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void Comment_Stop(void);
bool Comment_DetailData(xvalue* page, XS_RequestObject req, xvalue* session);

void Comment_List(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Comment_Count(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Comment_Create(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Comment_Hide(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Comment_Status(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Comment_Batch(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Comment_Delete(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Comment_HideAdmin(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Comment_Queue(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Comment_Stats(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Comment_AuditRows(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Comment_Notifications(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Comment_AdminPage(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

#endif
