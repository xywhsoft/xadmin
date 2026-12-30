#include "comment_internal.h"

static CommentChange Comment_Moderation(int64 id, int status, bool batch, XS_RequestObject req, xvalue* session)
{
	static const char* const verbs[] = {"status", "approve", "reject"};
	static const char* const events[] = {"comment.status", "comment.approved", "comment.rejected"};
	const char* action = batch ? status == COMMENT_APPROVED ? "approve.batch" : "reject.batch" : verbs[status];
	const char* event = batch ? status == COMMENT_APPROVED ? "comment.approved.batch" : "comment.rejected.batch" : events[status];
	return (CommentChange){.id = id, .now = xrtNow(), .status = status, .action = action, .event = event,
		.message = batch ? "comment batch status changed" : "comment status changed",
		.auditAction = batch ? "comment.status.batch" : "comment.status", .request = req, .session = session};
}

static void Comment_ReplyChange(XS_ResponseObject resp, const char* error, const char* message)
{
	xvalue* result = error ? NULL : ValueObject();
	bool ok = !error && Comment_ChangeResult(result, true);
	Comment_Reply(resp, ok || error ? 200 : 500, result, error ? error : ok ? message : "could not build response", ok);
}

void Comment_Status(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = Comment_Body(req, resp);
	if (!input) return;
	int64 id = ValueInt(input, "id"), status = ValueInt(input, "status");
	xrtValueRelease(input);
	const char* error;
	if (status < COMMENT_PENDING || status > COMMENT_REJECTED) error = "comment status must be pending(0), approve(1) or reject(2)";
	else {
		CommentChange change = Comment_Moderation(id, (int)status, false, req, session);
		error = Comment_Change(&change, false, false, NULL);
	}
	Comment_ReplyChange(resp, error, "ok");
}

void Comment_Batch(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = Comment_Body(req, resp);
	if (!input) return;
	const xvalue* ids = ValueGet(input, "ids");
	size_t count = ValueCount(ids);
	int64 status = ValueInt(input, "status");
	const char* error = xrtValueType(ids) != XVALUE_ARRAY || !count ? "ids array is required" :
		status != COMMENT_APPROVED && status != COMMENT_REJECTED ? "status must be approve(1) or reject(2)" :
		count > (size_t)CommentConfig.maxAdmin ? "comment batch exceeds configured limit" : NULL;
	xvalue* result = error ? NULL : ValueObject(), *rows = error ? NULL : ValueArray();
	bool ok = result && rows;
	int updated = 0;
	for (size_t i = 0; ok && i < count; i++) {
		CommentChange change = Comment_Moderation(ValueArrayInt(ids, i), (int)status, true, req, session);
		xvalue* row = ValueObject();
		if (!row) { ok = false; break; }
		bool saved = Comment_Change(&change, false, false, NULL) == NULL;
		updated += saved;
		ok = ValueSetInt(row, "id", change.id) && ValueSetInt(row, "contentId", change.contentId) && ValueSetBool(row, "updated", saved);
		if (ok) ok = ValueArrayOwn(rows, row);
		else xrtValueRelease(row);
	}
	ok = ok && ValueSetInt(result, "total", count) && ValueSetInt(result, "updated", updated) &&
		ValueSetInt(result, "failed", count - (size_t)updated) && ValueSetInt(result, "limit", CommentConfig.maxAdmin) && ValueSetRef(result, "rows", rows);
	xrtValueRelease(input);
	xrtValueRelease(rows);
	Comment_Reply(resp, ok || error ? 200 : 500, result, error ? error : ok ? NULL : "could not complete batch", ok);
}

static void Comment_Remove(XS_RequestObject req, XS_ResponseObject resp, xvalue* session, bool remove)
{
	xvalue* input = Comment_Body(req, resp);
	if (!input) return;
	int64 id = ValueInt(input, "id");
	xrtValueRelease(input);
	CommentChange change = {.id = id, .now = xrtNow(), .status = COMMENT_REJECTED, .action = remove ? "delete" : "hide",
		.event = remove ? "comment.deleted" : "comment.hidden", .message = remove ? "comment deleted" : "comment hidden",
		.auditAction = remove ? "comment.delete" : "comment.hide", .request = req, .session = session};
	Comment_ReplyChange(resp, Comment_Change(&change, remove, false, NULL), remove ? "deleted" : "hidden");
}

void Comment_Delete(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	Comment_Remove(req, resp, session, true);
}

void Comment_HideAdmin(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	Comment_Remove(req, resp, session, false);
}

static xvalue* Comment_MappedRow(sqlite3_stmt* stmt, const char* const keys[], size_t count)
{
	xvalue* row = ValueObject();
	bool ok = row != NULL;
	for (size_t i = 0; ok && i < count; i++) {
		if (sqlite3_column_type(stmt, (int)i) == SQLITE_INTEGER) ok = ValueSetInt(row, keys[i], sqlite3_column_int64(stmt, (int)i));
		else ok = ValueSetText(row, keys[i], (const char*)sqlite3_column_text(stmt, (int)i));
	}
	if (ok) return row;
	xrtValueRelease(row);
	return NULL;
}

