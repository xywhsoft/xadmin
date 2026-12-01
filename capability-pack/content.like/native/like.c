#include "like.h"
#include "pack_http.h"

enum LikeStatement { LIKE_STATUS, LIKE_FIND_ACTOR, LIKE_FIND_ID, LIKE_INSERT, LIKE_UPDATE, LIKE_INCREMENT, LIKE_DECREMENT,
	LIKE_RECORDS, LIKE_CONTENT_RECORDS, LIKE_COUNTERS, LIKE_TOTALS, LIKE_RECORD_TOTALS, LIKE_STATEMENT_COUNT };
enum LikeDedup { LIKE_BY_IP, LIKE_BY_MEMBER, LIKE_BY_COOKIE };

#define LIKE_RECORD_COLUMNS "SELECT id,content_id,actor_id,actor_key,ip,status,create_time,update_time FROM like_record"

static const char* const LikeSql[LIKE_STATEMENT_COUNT] = {
	[LIKE_STATUS] = "SELECT coalesce((SELECT like_count FROM like_counter WHERE content_id=?1),0),"
		"coalesce((SELECT status FROM like_record WHERE content_id=?1 AND actor_key=?2),0)",
	[LIKE_FIND_ACTOR] = "SELECT id,content_id,status FROM like_record WHERE content_id=?1 AND actor_key=?2",
	[LIKE_FIND_ID] = "SELECT id,content_id,status FROM like_record WHERE id=?1",
	[LIKE_INSERT] = "INSERT INTO like_record(content_id,actor_id,actor_key,ip,status,create_time,update_time) VALUES(?1,?2,?3,?4,1,?5,?5)",
	[LIKE_UPDATE] = "UPDATE like_record SET status=?2,update_time=?3 WHERE id=?1",
	[LIKE_INCREMENT] = "INSERT INTO like_counter(content_id,like_count,update_time) VALUES(?1,1,?2) "
		"ON CONFLICT(content_id) DO UPDATE SET like_count=like_count+1,update_time=excluded.update_time",
	[LIKE_DECREMENT] = "UPDATE like_counter SET like_count=like_count-1,update_time=?2 WHERE content_id=?1 AND like_count>0",
	[LIKE_RECORDS] = LIKE_RECORD_COLUMNS " ORDER BY update_time DESC,id DESC LIMIT ?1",
	[LIKE_CONTENT_RECORDS] = LIKE_RECORD_COLUMNS " WHERE content_id=?2 ORDER BY update_time DESC,id DESC LIMIT ?1",
	[LIKE_COUNTERS] = "SELECT id,content_id,like_count,update_time FROM like_counter ORDER BY like_count DESC,update_time DESC,id DESC LIMIT ?1",
	[LIKE_TOTALS] = "SELECT count(*),coalesce(sum(like_count),0),coalesce(max(like_count),0),coalesce(max(update_time),0) FROM like_counter",
	[LIKE_RECORD_TOTALS] = "SELECT count(*),coalesce(sum(status=1),0),coalesce(sum(status=0),0) FROM like_record"
};

static struct {
	sqlite3* db;
	sqlite3_stmt* stmt[LIKE_STATEMENT_COUNT];
	char* api;
	char* visitorStorageKey;
	enum LikeDedup dedup;
	int maxAdmin, maxBody;
	bool allowGuest;
} Likes;

extern const char LikeWorkbench[];

bool Like_Configure(const xvalue* options)
{
	const char* dedup = ValueText(options, "dedup");
	Likes.dedup = dedup && !strcmp(dedup, "member") ? LIKE_BY_MEMBER : dedup && !strcmp(dedup, "cookie") ? LIKE_BY_COOKIE : LIKE_BY_IP;
	Likes.allowGuest = ValueBool(options, "allowGuest");
	Likes.maxAdmin = Pack_Limit(ValueInt(options, "maxAdminListRows"), 100, 1000);
	Likes.maxBody = Pack_Limit(ValueInt(options, "maxRequestBytes"), 8192, 65536);
	return true;
}

