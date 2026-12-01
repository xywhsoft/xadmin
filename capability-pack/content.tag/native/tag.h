#ifndef XADMIN_NATIVE_TAG_H
#define XADMIN_NATIVE_TAG_H

#include "content_pack.h"

#define TAG_PROJECTION_SQL "(SELECT json_object('tagIds',json_group_array(id),'tagNames',json_group_array(name)," \
	"'tagNamesText',coalesce(group_concat(name,', '),'')) FROM (SELECT t.id,t.name FROM content_tag r " \
	"JOIN tag t ON t.id=r.tag_id WHERE r.content_id=content_item.id AND t.delete_time=0 " \
	"ORDER BY r.sort,r.tag_id LIMIT " TAG_DETAIL_LIMIT_SQL "))"

#define TAG_FILTER_SQL(id) " AND (" id "<=0 OR EXISTS(SELECT 1 FROM content_tag r JOIN tag t ON t.id=r.tag_id " \
	"WHERE r.content_id=content_item.id AND r.tag_id=" id " AND t.delete_time=0 AND t.status=1))"

bool Tag_Configure(const xvalue*);
bool Tag_Start(sqlite3*, XAdminPluginHandle, const char*);
void Tag_Stop(void);
const char* Tag_AfterWrite(sqlite3*, const ContentMutation*);
bool Tag_IndexData(xvalue*);
void Tag_List(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Tag_AdminList(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Tag_Detail(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Tag_Contents(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Tag_Links(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Tag_Stats(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Tag_Save(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Tag_Delete(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Tag_Unbind(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Tag_BindContent(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Tag_Merge(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Tag_Batch(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Tag_Page(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

#endif