static bool Comment_QueueRow(xvalue* rows, sqlite3_stmt* stmt, int64 now)
{
	static const char* const keys[] = {"id", "contentId", "contentTitle", "threadId", "parentId", "authorName", "body", "ip", "userAgent",
		"status", "createTime", "updateTime", "auditCount", "lastAuditTime"};
	const char* text = (const char*)sqlite3_column_text(stmt, 6), *agent = (const char*)sqlite3_column_text(stmt, 8);
	size_t length = (size_t)sqlite3_column_bytes(stmt, 6);
	unsigned links = Comment_LinkCount(text);
	char flags[128];
	int risk = Comment_Risk(text, agent, length, links, flags);
	xvalue* row = Comment_MappedRow(stmt, keys, sizeof(keys) / sizeof(*keys));
	int64 created = sqlite3_column_int64(stmt, 10);
	bool ok = row && ValueSetInt(row, "bodyLength", length) && ValueSetInt(row, "linkCount", links) &&
		ValueSetInt(row, "riskScore", risk) && ValueSetText(row, "riskFlags", flags) && Comment_Time(row, "createTimeText", created) &&
		Comment_Time(row, "updateTimeText", sqlite3_column_int64(stmt, 11)) && Comment_Time(row, "lastAuditTimeText", sqlite3_column_int64(stmt, 13)) &&
		ValueSetInt(row, "ageSeconds", created > 0 && now > created ? (now - created) / 1000 : 0);
	if (ok) return ValueArrayOwn(rows, row);
	xrtValueRelease(row);
	return false;
}

static bool Comment_FinishList(xvalue* result, xvalue* rows, int limit)
{
	return result && rows && ValueSetInt(result, "limit", limit) && ValueSetInt(result, "maxAdminListRows", CommentConfig.maxAdmin) &&
		ValueSetRef(result, "data", rows);
}

void Comment_Queue(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Comment_Method(req, resp, XHTTP_METHOD_GET)) return;
	char authorBuf[128], bodyBuf[160], ipBuf[80];
	char* author = Core_QueryText(req, "authorName", authorBuf, sizeof(authorBuf));
	char* body = Core_QueryText(req, "body", bodyBuf, sizeof(bodyBuf));
	char* ip = Core_QueryText(req, "ip", ipBuf, sizeof(ipBuf));
	int64 content = Pack_Query(req, "contentId", 0), now = xrtNow();
	int limit = Comment_Limit(req, CommentConfig.maxAdmin);
	sqlite3_stmt* stmt = CommentStmt[COMMENT_QUEUE_ROWS];
	xvalue* rows = ValueArray(), *result = ValueObject();
	bool ok = author && body && ip && rows && result && Comment_Int(stmt, 1, content) && Comment_Text(stmt, 2, author) && Comment_Text(stmt, 3, body) &&
		Comment_Text(stmt, 4, ip) && Comment_Int(stmt, 5, limit);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) ok = Comment_QueueRow(rows, stmt, now);
	Comment_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && Comment_FinishList(result, rows, limit) && ValueSetInt(result, "contentIdFilter", content) &&
		ValueSetText(result, "authorNameFilter", author) && ValueSetText(result, "bodyFilter", body) && ValueSetText(result, "ipFilter", ip);
	if (author != authorBuf) xrtFree(author);
	if (body != bodyBuf) xrtFree(body);
	if (ip != ipBuf) xrtFree(ip);
	xrtValueRelease(rows);
	Comment_Reply(resp, ok ? 200 : 500, result, ok ? "ok" : "could not read moderation queue", ok);
}