bool Like_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	Likes.db = db;
	for (size_t i = 0; i < LIKE_STATEMENT_COUNT; i++) {
		Likes.stmt[i] = XP_SQL(db, LikeSql[i]);
		if (!Likes.stmt[i]) return false;
	}
	Likes.api = xrtFormat("/api/plugin/%s/like", xid);
	Likes.visitorStorageKey = xrtFormat("managed_public_visitor_%s", xid);
	char* url = xrtFormat("/admin/view/plugin/%s/pack/content_like", xid);
	XAdminMenuDecl menu = {.key = "content.like", .parent_id = Content_PackMenuParent(), .title = "点赞管理",
		.type = 1, .open_type = "_component", .href = url, .sort = 600, .visible = true};
	bool ok = Likes.api && Likes.visitorStorageKey && url && XAdmin_RegisterMenu(handle, &menu, NULL, NULL) == 0;
	xrtFree(url);
	return ok;
}

void Like_Stop(void)
{
	for (size_t i = 0; i < LIKE_STATEMENT_COUNT; i++) sqlite3_finalize(Likes.stmt[i]);
	xrtFree(Likes.api);
	xrtFree(Likes.visitorStorageKey);
	memset(&Likes, 0, sizeof(Likes));
}

static int64 Like_Member(const xvalue* session)
{
	int64 id = ValueInt(session, "memberID");
	if (id <= 0) id = ValueInt(session, "memberId");
	return id > 0 ? id : ValueInt(session, "id");
}

bool Like_DetailData(xvalue* page, XS_RequestObject req, xvalue* session)
{
	(void)req;
	return ValueSetText(page, "likeApi", Likes.api) && ValueSetText(page, "likeVisitorStorageKey", Likes.visitorStorageKey) &&
		ValueSetBool(page, "allowLike", Likes.allowGuest || Like_Member(session) > 0);
}

static const char* Like_CookieKey(XS_RequestObject req, const xvalue* body, char text[130])
{
	if (body) {
		const char* key = ValueText(body, "cookieKey");
		if (key && *key) return XP_Text(body, "cookieKey", 128);
		key = ValueText(body, "actorKey");
		return key && *key ? XP_Text(body, "actorKey", 128) : "anonymous";
	}
	if (xsReqQueryValue(req, "cookieKey", text, 130) <= 0 && xsReqQueryValue(req, "actorKey", text, 130) <= 0) return "anonymous";
	return text;
}

static const char* Like_ActorKey(XS_RequestObject req, const xvalue* body, const char* member, char cookie[130])
{
	if (Likes.dedup == LIKE_BY_MEMBER) return *member ? member : "anonymous";
	if (Likes.dedup == LIKE_BY_COOKIE) return Like_CookieKey(req, body, cookie);
	const char* ip = XAdmin_ReqRemote(req);
	return ip && *ip ? ip : "anonymous";
}

void Like_Status(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 id = Pack_Query(req, "contentId", 0), memberId = Like_Member(session);
	if (id <= 0 || !Content_CanReadPublic(id, req, session)) {
		Pack_Reply(resp, 200, NULL, false, id <= 0 ? "missing contentId" : "content item not found");
		return;
	}
	char member[32] = {0}, cookie[130];
	if (memberId > 0) snprintf(member, sizeof(member), "%lld", (long long)memberId);
	const char* key = Like_ActorKey(req, NULL, member, cookie);
	if (!Pack_MetricKey(key)) { Pack_Reply(resp, 200, NULL, false, "actor key is invalid"); return; }
	sqlite3_stmt* stmt = Likes.stmt[LIKE_STATUS];
	xvalue* result = ValueObject();
	bool ok = result && Pack_BindInt(stmt, 1, id) && Pack_BindText(stmt, 2, key) && sqlite3_step(stmt) == SQLITE_ROW &&
		ValueSetInt(result, "contentId", id) && ValueSetInt(result, "likeCount", sqlite3_column_int64(stmt, 0)) &&
		ValueSetBool(result, "liked", (Likes.allowGuest || memberId > 0) && sqlite3_column_int(stmt, 1) == 1);
	Pack_Reset(stmt);
	Pack_Reply(resp, ok ? 200 : 500, result, ok, ok ? "ok" : "could not read like status");
}

