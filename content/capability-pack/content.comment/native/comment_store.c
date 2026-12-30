#include "comment_internal.h"

#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
#include "packs/content.audit-log/native/audit_log.h"
#endif

/* Use the time indexes for the latest rows. For sparse filters, scan once
 * instead of doing a table lookup for every entry of the time index. */
#define COMMENT_AUDIT_QUERY(filter) "SELECT id,comment_id,action,operator_id,note,create_time FROM comment_audit_log " \
	filter " ORDER BY create_time DESC,id DESC LIMIT ?3"
#define COMMENT_NOTIFY_QUERY(filter) "SELECT id,comment_id,content_id,event,target_type,target_id,title,body,status,create_time,read_time " \
	"FROM comment_notification " filter " ORDER BY create_time DESC,id DESC LIMIT ?5"

static const char* const CommentSql[COMMENT_STATEMENT_COUNT] = {
	[COMMENT_READ_LIST] = "SELECT id,content_id,parent_id,author_name,body,status,create_time FROM comment_item INDEXED BY idx_comment_public_order "
		"WHERE content_id=?1 AND status=1 AND delete_time=0 ORDER BY create_time,id LIMIT ?2",
	[COMMENT_READ_COUNTS] = "SELECT comment_count,visible_count FROM comment_thread WHERE content_id=?1",
	[COMMENT_CREATE_THREAD] = "INSERT OR IGNORE INTO comment_thread(content_id,create_time,update_time) VALUES(?1,?2,?2)",
	[COMMENT_READ_THREAD] = "SELECT id FROM comment_thread WHERE content_id=?1",
	[COMMENT_READ_PARENT] = "SELECT parent_id,status FROM comment_item WHERE id=?1 AND content_id=?2 AND delete_time=0",
	[COMMENT_DUPLICATE] = "SELECT 1 FROM comment_item WHERE content_id=?1 AND create_time>=?2 AND delete_time=0 "
		"AND author_name=?3 AND body=?4 LIMIT 1",
	[COMMENT_IP_LIMIT] = "SELECT count(*) FROM (SELECT 1 FROM comment_item WHERE ip=?1 AND create_time>=?2 AND delete_time=0 LIMIT ?3)",
	[COMMENT_INSERT] = "INSERT INTO comment_item(content_id,thread_id,parent_id,author_name,author_id,body,ip,user_agent,status,"
		"create_time,update_time,hide_token_hash) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?10,?11)",
	[COMMENT_ADD_COUNTS] = "UPDATE comment_thread SET comment_count=comment_count+?2,visible_count=visible_count+?3,update_time=?4 "
		"WHERE content_id=?1 AND comment_count+?2>=0 AND visible_count+?3 BETWEEN 0 AND comment_count+?2",
	[COMMENT_FIND] = "SELECT content_id,status,author_id,hide_token_hash FROM comment_item WHERE id=?1 AND delete_time=0",
	[COMMENT_SET_STATUS] = "UPDATE comment_item SET status=?3,update_time=?2 WHERE id=?1 AND delete_time=0",
	[COMMENT_SET_DELETED] = "UPDATE comment_item SET delete_time=?2,update_time=?2 WHERE id=?1 AND delete_time=0",
	[COMMENT_AUDIT] = "INSERT INTO comment_audit_log(comment_id,action,operator_id,note,create_time) VALUES(?1,?2,?3,?4,?5)",
	[COMMENT_NOTIFY] = "INSERT INTO comment_notification(comment_id,content_id,event,target_type,title,body,create_time) "
		"VALUES(?1,?2,?3,'admin',?4,?5,?6)",
	[COMMENT_QUEUE_ROWS] = "SELECT c.id,c.content_id,coalesce(i.title,''),c.thread_id,c.parent_id,c.author_name,c.body,c.ip,c.user_agent,"
		"c.status,c.create_time,c.update_time,(SELECT count(*) FROM comment_audit_log WHERE comment_id=c.id),"
		"coalesce((SELECT max(create_time) FROM comment_audit_log WHERE comment_id=c.id),0) FROM comment_item c "
		"LEFT JOIN content_item i ON i.id=c.content_id WHERE c.status=0 AND c.delete_time=0 "
		"AND (?1<=0 OR c.content_id=?1) AND (?2='' OR c.author_name=?2) AND (?3='' OR c.body LIKE '%'||?3||'%') "
		"AND (?4='' OR c.ip LIKE '%'||?4||'%') ORDER BY c.create_time,c.id LIMIT ?5",
	[COMMENT_STAT_TOTALS] = "SELECT (SELECT count(*) FROM comment_item WHERE status=0 AND delete_time=0),"
		" (SELECT count(*) FROM comment_item WHERE status=1 AND delete_time=0),"
		" (SELECT count(*) FROM comment_item WHERE status=2 AND delete_time=0),"
		" (SELECT count(DISTINCT comment_id) FROM comment_audit_log WHERE action='hide'),"
		" (SELECT count(*) FROM comment_item WHERE delete_time>0),(SELECT count(*) FROM comment_item),"
		" (SELECT count(*) FROM comment_item WHERE status=0 AND delete_time=0 AND create_time>=?1)",
	[COMMENT_STAT_RISK] = "SELECT body,user_agent FROM comment_item WHERE status=0 AND delete_time=0 ORDER BY create_time,id LIMIT ?1",
	[COMMENT_AUDIT_LIST] = COMMENT_AUDIT_QUERY(""),
	[COMMENT_AUDIT_ITEM] = COMMENT_AUDIT_QUERY("WHERE comment_id=?1 AND (?2='' OR action=?2)"),
	[COMMENT_AUDIT_FILTER] = COMMENT_AUDIT_QUERY("NOT INDEXED WHERE action=?2"),
	[COMMENT_NOTIFY_LIST] = COMMENT_NOTIFY_QUERY(""),
	[COMMENT_NOTIFY_FILTER] = COMMENT_NOTIFY_QUERY("NOT INDEXED WHERE (?1=999 OR status=?1) "
		"AND (?2<=0 OR comment_id=?2) AND (?3<=0 OR content_id=?3) AND (?4='' OR event=?4)")
};
#undef COMMENT_AUDIT_QUERY
#undef COMMENT_NOTIFY_QUERY

