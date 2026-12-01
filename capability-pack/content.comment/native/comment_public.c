#include "comment_internal.h"
#ifdef XADMIN_CAP_CONTENT_SENSITIVE
#include "packs/content.sensitive/native/sensitive.h"
#endif
#include <stdlib.h>

static const char* const CommentFields[] = {"id", "contentId", "parentId", "authorName", "body", "status", "createTime"};

xvalue* Comment_ReadRows(int64 contentId, int limit)
{
	xvalue* rows = ValueArray();
	sqlite3_stmt* stmt = CommentStmt[COMMENT_READ_LIST];
	bool ok = rows && sqlite3_bind_int64(stmt, 1, contentId) == SQLITE_OK && sqlite3_bind_int64(stmt, 2, limit) == SQLITE_OK;
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = row && ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0)) && ValueSetInt(row, "contentId", sqlite3_column_int64(stmt, 1)) &&
			ValueSetInt(row, "parentId", sqlite3_column_int64(stmt, 2)) && ValueSetText(row, "authorName", (const char*)sqlite3_column_text(stmt, 3)) &&
			ValueSetText(row, "body", (const char*)sqlite3_column_text(stmt, 4)) && ValueSetInt(row, "status", sqlite3_column_int64(stmt, 5)) &&
			ValueSetInt(row, "createTime", sqlite3_column_int64(stmt, 6));
		if (ok) ok = ValueArrayOwn(rows, row);
		else xrtValueRelease(row);
	}
	sqlite3_reset(stmt);
	sqlite3_clear_bindings(stmt);
	if (ok && rc == SQLITE_DONE) return rows;
	xrtValueRelease(rows);
	return NULL;
}

typedef struct CommentNode {
	int64 id;
	size_t position;
} CommentNode;

static int Comment_NodeOrder(const void* left, const void* right)
{
	int64 a = ((const CommentNode*)left)->id, b = ((const CommentNode*)right)->id;
	return (a > b) - (a < b);
}

static xvalue* Comment_Tree(const xvalue* rows)
{
	xvalue* roots = ValueArray();
	size_t count = ValueCount(rows);
	if (!roots || !count) return roots;
	CommentNode* index = xrtMalloc(count * sizeof(*index));
	xvalue** nodes = xrtMalloc(count * sizeof(*nodes));
	bool ok = index && nodes;
	size_t built = 0;
	for (; ok && built < count; built++) {
		const xvalue* row = xrtValueArrayGet(rows, built);
		index[built] = (CommentNode){ValueInt(row, "id"), built};
		xvalue* copy = nodes[built] = ValueObject();
		xvalue* children = ValueArray();
		ok = copy && children && ValueSetRef(copy, "children", children);
		xrtValueRelease(children);
		for (size_t i = 0; ok && i < sizeof(CommentFields) / sizeof(*CommentFields); i++)
			ok = ValueSetRef(copy, CommentFields[i], ValueGet(row, CommentFields[i]));
	}
	if (ok) qsort(index, count, sizeof(*index), Comment_NodeOrder);
	for (size_t i = 0; ok && i < count; i++) {
		int64 id = ValueInt(nodes[i], "id"), parent = ValueInt(nodes[i], "parentId");
		if (parent <= 0) ok = ValueArrayRef(roots, nodes[i]);
		else if (parent < id) {
			/* Parents precede their replies in ID order. Imported cycles stay out of the tree. */
			CommentNode key = {.id = parent};
			const CommentNode* found = bsearch(&key, index, count, sizeof(*index), Comment_NodeOrder);
			if (found) ok = ValueArrayRef(ValueGet(nodes[found->position], "children"), nodes[i]);
		}
	}
	for (size_t i = 0; i < built; i++) xrtValueRelease(nodes[i]);
	xrtFree(nodes);
	xrtFree(index);
	if (ok) return roots;
	xrtValueRelease(roots);
	return NULL;
}

