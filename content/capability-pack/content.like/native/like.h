#ifndef XADMIN_NATIVE_LIKE_H
#define XADMIN_NATIVE_LIKE_H

#include "content_pack.h"

#define LIKE_COUNT_SQL "coalesce((SELECT like_count FROM like_counter WHERE content_id=content_item.id),0)"

bool Like_Configure(const xvalue* options);
bool Like_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void Like_Stop(void);
bool Like_DetailData(xvalue* page, XS_RequestObject req, xvalue* session);

void Like_Status(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Like_Create(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Like_Cancel(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Like_ListRecords(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Like_ListCounters(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Like_Stats(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Like_SetStatus(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Like_Page(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

#endif
