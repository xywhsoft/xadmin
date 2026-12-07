#ifndef XADMIN_NATIVE_SITEMAP_H
#define XADMIN_NATIVE_SITEMAP_H

#include "content_pack.h"

bool Sitemap_Configure(const xvalue* options);
bool Sitemap_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void Sitemap_Stop(void);
const char* Sitemap_AfterWrite(sqlite3* db, const ContentMutation* mutation);
/* Package operations that write directly on the content transaction. */
bool Sitemap_SyncItem(sqlite3* db, int64 id, bool removed);
bool Sitemap_Invalidate(sqlite3* db, const char* reason);

void Sitemap_Xml(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Sitemap_Index(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Sitemap_Rss(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Sitemap_Robots(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Sitemap_Entries(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Sitemap_RefreshPlan(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Sitemap_Refresh(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Sitemap_Stats(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Sitemap_Page(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

#endif