static int64 Comment_ReadTarget(XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	if (!Comment_Method(req, resp, XHTTP_METHOD_GET)) return 0;
	int64 id = Comment_Query(req, "contentId", 0);
	if (id > 0 && Content_CanReadPublic(id, req, session)) return id;
	Comment_Reply(resp, 200, NULL, id <= 0 ? "missing contentId" : "content item not found", false);
	return 0;
}

void Comment_List(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	int64 content = Comment_ReadTarget(req, resp, session);
	if (!content) return;
	int limit = Comment_Limit(req, CommentConfig.maxPublic);
	xvalue* rows = Comment_ReadRows(content, limit), *tree = rows ? Comment_Tree(rows) : NULL, *result = ValueObject();
	bool ok = result && rows && tree && ValueSetRef(result, "data", rows) && ValueSetRef(result, "tree", tree) &&
		ValueSetInt(result, "limit", limit) && ValueSetInt(result, "maxPublicRows", CommentConfig.maxPublic);
	xrtValueRelease(rows);
	xrtValueRelease(tree);
	Comment_Reply(resp, ok ? 200 : 500, result, ok ? "ok" : "could not read comments", ok);
}

void Comment_Count(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	int64 content = Comment_ReadTarget(req, resp, session);
	if (!content) return;
	sqlite3_stmt* stmt = CommentStmt[COMMENT_READ_COUNTS];
	int rc = Comment_Int(stmt, 1, content) ? sqlite3_step(stmt) : SQLITE_ERROR;
	xvalue* result = ValueObject();
	bool ok = result && (rc == SQLITE_ROW || rc == SQLITE_DONE) && ValueSetInt(result, "contentId", content) &&
		ValueSetInt(result, "commentCount", rc == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : 0) &&
		ValueSetInt(result, "visibleCount", rc == SQLITE_ROW ? sqlite3_column_int64(stmt, 1) : 0) &&
		ValueSetBool(result, "counterRefreshed", true);
	Comment_Reset(stmt);
	Comment_Reply(resp, ok ? 200 : 500, result, ok ? "ok" : "could not read comment counters", ok);
}

bool Comment_DetailData(xvalue* page, XS_RequestObject req, xvalue* session)
{
	(void)req; (void)session;
	const xvalue* item = ValueGet(page, "content");
	xvalue* rows = Comment_ReadRows(ValueInt(item, "id"), CommentConfig.maxPublic);
	bool ok = rows && ValueSetRef(page, "commentRows", rows) && ValueSetBool(page, "showCommentForm", CommentConfig.publicPost) &&
		ValueSetText(page, "commentCreatePath", CommentCreatePath) && ValueSetInt(page, "commentMaxBody", CommentConfig.maxBody) &&
		ValueSetInt(page, "commentMaxAuthor", CommentConfig.maxAuthor);
	xrtValueRelease(rows);
	return ok;
}

static const char* Comment_CheckParent(int64 content, int64 parent)
{
	if (parent <= 0) return NULL;
	sqlite3_stmt* stmt = CommentStmt[COMMENT_READ_PARENT];
	for (int depth = 1; parent > 0; depth++) {
		int rc = Comment_Int(stmt, 1, parent) && Comment_Int(stmt, 2, content) ? sqlite3_step(stmt) : SQLITE_ERROR;
		bool valid = rc == SQLITE_ROW && (depth > 1 || sqlite3_column_int(stmt, 1) == COMMENT_APPROVED);
		int64 next = valid ? sqlite3_column_int64(stmt, 0) : 0;
		Comment_Reset(stmt);
		if (rc != SQLITE_ROW && rc != SQLITE_DONE) return "parent comment query failed";
		if (!valid && depth == 1) return "parent comment not found";
		if (depth == CommentConfig.maxDepth || next >= parent) return "comment reply depth exceeded";
		if (!CommentConfig.maxDepth) return NULL;
		parent = next;
	}
	return NULL;
}