void Comment_Stats(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Comment_Method(req, resp, XHTTP_METHOD_GET)) return;
	static const char* const keys[] = {"pendingCount", "approvedCount", "rejectedCount", "hiddenCount", "deletedCount", "totalCount", "recentPendingCount"};
	static const char* const buckets[] = {"normal", "low", "medium", "high"};
	static const int starts[] = {0, 1, 30, 60}, ends[] = {0, 29, 59, 100};
	xvalue* data = ValueObject(), *result = ValueObject(), *risk = ValueArray();
	sqlite3_stmt* totals = CommentStmt[COMMENT_STAT_TOTALS], *stmt = CommentStmt[COMMENT_STAT_RISK];
	int64 recent = xrtNow() - (int64)CommentConfig.recentDays * 86400 * 1000;
	bool ok = data && result && risk && Comment_Int(totals, 1, recent) && sqlite3_step(totals) == SQLITE_ROW;
	for (size_t i = 0; ok && i < sizeof(keys) / sizeof(*keys); i++) ok = ValueSetInt(data, keys[i], sqlite3_column_int64(totals, (int)i));
	ok = ok && Comment_Int(stmt, 1, CommentConfig.maxAdmin);
	int riskCounts[4] = {0}, scanned = 0, rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		const char* text = (const char*)sqlite3_column_text(stmt, 0), *agent = (const char*)sqlite3_column_text(stmt, 1);
		char flags[128];
		int score = Comment_Risk(text, agent, (size_t)sqlite3_column_bytes(stmt, 0), Comment_LinkCount(text), flags);
		riskCounts[score == 0 ? 0 : score < 30 ? 1 : score < 60 ? 2 : 3]++;
		scanned++;
	}
	Comment_Reset(stmt);
	Comment_Reset(totals);
	for (int i = 0; ok && i < 4; i++) {
		xvalue* row = ValueObject();
		ok = row && ValueSetText(row, "bucket", buckets[i]) && ValueSetInt(row, "minScore", starts[i]) &&
			ValueSetInt(row, "maxScore", ends[i]) && ValueSetInt(row, "count", riskCounts[i]);
		if (ok) ok = ValueArrayOwn(risk, row);
		else xrtValueRelease(row);
	}
	ok = ok && rc == SQLITE_DONE && ValueSetInt(data, "recentDays", CommentConfig.recentDays) && ValueSetInt(data, "riskScanned", scanned) &&
		ValueSetInt(data, "riskScanLimit", CommentConfig.maxAdmin) && ValueSetRef(data, "riskStats", risk) && ValueSetRef(result, "data", data);
	xrtValueRelease(data);
	xrtValueRelease(risk);
	Comment_Reply(resp, ok ? 200 : 500, result, ok ? "ok" : "could not read moderation statistics", ok);
}

static void Comment_History(XS_RequestObject req, XS_ResponseObject resp, bool notifications)
{
	static const char* const auditKeys[] = {"id", "commentId", "action", "operatorId", "note", "createTime"};
	static const char* const notifyKeys[] = {"id", "commentId", "contentId", "event", "targetType", "targetId", "title", "body", "status", "createTime", "readTime"};
	if (!Comment_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 id = Pack_Query(req, "commentId", 0), content = Pack_Query(req, "contentId", 0), status = Pack_Query(req, "status", 999);
	char local[64];
	char* filter = Core_QueryText(req, notifications ? "event" : "action", local, sizeof(local));
	if (!filter) { Comment_Reply(resp, 500, NULL, "could not read comment history", false); return; }
	int limit = Comment_Limit(req, CommentConfig.maxAdmin);
	int query;
	if (notifications) query = id > 0 || content > 0 || status != 999 || *filter ? COMMENT_NOTIFY_FILTER : COMMENT_NOTIFY_LIST;
	else query = id > 0 ? COMMENT_AUDIT_ITEM : *filter ? COMMENT_AUDIT_FILTER : COMMENT_AUDIT_LIST;
	sqlite3_stmt* stmt = CommentStmt[query];
	xvalue* rows = ValueArray(), *result = ValueObject();
	bool ok = rows && result && (notifications ? Comment_Int(stmt, 1, status) && Comment_Int(stmt, 2, id) && Comment_Int(stmt, 3, content) &&
		Comment_Text(stmt, 4, filter) && Comment_Int(stmt, 5, limit) :
		Comment_Int(stmt, 1, id) && Comment_Text(stmt, 2, filter) && Comment_Int(stmt, 3, limit));
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = notifications ? Comment_MappedRow(stmt, notifyKeys, sizeof(notifyKeys) / sizeof(*notifyKeys)) :
			Comment_MappedRow(stmt, auditKeys, sizeof(auditKeys) / sizeof(*auditKeys));
		ok = row && Comment_Time(row, "createTimeText", sqlite3_column_int64(stmt, notifications ? 9 : 5)) &&
			(!notifications || Comment_Time(row, "readTimeText", sqlite3_column_int64(stmt, 10)));
		if (ok) ok = ValueArrayOwn(rows, row);
		else xrtValueRelease(row);
	}
	Comment_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && Comment_FinishList(result, rows, limit) && ValueSetInt(result, "commentId", id) &&
		ValueSetText(result, notifications ? "eventFilter" : "actionFilter", filter) &&
		(!notifications || (ValueSetInt(result, "statusFilter", status) && ValueSetInt(result, "contentId", content)));
	if (filter != local) xrtFree(filter);
	xrtValueRelease(rows);
	Comment_Reply(resp, ok ? 200 : 500, result, ok ? "ok" : "could not read comment history", ok);
}

void Comment_AuditRows(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Comment_History(req, resp, false);
}

void Comment_Notifications(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Comment_History(req, resp, true);
}

void Comment_AdminPage(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (Comment_Method(req, resp, XHTTP_METHOD_GET)) xsHttpReplyAuto(resp, 200,
		"Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\n", CommentWorkbench, strlen(CommentWorkbench));
}