CommentOptions CommentConfig;
sqlite3* CommentDb;
sqlite3_stmt* CommentStmt[COMMENT_STATEMENT_COUNT];
char* CommentCreatePath;

static int Comment_Clamp(const xvalue* options, const char* key, int fallback, int maximum, bool allowZero)
{
	int64 value = ValueInt(options, key);
	if (value < 0 && allowZero) return 0;
	if (value <= 0 && !allowZero) return fallback;
	return value > maximum ? maximum : (int)value;
}

static char* Comment_CopyOption(const xvalue* options, const char* key)
{
	const char* text = ValueText(options, key);
	return xrtStrDup(text ? text : "");
}

bool Comment_Configure(const xvalue* options)
{
	const char* moderation = ValueText(options, "moderation");
	CommentConfig.autoApprove = moderation && !strcmp(moderation, "auto");
	CommentConfig.publicPost = ValueBool(options, "allowPublicPost");
	CommentConfig.maxRequestBytes = Comment_Clamp(options, "maxRequestBytes", 65536, 1048576, false);
	CommentConfig.maxAuthor = Comment_Clamp(options, "maxAuthorNameLength", 80, 200, false);
	CommentConfig.maxAgent = Comment_Clamp(options, "maxUserAgentLength", 256, 1024, false);
	CommentConfig.maxBody = Comment_Clamp(options, "maxBodyLength", 5000, CommentConfig.maxRequestBytes, false);
	CommentConfig.minBody = Comment_Clamp(options, "minBodyLength", 0, 1000, true);
	CommentConfig.minSeconds = Comment_Clamp(options, "minSubmitSeconds", 0, 60, true);
	CommentConfig.maxLinks = Comment_Clamp(options, "maxLinks", 0, 50, true);
	CommentConfig.maxPublic = Comment_Clamp(options, "maxPublicRows", 500, 2000, false);
	CommentConfig.maxAdmin = Comment_Clamp(options, "maxAdminListRows", 500, 1000, false);
	CommentConfig.recentDays = Comment_Clamp(options, "moderationStatsRecentDays", 7, 365, false);
	CommentConfig.maxDepth = Comment_Clamp(options, "maxReplyDepth", 0, 20, true);
	CommentConfig.duplicateSeconds = Comment_Clamp(options, "duplicateWindowSeconds", 60, 3600, false);
	CommentConfig.ipSeconds = Comment_Clamp(options, "ipWindowSeconds", 60, 3600, false);
	CommentConfig.ipLimit = Comment_Clamp(options, "ipWindowLimit", 0, 200, true);
	CommentConfig.allowedAuthors = Comment_CopyOption(options, "allowedAuthorNames");
	CommentConfig.blockedAuthors = Comment_CopyOption(options, "blockedAuthorNames");
	CommentConfig.blockedBody = Comment_CopyOption(options, "blockedBodyPhrases");
	CommentConfig.blockedAgents = Comment_CopyOption(options, "blockedUserAgentPhrases");
	bool ok = CommentConfig.allowedAuthors && CommentConfig.blockedAuthors && CommentConfig.blockedBody && CommentConfig.blockedAgents;
	if (!ok) Comment_Stop();
	return ok;
}

