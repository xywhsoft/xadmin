#ifndef XADMIN_NATIVE_TOPIC_H
#define XADMIN_NATIVE_TOPIC_H

#include "content_pack.h"

#define TOPIC_PROJECTION_SQL "(SELECT json_object('topicIds',json_group_array(id),'topicTitles',json_group_array(title)," \
	"'topicTitlesText',coalesce(group_concat(title,', '),'')) FROM (SELECT t.id,t.title FROM topic_content r " \
	"JOIN topic t ON t.id=r.topic_id WHERE r.content_id=content_item.id AND t.delete_time=0 " \
	"ORDER BY r.sort,r.topic_id LIMIT " TOPIC_DETAIL_LIMIT_SQL "))"

#define TOPIC_FILTER_SQL(id) " AND (" id "<=0 OR EXISTS(SELECT 1 FROM topic_content r JOIN topic t ON t.id=r.topic_id " \
	"WHERE r.content_id=content_item.id AND r.topic_id=" id " AND t.delete_time=0 AND t.status=1))"

bool Topic_Configure(const xvalue*);
bool Topic_Start(sqlite3*, XAdminPluginHandle, const char*);
void Topic_Stop(void);
const char* Topic_AfterWrite(sqlite3*, const ContentMutation*);
bool Topic_IndexData(xvalue*);
void Topic_List(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Topic_AdminList(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Topic_Detail(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Topic_Contents(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Topic_Links(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Topic_Stats(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Topic_Save(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Topic_Delete(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Topic_Unbind(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Topic_BindContent(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Topic_BindTerm(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Topic_Sort(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Topic_Batch(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Topic_Page(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

#endif