typedef struct LikeRow { int64 id, content; int status; } LikeRow;

static bool Like_Find(enum LikeStatement kind, int64 id, const char* key, LikeRow* row)
{
	sqlite3_stmt* stmt = Likes.stmt[kind];
	int rc = Pack_BindInt(stmt, 1, id) && (!key || Pack_BindText(stmt, 2, key)) ? sqlite3_step(stmt) : SQLITE_ERROR;
	if (rc == SQLITE_ROW) *row = (LikeRow){sqlite3_column_int64(stmt, 0), sqlite3_column_int64(stmt, 1), sqlite3_column_int(stmt, 2)};
	Pack_Reset(stmt);
	return rc == SQLITE_ROW || rc == SQLITE_DONE;
}

static bool Like_SetRecord(LikeRow row, bool liked, const char* key, const char* member, const char* ip)
{
	int64 now = xrtNow();
	sqlite3_stmt* stmt = Likes.stmt[row.id ? LIKE_UPDATE : LIKE_INSERT];
	bool bound = row.id ? Pack_BindInt(stmt, 1, row.id) && Pack_BindInt(stmt, 2, liked) && Pack_BindInt(stmt, 3, now) :
		Pack_BindInt(stmt, 1, row.content) && Pack_BindText(stmt, 2, member) && Pack_BindText(stmt, 3, key) &&
		Pack_BindText(stmt, 4, ip) && Pack_BindInt(stmt, 5, now);
	if (!Pack_Done(stmt, bound) || sqlite3_changes(Likes.db) != 1) return false;
	if ((row.status == 1) == liked) return true;
	stmt = Likes.stmt[liked ? LIKE_INCREMENT : LIKE_DECREMENT];
	return Pack_Done(stmt, Pack_BindInt(stmt, 1, row.content) && Pack_BindInt(stmt, 2, now)) && sqlite3_changes(Likes.db) == 1;
}

static void Like_Update(XS_RequestObject req, XS_ResponseObject resp, xvalue* session, bool liked)
{
	xvalue* body = Pack_Body(req, resp, Likes.maxBody, "like request body is too large");
	if (!body) return;
	int64 id = ValueInt(body, "contentId"), memberId = Like_Member(session);
	char member[32] = {0}, cookie[130];
	if (memberId > 0) snprintf(member, sizeof(member), "%lld", (long long)memberId);
	const char* key = Like_ActorKey(req, body, member, cookie);
	const char* message = id <= 0 ? "missing contentId" : !Likes.allowGuest && memberId <= 0 ? "guest likes are disabled" :
		!Pack_MetricKey(key) ? "actor key is invalid" : NULL;
	bool changed = false;
	if (!message && !Pack_Exec(Likes.db, "BEGIN IMMEDIATE")) message = "like save failed";
	if (!message) {
		LikeRow row = {.content = id};
		bool readable = Content_CanReadPublic(id, req, session);
		bool ok = readable && Like_Find(LIKE_FIND_ACTOR, id, key, &row);
		changed = ok && ((row.status == 1) != liked);
		ok = ok && (!changed || Like_SetRecord(row, liked, key, member, XAdmin_ReqRemote(req)));
		if (!Pack_Commit(Likes.db, ok)) message = readable ? "like save failed" : "content item not found";
	}
	xrtValueRelease(body);
	xvalue* result = message ? NULL : ValueObject();
	bool ok = result && ValueSetInt(result, "contentId", id) && ValueSetBool(result, "liked", liked) &&
		(liked || ValueSetBool(result, "changed", changed));
	Pack_Reply(resp, ok || message ? 200 : 500, result, ok, message ? message : ok ? (liked ? "liked" : "cancelled") : "could not build response");
}