static const char* Comment_CheckFrequency(int64 content, const char* author, const char* body, const char* ip, int64 now)
{
	sqlite3_stmt* stmt = CommentStmt[COMMENT_DUPLICATE];
	bool bound = Comment_Int(stmt, 1, content) && Comment_Int(stmt, 2, now - (int64)CommentConfig.duplicateSeconds * 1000) &&
		Comment_Text(stmt, 3, author) && Comment_Text(stmt, 4, body);
	int rc = bound ? sqlite3_step(stmt) : SQLITE_ERROR;
	Comment_Reset(stmt);
	if (rc == SQLITE_ROW) return "duplicate comment submitted too soon";
	if (rc != SQLITE_DONE) return "could not check recent comments";
	if (!ip || !*ip || !CommentConfig.ipLimit) return NULL;
	stmt = CommentStmt[COMMENT_IP_LIMIT];
	bound = Comment_Text(stmt, 1, ip) && Comment_Int(stmt, 2, now - (int64)CommentConfig.ipSeconds * 1000) &&
		Comment_Int(stmt, 3, CommentConfig.ipLimit);
	rc = bound ? sqlite3_step(stmt) : SQLITE_ERROR;
	int recent = rc == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : 0;
	Comment_Reset(stmt);
	if (rc != SQLITE_ROW) return "could not check comment rate";
	return recent >= CommentConfig.ipLimit ? "comment rate limit exceeded" : NULL;
}

static int64 Comment_EnsureThread(int64 content, int64 now)
{
	sqlite3_stmt* stmt = CommentStmt[COMMENT_CREATE_THREAD];
	if (!Comment_Done(stmt, Comment_Int(stmt, 1, content) && Comment_Int(stmt, 2, now))) return 0;
	stmt = CommentStmt[COMMENT_READ_THREAD];
	int64 id = Comment_Int(stmt, 1, content) && sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : 0;
	Comment_Reset(stmt);
	return id;
}

static const char* Comment_StoreSubmission(CommentChange* change, int64 parent, xvalue* body, const char* author, const char* text,
	const char* ip, const char* agent, const char* owner, const char* hash, const char* token, xvalue* result)
{
	if (!Comment_Exec("BEGIN IMMEDIATE")) return "could not begin comment transaction";
	const char* error = Content_CanReadPublic(change->contentId, change->request, change->session) ? NULL : "content item not found";
	if (!error) error = Comment_CheckParent(change->contentId, parent);
#ifdef XADMIN_CAP_CONTENT_SENSITIVE
	if (!error) {
		SensitiveCommentEffect effect;
		error = Sensitive_PrepareComment(CommentDb, body, &effect);
		if (effect == SENSITIVE_COMMENT_BLOCKED)
			return Comment_Commit(Sensitive_RecordComment(CommentDb, 0)) ? error : "could not record sensitive hits";
		if (effect == SENSITIVE_COMMENT_EDITED) {
			text = XP_Text(body, "body", CommentConfig.maxBody);
			author = XP_Text(body, "authorName", CommentConfig.maxRequestBytes);
			if (!author || author[strspn(author, " \t\r\n")] == '\0') author = "Guest";
			if (!text || !*text) error = "invalid filtered comment body";
		}
		if (effect == SENSITIVE_COMMENT_REVIEW) {
			change->status = COMMENT_PENDING;
			change->event = "comment.created.pending";
		}
	}
#else
	(void)body;
#endif
	if (!error) error = Comment_CheckFrequency(change->contentId, author, text, ip, change->now);
	int64 thread = error ? 0 : Comment_EnsureThread(change->contentId, change->now);
	if (!error && !thread) error = "comment thread save failed";
	if (!error) {
		sqlite3_stmt* stmt = CommentStmt[COMMENT_INSERT];
		bool saved = Comment_Done(stmt, Comment_Int(stmt, 1, change->contentId) && Comment_Int(stmt, 2, thread) &&
			Comment_Int(stmt, 3, parent) && Comment_Text(stmt, 4, author) && Comment_Text(stmt, 5, owner) &&
			Comment_Text(stmt, 6, text) && Comment_Text(stmt, 7, ip) && Comment_Text(stmt, 8, agent) &&
			Comment_Int(stmt, 9, change->status) && Comment_Int(stmt, 10, change->now) && Comment_Text(stmt, 11, hash)) && sqlite3_changes(CommentDb) == 1;
		if (saved) change->id = sqlite3_last_insert_rowid(CommentDb);
#ifdef XADMIN_CAP_CONTENT_SENSITIVE
		saved = saved && Sensitive_RecordComment(CommentDb, change->id);
#endif
		bool ok = saved && Comment_Counters(change->contentId, 1, change->status == COMMENT_APPROVED, change->now) &&
			Comment_Notify(change, text) && Comment_RecordAudit(change) && Comment_ChangeResult(result, false) &&
			ValueSetInt(result, "id", change->id) && ValueSetInt(result, "status", change->status) &&
			(!token || ValueSetText(result, "hideToken", token));
		if (!ok) error = "comment save failed";
	}
	return Comment_Commit(error == NULL) ? NULL : error ? error : "comment save failed";
}

