#ifndef XADMIN_CONTENT_MEDIA_H
#define XADMIN_CONTENT_MEDIA_H

#include "content_pack.h"

#define MEDIA_HAS_REFS_SQL "EXISTS(SELECT 1 FROM content_media_ref WHERE content_id=content_item.id)"
bool Media_Configure(const xvalue* config);
bool Media_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void Media_Stop(void);
const char* Media_PrepareWrite(sqlite3* db, ContentMutation* change);
const char* Media_AfterWrite(sqlite3* db, const ContentMutation* change);
bool Media_ReadProjection(xvalue* item, sqlite3_stmt* row, int offset, bool admin);

void Media_Health(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Media_List(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Media_Detail(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Media_AdminList(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Media_RefList(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Media_Save(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Media_Delete(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Media_Batch(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Media_Page(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

extern const char MediaWorkbench[];

#endif
