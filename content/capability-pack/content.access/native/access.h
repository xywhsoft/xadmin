#ifndef XADMIN_CONTENT_ACCESS_H
#define XADMIN_CONTENT_ACCESS_H

#include "content_pack.h"

typedef struct AccessReader {
	const xvalue* paid;
	int64 memberId;
	int64 level;
	int64 groupId;
	int64 lastPasswordTarget;
	bool member;
	bool paidAll;
	bool batch, scanned, fallback;
	xvalue* owned;
	bool lastPasswordAllowed;
	char group[32];
	char password[514];
} AccessReader;

#define ACCESS_ACTIVE_RULE "status=1 AND delete_time=0"

#ifdef XADMIN_CAP_CONTENT_CATEGORY
/* A direct rule wins. Walk the indexed parent chain only where a category rule can apply. */
#define ACCESS_RULE_TARGET "coalesce((SELECT direct_rule.content_id FROM content_access_rule direct_rule " \
	"WHERE direct_rule.content_id=content_item.id AND direct_rule.status=1 AND direct_rule.delete_time=0)," \
	"CASE WHEN content_item.category_id>0 AND EXISTS(SELECT 1 FROM content_access_rule " \
	"WHERE content_id<0 AND " ACCESS_ACTIVE_RULE ") THEN (" \
	"WITH RECURSIVE ancestors(id,depth) AS (SELECT content_item.category_id,1 UNION ALL " \
	"SELECT c.parent_id,a.depth+1 FROM ancestors a JOIN content_category c ON c.id=a.id " \
	"WHERE a.depth<64 AND c.delete_time=0 AND c.parent_id>0) " \
	"SELECT r.content_id FROM ancestors a JOIN content_access_rule r ON r.content_id=-a.id " \
	"WHERE r.status=1 AND r.delete_time=0 ORDER BY a.depth LIMIT 1) END)"
#else
#define ACCESS_RULE_TARGET "content_item.id"
#endif

#define ACCESS_PUBLIC_SQL(reader) " AND coalesce((SELECT content_access_allowed(" reader ",content_item.id,r.content_id," \
	"r.access_mode,r.required_read_level,r.member_group_ids,r.password_hash) FROM content_access_rule r " \
	"WHERE r.status=1 AND r.delete_time=0 AND r.content_id=" ACCESS_RULE_TARGET "),1)"

bool Access_Configure(const xvalue* options);
bool Access_Prepare(sqlite3* db);
bool Access_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void Access_Stop(void);
void Access_InitReader(AccessReader* reader, XS_RequestObject request, xvalue* session);
void Access_Batch(AccessReader* reader, bool begin);
bool Access_Describe(xvalue* item, AccessReader* reader);

void Access_Orders(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Access_Checkout(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Access_Purchase(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Access_Check(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Access_List(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Access_Stats(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Access_Save(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Access_Delete(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Access_View(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

#endif