void Comment_Create(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* body = Comment_Body(req, resp);
	if (!body) return;
	int64 content = ValueInt(body, "contentId"), parent = ValueInt(body, "parentId"), now = xrtNow();
	const char* author = XP_Text(body, "authorName", CommentConfig.maxRequestBytes);
	const char* text = XP_Text(body, "body", CommentConfig.maxRequestBytes);
	const char* ip = XAdmin_ReqRemote(req), *agent = XAdmin_PluginReqHeader(req, "User-Agent");
	if (!author || author[strspn(author, " \t\r\n")] == '\0') author = "Guest";
	const char* error = !CommentConfig.publicPost ? "public comment posting is disabled" : content <= 0 ? "contentId and body are required" :
		Comment_CheckSubmission(body, author, text, agent, now);
	xvalue* result = error ? NULL : ValueObject();
	char owner[32] = {0}, token[33] = {0}, hash[65] = {0};
	if (!error) {
		int64 member = Comment_MemberId(session);
		if (member > 0) snprintf(owner, sizeof(owner), "%lld", (long long)member);
		if (!result || (member <= 0 && (!XP_Random(token) || !Comment_SecretHash(token, hash)))) error = "could not prepare comment";
		int status = CommentConfig.autoApprove ? COMMENT_APPROVED : COMMENT_PENDING;
		CommentChange change = {.contentId = content, .now = now, .status = status, .request = req, .session = session,
			.event = status == COMMENT_APPROVED ? "comment.created.visible" : "comment.created.pending",
			.message = "new comment", .auditAction = "comment.create"};
		if (!error) error = Comment_StoreSubmission(&change, parent > 0 ? parent : 0, body, author, text, ip, agent, owner, hash,
			member > 0 ? NULL : token, result);
	}
	xrtValueRelease(body);
	if (error) { xrtValueRelease(result); result = NULL; }
	Comment_Reply(resp, 200, result, error ? error : "comment submitted", !error);
	xrtSecureZero(token, sizeof(token));
}

void Comment_Hide(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* body = Comment_Body(req, resp);
	if (!body) return;
	CommentChange change = {.id = ValueInt(body, "id"), .now = xrtNow(), .status = COMMENT_REJECTED,
		.action = "hide", .event = "comment.hidden", .message = "comment hidden", .auditAction = "comment.hide",
		.request = req, .session = session};
	const char* error = Comment_Change(&change, false, true, XP_Text(body, "hideToken", 32));
	xrtValueRelease(body);
	xvalue* result = error ? NULL : ValueObject();
	bool ok = !error && Comment_ChangeResult(result, true);
	Comment_Reply(resp, 200, result, error ? error : ok ? "hidden" : "could not build response", ok);
}