bool Comment_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	CommentDb = db;
	for (size_t i = 0; i < COMMENT_STATEMENT_COUNT; i++) {
		CommentStmt[i] = XP_SQL(db, CommentSql[i]);
		if (!CommentStmt[i]) return false;
	}
	char* href = xrtFormat("/admin/view/plugin/%s/pack/content_comment", xid);
	CommentCreatePath = xrtFormat("/api/plugin/%s/comment/create", xid);
	XAdminMenuDecl menu = {.key = "content.comment", .title = "评论管理",
		.type = 1, .open_type = "_component", .href = href, .sort = 100, .visible = true};
	bool ok = href && CommentCreatePath && Content_RegisterPackMenu(handle, &menu) == 0;
	xrtFree(href);
	return ok;
}

void Comment_Stop(void)
{
	for (size_t i = 0; i < COMMENT_STATEMENT_COUNT; i++) {
		sqlite3_finalize(CommentStmt[i]);
		CommentStmt[i] = NULL;
	}
	CommentDb = NULL;
	xrtFree(CommentCreatePath);
	CommentCreatePath = NULL;
	xrtFree(CommentConfig.allowedAuthors);
	xrtFree(CommentConfig.blockedAuthors);
	xrtFree(CommentConfig.blockedBody);
	xrtFree(CommentConfig.blockedAgents);
	memset(&CommentConfig, 0, sizeof(CommentConfig));
}

bool Comment_Exec(const char* sql)
{
	return sqlite3_exec(CommentDb, sql, NULL, NULL, NULL) == SQLITE_OK;
}

bool Comment_Commit(bool ok)
{
	if (ok && Comment_Exec("COMMIT")) return true;
	Comment_Exec("ROLLBACK");
	return false;
}

bool Comment_Int(sqlite3_stmt* stmt, int index, int64 value)
{
	return sqlite3_bind_int64(stmt, index, value) == SQLITE_OK;
}

bool Comment_Text(sqlite3_stmt* stmt, int index, const char* value)
{
	return sqlite3_bind_text(stmt, index, value ? value : "", -1, SQLITE_STATIC) == SQLITE_OK;
}

void Comment_Reset(sqlite3_stmt* stmt)
{
	sqlite3_reset(stmt);
	sqlite3_clear_bindings(stmt);
}

bool Comment_Done(sqlite3_stmt* stmt, bool bound)
{
	bool ok = bound && sqlite3_step(stmt) == SQLITE_DONE;
	Comment_Reset(stmt);
	return ok;
}

int Comment_Limit(XS_RequestObject req, int max)
{
	int64 limit = Pack_Query(req, "limit", max);
	return limit > 0 && limit < max ? (int)limit : max;
}

void Comment_SendJson(XS_ResponseObject resp, int status, char* json, size_t size)
{
	xsHttpReplyAuto(resp, json ? status : 500, "Content-Type: application/json; charset=utf-8\r\nCache-Control: private, no-store\r\n",
		json ? json : "{\"result\":false}", json ? size : 0);
	xrtFree(json);
}

void Comment_Reply(XS_ResponseObject resp, int status, xvalue* result, const char* message, bool success)
{
	if (!success) { xrtValueRelease(result); result = NULL; }
	if (!result) result = ValueObject();
	bool ok = result && ValueSetBool(result, "result", success) && (!message || ValueSetText(result, "message", message));
	size_t size = 0;
	char* json = ok ? xrtJsonStringify(result, false, &size) : NULL;
	Comment_SendJson(resp, status, json, size);
	xrtValueRelease(result);
}

bool Comment_Method(XS_RequestObject req, XS_ResponseObject resp, int method)
{
	int actual = xsReqMethodID(req);
	if (actual == method || (method == XHTTP_METHOD_GET && actual == XHTTP_METHOD_HEAD)) return true;
	Comment_Reply(resp, 405, NULL, "method not allowed", false);
	return false;
}

xvalue* Comment_Body(XS_RequestObject req, XS_ResponseObject resp)
{
	if (!Comment_Method(req, resp, XHTTP_METHOD_POST)) return NULL;
	if (XAdmin_ReqBodyLen(req) > (size_t)CommentConfig.maxRequestBytes) {
		Comment_Reply(resp, 200, NULL, "comment request body is too large", false);
		return NULL;
	}
	xvalue* body = XP_Body(req, CommentConfig.maxRequestBytes);
	if (xrtValueType(body) == XVALUE_OBJECT) return body;
	xrtValueRelease(body);
	Comment_Reply(resp, 200, NULL, "invalid request body", false);
	return NULL;
}

