#ifndef XADMIN_NATIVE_VIEW_STAT_H
#define XADMIN_NATIVE_VIEW_STAT_H

#include "content_pack.h"

#define VIEW_COUNT_SQL "coalesce((SELECT view_count FROM view_counter WHERE content_id=content_item.id),0)"
#define VIEW_UNIQUE_COUNT_SQL "coalesce((SELECT unique_view_count FROM view_counter WHERE content_id=content_item.id),0)"

bool View_Configure(const xvalue* options);
bool View_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void View_Stop(void);
bool View_DetailData(xvalue* page, XS_RequestObject req, xvalue* session);

void View_Record(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void View_Status(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void View_Rank(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void View_Counters(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void View_Logs(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void View_Daily(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void View_Stats(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void View_Aggregate(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void View_Clean(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void View_Page(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

#endif
