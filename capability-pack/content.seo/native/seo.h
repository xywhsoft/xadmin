#ifndef XADMIN_NATIVE_SEO_H
#define XADMIN_NATIVE_SEO_H

#include "content_pack.h"

#define SEO_JOIN_SQL " LEFT JOIN content_seo_meta AS seo ON seo.content_id=content_item.id AND seo.status=1 AND seo.delete_time=0"
#define SEO_PROJECTION_SQL "seo.seo_title,seo.seo_keywords,seo.seo_description,seo.canonical"

bool Seo_Configure(const xvalue* options);
bool Seo_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void Seo_Stop(void);
const char* Seo_AfterWrite(sqlite3* db, const ContentMutation* mutation);
bool Seo_ReadMeta(xvalue* item, sqlite3_stmt* stmt, int offset);
bool Seo_CategoryFields(xvalue* category);
bool Seo_DetailPage(xvalue* page, XS_RequestObject request, xvalue* session);

void Seo_PublicMeta(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Seo_AdminList(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Seo_Save(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Seo_Delete(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Seo_Workbench(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

#endif