bool Comment_Time(xvalue* row, const char* key, int64 time)
{
	int64 millis;
	char* text = time > 0 && xrtTimeToUnixMs(time, &millis) && millis >= 0 && millis <= INT64_MAX / 1000 ?
		TimeText(millis * 1000, TIME_TEXT_DATETIME) : NULL;
	return text ? ValueSetOwnedText(row, key, text) : ValueSetText(row, key, "");
}

bool Comment_Counters(int64 contentId, int total, int visible, int64 now)
{
	sqlite3_stmt* stmt = CommentStmt[COMMENT_ADD_COUNTS];
	return Comment_Done(stmt, Comment_Int(stmt, 1, contentId) && Comment_Int(stmt, 2, total) &&
		Comment_Int(stmt, 3, visible) && Comment_Int(stmt, 4, now)) && sqlite3_changes(CommentDb) == 1;
}

bool Comment_Notify(const CommentChange* change, const char* body)
{
	sqlite3_stmt* stmt = CommentStmt[COMMENT_NOTIFY];
	return Comment_Done(stmt, Comment_Int(stmt, 1, change->id) && Comment_Int(stmt, 2, change->contentId) &&
		Comment_Text(stmt, 3, change->event) && Comment_Text(stmt, 4, change->message) &&
		Comment_Text(stmt, 5, body) && Comment_Int(stmt, 6, change->now)) && sqlite3_changes(CommentDb) == 1;
}

bool Comment_RecordAudit(const CommentChange* change)
{
	if (change->action) {
		const char* operator = ValueText(change->session, "userName");
		if (!operator || !*operator) operator = ValueText(change->session, "username");
		if (!operator || !*operator) operator = ValueText(change->session, "account");
		sqlite3_stmt* stmt = CommentStmt[COMMENT_AUDIT];
		if (!Comment_Done(stmt, Comment_Int(stmt, 1, change->id) && Comment_Text(stmt, 2, change->action) &&
			Comment_Text(stmt, 3, operator) && Comment_Text(stmt, 4, change->message) && Comment_Int(stmt, 5, change->now)) ||
			sqlite3_changes(CommentDb) != 1) return false;
	}
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
	return AuditLog_Record("comment", change->id, change->auditAction, change->message, NULL, change->request, change->session);
#else
	return true;
#endif
}

const char* Comment_Change(CommentChange* change, bool remove, bool ownerOnly, const char* token)
{
	if (change->id <= 0) return "missing id";
	if (!Comment_Exec("BEGIN IMMEDIATE")) return "could not begin comment transaction";
	sqlite3_stmt* find = CommentStmt[COMMENT_FIND];
	bool found = Comment_Int(find, 1, change->id) && sqlite3_step(find) == SQLITE_ROW;
	int previousStatus = found ? sqlite3_column_int(find, 1) : COMMENT_PENDING;
	if (found) change->contentId = sqlite3_column_int64(find, 0);
	bool owns = !ownerOnly;
	if (ownerOnly && found) {
		const char* author = (const char*)sqlite3_column_text(find, 2);
		const char* hash = (const char*)sqlite3_column_text(find, 3);
		int64 member = Comment_MemberId(change->session), owner;
		owns = member > 0 && author && xrtIntParse(xrtStrView(author), 10, 0, &owner) && owner == member;
		if (!owns) owns = Comment_OwnsGuest(hash, token);
	}
	Comment_Reset(find);
	found = found && owns && (!ownerOnly || Content_CanReadPublic(change->contentId, change->request, change->session));
	sqlite3_stmt* stmt = CommentStmt[remove ? COMMENT_SET_DELETED : COMMENT_SET_STATUS];
	bool ok = found && Comment_Done(stmt, Comment_Int(stmt, 1, change->id) && Comment_Int(stmt, 2, change->now) &&
		(remove || Comment_Int(stmt, 3, change->status))) && sqlite3_changes(CommentDb) == 1;
	int visible = (!remove && change->status == COMMENT_APPROVED) - (previousStatus == COMMENT_APPROVED);
	ok = ok && Comment_Counters(change->contentId, remove ? -1 : 0, visible, change->now) &&
		Comment_RecordAudit(change) && Comment_Notify(change, NULL);
	if (Comment_Commit(ok)) return NULL;
	return found ? "comment update failed" : "comment not found";
}

bool Comment_ChangeResult(xvalue* result, bool audited)
{
	return result && ValueSetBool(result, "counterRefreshed", true) && ValueSetBool(result, "notificationSaved", true) &&
		(!audited || ValueSetBool(result, "commentAuditSaved", true));
}