void Like_Create(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{ (void)s; (void)h; Like_Update(req, resp, session, true); }

void Like_Cancel(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{ (void)s; (void)h; Like_Update(req, resp, session, false); }

void Like_SetStatus(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)s; (void)h; (void)session;
	xvalue* body = Pack_Body(req, resp, Likes.maxBody, "like request body is too large");
	if (!body) return;
	int64 id = ValueInt(body, "id");
	bool liked = ValueInt(body, "status") != 0;
	xrtValueRelease(body);
	const char* message = id <= 0 ? "missing id" : NULL;
	if (!message && !Pack_Exec(Likes.db, "BEGIN IMMEDIATE")) message = "like save failed";
	if (!message) {
		LikeRow row = {0};
		bool found = Like_Find(LIKE_FIND_ID, id, NULL, &row) && row.id > 0;
		bool ok = found && (row.status == (int)liked || Like_SetRecord(row, liked, NULL, NULL, NULL));
		if (!Pack_Commit(Likes.db, ok)) message = found ? "like counter save failed" : "like record not found";
	}
	Pack_Reply(resp, 200, NULL, !message, message ? message : "ok");
}

static void Like_List(XS_RequestObject req, XS_ResponseObject resp, bool records)
{
	static const char* const recordNames[] = {"id", "contentId", "actorId", "actorKey", "ip", "status", "createTime", "updateTime"};
	static const char* const counterNames[] = {"id", "contentId", "likeCount", "updateTime"};
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 id = records ? Pack_Query(req, "contentId", 0) : 0;
	int limit = Pack_Limit(Pack_Query(req, "limit", records ? 50 : Likes.maxAdmin), Likes.maxAdmin, Likes.maxAdmin);
	sqlite3_stmt* stmt = Likes.stmt[records ? id > 0 ? LIKE_CONTENT_RECORDS : LIKE_RECORDS : LIKE_COUNTERS];
	xvalue* result = ValueObject(), *rows = ValueArray();
	bool ok = result && rows && Pack_BindInt(stmt, 1, limit) && (id <= 0 || Pack_BindInt(stmt, 2, id)) &&
		(records ? Pack_ReadRows(stmt, rows, recordNames, sizeof(recordNames) / sizeof(*recordNames), (1u << 2) | (1u << 3) | (1u << 4)) :
			Pack_ReadRows(stmt, rows, counterNames, sizeof(counterNames) / sizeof(*counterNames), 0)) &&
		ValueSetInt(result, "limit", limit) && ValueSetInt(result, "maxAdminListRows", Likes.maxAdmin) && ValueSetRef(result, "data", rows);
	Pack_Reset(stmt);
	xrtValueRelease(rows);
	Pack_Reply(resp, ok ? 200 : 500, result, ok, ok ? "ok" : "could not read likes");
}

void Like_ListRecords(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{ (void)s; (void)h; (void)session; Like_List(req, resp, true); }

void Like_ListCounters(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{ (void)s; (void)h; (void)session; Like_List(req, resp, false); }

void Like_Stats(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)s; (void)h; (void)session;
	static const char* const totals[] = {"contentCount", "totalLikes", "maxLikes", "lastUpdateTime"};
	static const char* const records[] = {"recordCount", "activeRecordCount", "cancelledRecordCount"};
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	xvalue* result = ValueObject(), *data = ValueObject();
	sqlite3_stmt* a = Likes.stmt[LIKE_TOTALS], *b = Likes.stmt[LIKE_RECORD_TOTALS];
	bool ok = result && data && sqlite3_step(a) == SQLITE_ROW && Pack_ReadColumns(data, a, totals, 4, 0) &&
		Pack_SetTime(data, "lastUpdateTimeText", sqlite3_column_int64(a, 3)) && sqlite3_step(b) == SQLITE_ROW &&
		Pack_ReadColumns(data, b, records, 3, 0) && ValueSetRef(result, "data", data);
	Pack_Reset(b);
	Pack_Reset(a);
	xrtValueRelease(data);
	Pack_Reply(resp, ok ? 200 : 500, result, ok, ok ? "ok" : "could not read like statistics");
}

void Like_Page(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)s; (void)h; (void)session;
	if (Pack_Method(req, resp, XHTTP_METHOD_GET)) xsHttpReplyAuto(resp, 200,
		"Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\n", LikeWorkbench, strlen(LikeWorkbench));
}
