#include "plugin_support.h"
#include <stdlib.h>

typedef struct {
	char plugin[128];
	int64_t id;
} CommentContext;

typedef struct {
	char title[128];
	bool showAdmin, allowPost, newest;
	int pageSize;
	const char* moderation;
} CommentOptions;

static const char* G_CommentRootPath;
static const char* G_CommentPrivateDbPath;
static char G_Title[128] = "Comments", G_Author[128] = "Guest";
static bool G_Moderation = true;
static xsem* G_Readers;

XADMIN_EXPORT void XAdmin_PluginSetGlobalData(int idx, void* ptr)
{
	if (idx == XADMIN_GLOBAL_PLUGIN_ROOT_PATH) G_CommentRootPath = ptr;
	if (idx == XADMIN_GLOBAL_PLUGIN_PRIVATE_DB_PATH) G_CommentPrivateDbPath = ptr;
}

static sqlite3* Comment_Open(int flags)
{
	sqlite3* db = NULL;
	if (!G_CommentPrivateDbPath || !*G_CommentPrivateDbPath ||
		sqlite3_open_v2(G_CommentPrivateDbPath, &db, flags | SQLITE_OPEN_FULLMUTEX, NULL) != SQLITE_OK) {
		sqlite3_close(db);
		return NULL;
	}
	sqlite3_busy_timeout(db, 3000);
	return db;
}

/* Keep pre-context databases readable. Only startup may create or migrate the schema. */
static bool Comment_Schema(void)
{
	sqlite3* db = Comment_Open(SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
	if (!db) return false;
	bool ok = sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK;
	sqlite3_stmt* stmt = ok ? XP_SQL(db, "PRAGMA user_version") : NULL;
	int version = stmt && sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : -1;
	sqlite3_finalize(stmt);
	ok = (version == 0 || version == 1) && sqlite3_exec(db, "CREATE TABLE IF NOT EXISTS comment_item ("
		"id INTEGER PRIMARY KEY AUTOINCREMENT,author TEXT NOT NULL DEFAULT '',body TEXT NOT NULL DEFAULT '',"
		"status INTEGER NOT NULL DEFAULT 0,create_time INTEGER NOT NULL,update_time INTEGER NOT NULL DEFAULT 0,"
		"delete_time INTEGER NOT NULL DEFAULT 0,content_plugin TEXT NOT NULL DEFAULT '',"
		"content_item_id INTEGER NOT NULL DEFAULT 0)", NULL, NULL, NULL) == SQLITE_OK;
	stmt = ok ? XP_SQL(db, "PRAGMA table_info(comment_item)") : NULL;
	bool plugin = false, item = false;
	int rc = SQLITE_ERROR;
	while (stmt && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		const char* column = (const char*)sqlite3_column_text(stmt, 1);
		if (!column) break;
		if (!strcmp(column, "content_plugin")) plugin = true;
		if (!strcmp(column, "content_item_id")) item = true;
	}
	sqlite3_finalize(stmt);
	ok = rc == SQLITE_DONE &&
		(plugin || sqlite3_exec(db, "ALTER TABLE comment_item ADD COLUMN content_plugin TEXT NOT NULL DEFAULT ''",
			NULL, NULL, NULL) == SQLITE_OK) &&
		(item || sqlite3_exec(db, "ALTER TABLE comment_item ADD COLUMN content_item_id INTEGER NOT NULL DEFAULT 0",
			NULL, NULL, NULL) == SQLITE_OK) &&
		(version != 0 || sqlite3_exec(db,
			"DROP INDEX IF EXISTS idx_comment_public; DROP INDEX IF EXISTS idx_comment_admin;"
			"DROP INDEX IF EXISTS idx_comment_context_public; DROP INDEX IF EXISTS idx_comment_context_admin;"
			"PRAGMA user_version=1", NULL, NULL, NULL) == SQLITE_OK) &&
		/* The rowid (id) breaks ties in both directions. Keep status ranges out of the sort key. */
		sqlite3_exec(db,
			"CREATE INDEX IF NOT EXISTS idx_comment_admin ON comment_item(create_time) WHERE delete_time=0;"
			"CREATE INDEX IF NOT EXISTS idx_comment_public ON comment_item(create_time) WHERE delete_time=0 AND status>0;"
			"CREATE INDEX IF NOT EXISTS idx_comment_context_admin ON comment_item(content_plugin,content_item_id,create_time) WHERE delete_time=0;"
			"CREATE INDEX IF NOT EXISTS idx_comment_context_public ON comment_item(content_plugin,content_item_id,create_time) WHERE delete_time=0 AND status>0;"
			"COMMIT", NULL, NULL, NULL) == SQLITE_OK;
	if (!ok) sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
	sqlite3_close(db);
	return ok;
}

static void Comment_Send(XS_ResponseObject resp, char* json, size_t size)
{
	xsHttpReplyAuto(resp, json ? 200 : 500, "Content-Type: application/json\r\nCache-Control: no-store\r\n",
		json ? json : "{\"result\":false}", json ? size : 0);
	xrtFree(json);
}

static void Comment_Reply(XS_ResponseObject resp, xvalue* result, const char* message)
{
	bool success = result != NULL;
	if (!result) result = ValueObject();
	size_t size = 0;
	char* json = result && ValueSetBool(result, "result", success) && (!message || ValueSetText(result, "message", message)) ?
		xrtJsonStringify(result, false, &size) : NULL;
	Comment_Send(resp, json, size);
	xrtValueRelease(result);
}

static bool Comment_Blank(const char* text)
{
	return !text || !text[strspn(text, " \t\r\n")];
}

static bool Comment_Flag(const xvalue* options, const char* key)
{
	xvalue* v = ValueGet(options, key);
	bool b;
	int64 i;
	double f;
	if (xrtValueGetBool(v, &b)) return b;
	if (xrtValueGetInt(v, &i)) return i != 0;
	if (xrtValueGetFloat(v, &f)) return f != 0;
	const char* text = ValueText(options, key);
	return !text || (strcmp(text, "0") && strcmp(text, "false") && strcmp(text, "FALSE"));
}

static void Comment_Options(const xvalue* value, CommentOptions* options)
{
	const char* title = XP_Text(value, "threadTitle", sizeof(options->title)-1);
	if (!Comment_Blank(title)) strcpy(options->title, title);
	options->showAdmin = Comment_Flag(value, "showAdminLink");
	options->allowPost = Comment_Flag(value, "allowPublicPost");
	const char* order = ValueText(value, "sortOrder");
	options->newest = !order || strcmp(order, "oldest");
	const char* mode = ValueText(value, "moderationMode");
	options->moderation = mode && !strcmp(mode, "require-review") ? "require-review" :
		mode && !strcmp(mode, "auto-publish") ? "auto-publish" : "inherit";
	int64_t n = 0;
	if (!XP_Int(value, "pageSize", 1, INT64_MAX, &n)) XP_Positive(ValueText(value, "pageSize"), &n);
	options->pageSize = n > 200 ? 200 : (int)n;
}

/* An invalid or incomplete binding must never become a global mutation. */
static bool Comment_Context(XS_RequestObject req, const xvalue* body, CommentContext* ctx)
{
	if (body) {
		const char* plugin = ValueHas(body, "contentPlugin") ? XP_Text(body, "contentPlugin", sizeof(ctx->plugin)-1) : "";
		if (!plugin || (ValueHas(body, "contentId") && !XP_Int(body, "contentId", 0, INT64_MAX, &ctx->id))) return false;
		strcpy(ctx->plugin, plugin);
	} else {
		char id[21] = {0}, plugin[sizeof(ctx->plugin)+1] = {0};
		if (xsReqQueryValue(req, "contentPlugin", plugin, sizeof(plugin)) >= (int)sizeof(ctx->plugin)) return false;
		strcpy(ctx->plugin, plugin);
		if (xsReqQueryValue(req, "contentId", id, sizeof(id)) > 0 && strcmp(id, "0") && !XP_Positive(id, &ctx->id)) return false;
	}
	return (*ctx->plugin ? !Comment_Blank(ctx->plugin) && ctx->id > 0 : ctx->id == 0);
}

static int64_t Comment_Number(XS_RequestObject req, const char* key, int fallback)
{
	char text[32] = {0};
	int64_t n;
	if (xsReqQueryValue(req, key, text, sizeof(text)) <= 0) return fallback;
	return XP_Positive(text, &n) ? n : 0;
}

static bool Comment_Text(xjsonwriter* writer, const char* name, sqlite3_stmt* stmt, int column)
{
	const char* text = (const char*)sqlite3_column_text(stmt, column);
	return text && xrtJsonWriterName(writer, xrtStrView(name)) &&
		xrtJsonWriterString(writer, xrtStrViewN(text, sqlite3_column_bytes(stmt, column)));
}

static bool Comment_Int(xjsonwriter* writer, const char* name, int64 value)
{
	return xrtJsonWriterName(writer, xrtStrView(name)) && xrtJsonWriterInt(writer, value);
}

static bool Comment_String(xjsonwriter* writer, const char* name, const char* value)
{
	return xrtJsonWriterName(writer, xrtStrView(name)) && xrtJsonWriterString(writer, xrtStrView(value));
}

static bool Comment_Bool(xjsonwriter* writer, const char* name, bool value)
{
	return xrtJsonWriterName(writer, xrtStrView(name)) && xrtJsonWriterBool(writer, value);
}

static bool Comment_OptionsValue(xjsonwriter* writer, const CommentOptions* opts)
{
	return xrtJsonWriterObject(writer) &&
		(!*opts->title || Comment_String(writer, "threadTitle", opts->title)) &&
		Comment_Bool(writer, "showAdminLink", opts->showAdmin) &&
		Comment_Bool(writer, "allowPublicPost", opts->allowPost) &&
		Comment_String(writer, "sortOrder", opts->newest ? "newest" : "oldest") &&
		Comment_String(writer, "moderationMode", opts->moderation) &&
		(!opts->pageSize || Comment_Int(writer, "pageSize", opts->pageSize)) && xrtJsonWriterEnd(writer);
}

static bool Comment_Append(xjsonwriter* writer, sqlite3_stmt* stmt, XAdminDateTimeCache times[4])
{
	if (!xrtJsonWriterObject(writer) || !Comment_Int(writer, "id", sqlite3_column_int64(stmt, 0)) ||
		!Comment_Text(writer, "author", stmt, 1) || !Comment_Text(writer, "body", stmt, 2) ||
		!Comment_Int(writer, "status", sqlite3_column_int(stmt, 3))) return false;
	for (int i = 4; i <= 5; i++) {
		int64 us = sqlite3_column_int64(stmt, i);
		/* Interleaved creation and update times often revisit the same few seconds. */
		XAdminDateTimeCache* last = &times[(us / 1000000) & 3];
		if ((us > 0 && !XAdmin_CacheDateTime(last, us)) ||
			!xrtJsonWriterName(writer, xrtStrView(i == 4 ? "createTimeText" : "updateTimeText")) ||
			!xrtJsonWriterString(writer, xrtStrViewN(last->text, us > 0 ? last->length : 0))) return false;
	}
	return Comment_Text(writer, "contentPlugin", stmt, 6) &&
		Comment_Int(writer, "contentItemId", sqlite3_column_int64(stmt, 7)) && xrtJsonWriterEnd(writer);
}

/* Consume borrowed column views before the next step. SQLITE_ROW means encoding failed mid-page. */
static int Comment_Rows(xjsonwriter* writer, const CommentContext* ctx, bool admin, bool newest, int limit, int64 offset)
{
	sqlite3* db = Comment_Open(SQLITE_OPEN_READONLY);
	if (!db) return SQLITE_ERROR;
	/* Use fixed SQL fragments to retain the indexed context lookup in both sort orders. */
	char sql[384];
	snprintf(sql, sizeof(sql), "SELECT id,author,body,status,create_time,update_time,content_plugin,content_item_id "
		"FROM comment_item WHERE delete_time=0%s%s ORDER BY %s LIMIT ?1 OFFSET ?2",
		admin ? "" : " AND status>0", ctx->id ? " AND content_plugin=?3 AND content_item_id=?4" : "",
		newest ? "create_time DESC,id DESC" : "create_time,id");
	sqlite3_stmt* stmt = XP_SQL(db, sql);
	int rc = SQLITE_ERROR;
	if (stmt && sqlite3_bind_int(stmt, 1, limit) == SQLITE_OK && sqlite3_bind_int64(stmt, 2, offset) == SQLITE_OK &&
		(!ctx->id || (sqlite3_bind_text(stmt, 3, ctx->plugin, -1, SQLITE_STATIC) == SQLITE_OK &&
			sqlite3_bind_int64(stmt, 4, ctx->id) == SQLITE_OK))) {
		/* Large parallel pages contend on local time conversion. Wait briefly before the
		 * first step, without a read transaction. Long bodies benefit from parallel encoding. */
		bool held = !admin && limit >= 64 && G_Readers && xrtSemWaitFor(G_Readers, 10) == XWAIT_OK;
		XAdminDateTimeCache times[4] = {0};
		while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
			if (held && sqlite3_column_bytes(stmt, 2) >= 4096) {
				xrtSemPost(G_Readers);
				held = false;
			}
			if (!Comment_Append(writer, stmt, times)) break;
		}
		if (held) xrtSemPost(G_Readers);
	}
	sqlite3_finalize(stmt);
	sqlite3_close(db);
	return rc;
}

static void Comment_Read(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (xsReqMethodID(req) != XHTTP_METHOD_GET) { Comment_Reply(resp, NULL, "method not allowed"); return; }
	const char* path = XAdmin_ReqPath(req);
	bool admin = !strncmp(path, "/admin/", 7);
	bool meta = !strcmp(strrchr(path, '/'), "/meta");
	CommentContext ctx = {0};
	bool valid = Comment_Context(req, NULL, &ctx);
	if (!valid && !meta) { Comment_Reply(resp, NULL, "invalid content context"); return; }
	char slot[128] = {0}, json[4096] = {0};
	xsReqQueryValue(req, "mountSlotKey", slot, sizeof(slot));
	int size = xsReqQueryValue(req, "mountOptions", json, sizeof(json));
	xvalue* options = size > 0 ? xrtJsonParse(xrtStrViewN(json, size)) : NULL;
	CommentOptions opts = {0};
	Comment_Options(options, &opts);
	xrtValueRelease(options);

	const char* token = meta && admin ? XAdmin_AdminCSRFToken(session) : NULL;
	if (meta && admin && !token) { Comment_Reply(resp, NULL, "CSRF unavailable"); return; }
	int64 page = 1, limit = 100;
	if (!meta) {
		page = Comment_Number(req, "page", 1);
		limit = Comment_Number(req, "limit", 100);
		if (!page) page = 1;
		if (!limit) limit = 20;
		int max = opts.pageSize ? opts.pageSize : 200;
		if (limit > max) limit = max;
		if (page-1 > INT64_MAX / limit) { Comment_Reply(resp, NULL, "invalid page"); return; }
	}

	xjsonwriteconfig config;
	xrtJsonWriteConfigInit(&config);
	xjsonwriter* writer = xrtJsonWriterCreate(&config);
	bool ok = writer && xrtJsonWriterObject(writer) && xrtJsonWriterName(writer, XRT_STR_LITERAL("data"));
	if (meta) {
		char label[196];
		if (valid && ctx.id) snprintf(label, sizeof(label), "%s #%lld", ctx.plugin, (long long)ctx.id);
		else strcpy(label, valid ? "Global comments" : "Partial content context");
		ok = ok && xrtJsonWriterObject(writer) && (!admin || Comment_String(writer, "csrf_token", token)) &&
			Comment_String(writer, "pluginXid", "comment-system") &&
			Comment_String(writer, "title", *opts.title ? opts.title : "Comment System") &&
			Comment_String(writer, "publicTitle", *opts.title ? opts.title : G_Title) &&
			Comment_String(writer, "defaultAuthor", G_Author) &&
			Comment_Bool(writer, "moderationEnabled", G_Moderation) &&
			Comment_Bool(writer, "showAdminLink", opts.showAdmin) &&
			Comment_Bool(writer, "allowPublicPost", opts.allowPost) &&
			Comment_Int(writer, "pageSize", opts.pageSize) &&
			Comment_String(writer, "moderationMode", opts.moderation) &&
			Comment_Bool(writer, "admin", admin) && Comment_Bool(writer, "contextPartial", !valid) &&
			Comment_String(writer, "contextLabel", label);
	} else if (ok && xrtJsonWriterArray(writer)) {
		int rc = Comment_Rows(writer, &ctx, admin, opts.newest, (int)limit, (page-1)*limit);
		if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
			xrtJsonWriterFree(writer);
			Comment_Reply(resp, NULL, "failed to list comments");
			return;
		}
		ok = rc == SQLITE_DONE && xrtJsonWriterEnd(writer) &&
			Comment_Int(writer, "page", page) && Comment_Int(writer, "pageSize", limit);
	} else ok = false;
	ok = ok && Comment_String(writer, "mountSlotKey", slot) &&
		xrtJsonWriterName(writer, XRT_STR_LITERAL("mountOptions")) && Comment_OptionsValue(writer, &opts) &&
		Comment_String(writer, "sortOrder", opts.newest ? "newest" : "oldest") &&
		Comment_String(writer, "contentPlugin", ctx.plugin) &&
		Comment_Int(writer, meta ? "contentItemId" : "contentId", ctx.id) &&
		Comment_Bool(writer, "contextBound", valid && ctx.id > 0) &&
		(!meta || xrtJsonWriterEnd(writer)) && Comment_Bool(writer, "result", true) && xrtJsonWriterEnd(writer);
	size_t length = 0;
	char* text = ok && xrtJsonWriterFinish(writer) ? xrtJsonWriterTake(writer, &length) : NULL;
	xrtJsonWriterFree(writer);
	Comment_Send(resp, text, length);
}

static void Comment_Post(XS_ResponseObject resp, const xvalue* body, const CommentContext* ctx)
{
	const char* author = ValueHas(body, "author") ? XP_Text(body, "author", SIZE_MAX) : "";
	const char* text = XP_Text(body, "body", SIZE_MAX);
	if (!author || Comment_Blank(text)) { Comment_Reply(resp, NULL, "invalid author or body"); return; }
	if (Comment_Blank(author)) author = G_Author;
	CommentOptions opts = {0};
	Comment_Options(ValueGet(body, "mountOptions"), &opts);
	if (!opts.allowPost) { Comment_Reply(resp, NULL, "public posting is disabled for this mounted thread"); return; }
	/* A client can request review but cannot waive server-side moderation. */
	int status = !G_Moderation && strcmp(opts.moderation, "require-review") != 0;
	sqlite3* db = Comment_Open(SQLITE_OPEN_READWRITE);
	sqlite3_stmt* stmt = XP_SQL(db, "INSERT INTO comment_item(author,body,status,create_time,update_time,"
		"content_plugin,content_item_id) VALUES(?1,?2,?3,?4,?4,?5,?6)");
	bool ok = stmt && sqlite3_bind_text(stmt, 1, author, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 2, text, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 3, status) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 4, XAdmin_UnixNowUs()) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 5, ctx->plugin, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 6, ctx->id) == SQLITE_OK &&
		sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) == 1;
	int64 id = ok ? sqlite3_last_insert_rowid(db) : 0;
	sqlite3_finalize(stmt);
	sqlite3_close(db);
	if (!ok) { Comment_Reply(resp, NULL, "failed to insert comment"); return; }
	xvalue* result = ValueObject();
	ValueSetInt(result, "id", id);
	ValueSetInt(result, "status", status);
	ValueSetText(result, "contentPlugin", ctx->plugin);
	ValueSetInt(result, "contentId", ctx->id);
	Comment_Reply(resp, result, status ? "comment published" : "comment submitted for moderation");
}

static void Comment_Moderate(XS_ResponseObject resp, const xvalue* body, const CommentContext* ctx, bool remove)
{
	int64_t id;
	if (!XP_Int(body, "id", 1, INT64_MAX, &id)) { Comment_Reply(resp, NULL, "id is required"); return; }
	sqlite3* db = Comment_Open(SQLITE_OPEN_READWRITE);
	char sql[256];
	snprintf(sql, sizeof(sql), "UPDATE comment_item SET %s,update_time=?1 WHERE id=?2 AND delete_time=0%s",
		remove ? "delete_time=?1" : "status=1", ctx->id ? " AND content_plugin=?3 AND content_item_id=?4" : "");
	sqlite3_stmt* stmt = XP_SQL(db, sql);
	bool ok = stmt && sqlite3_bind_int64(stmt, 1, XAdmin_UnixNowUs()) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 2, id) == SQLITE_OK &&
		(!ctx->id || (sqlite3_bind_text(stmt, 3, ctx->plugin, -1, SQLITE_STATIC) == SQLITE_OK &&
			sqlite3_bind_int64(stmt, 4, ctx->id) == SQLITE_OK)) &&
		sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) == 1;
	sqlite3_finalize(stmt);
	sqlite3_close(db);
	if (!ok) Comment_Reply(resp, NULL, "comment not found or update failed");
	else Comment_Reply(resp, ValueObject(), remove ? "comment deleted" : "comment approved");
}

static void Comment_Write(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (xsReqMethodID(req) != XHTTP_METHOD_POST) { Comment_Reply(resp, NULL, "method not allowed"); return; }
	const char* action = strrchr(XAdmin_ReqPath(req), '/');
	bool post = !strcmp(action, "/post");
	if (!post && !XAdmin_CheckAdminCSRF(req, session)) { XP_Reply(resp, 403, "CSRF verification failed", NULL); return; }
	xvalue* body = XP_Body(req, 33562624);
	CommentContext ctx = {0};
	if (xrtValueType(body) != XVALUE_OBJECT) Comment_Reply(resp, NULL, "invalid json body");
	else if (!Comment_Context(req, body, &ctx)) Comment_Reply(resp, NULL, "invalid content context");
	else if (post) Comment_Post(resp, body, &ctx);
	else Comment_Moderate(resp, body, &ctx, !strcmp(action, "/delete"));
	xrtValueRelease(body);
}

static void Comment_View(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	bool admin = !strncmp(XAdmin_ReqPath(req), "/admin/", 7);
	char* path = xrtPathJoin(G_CommentRootPath, admin ? "admin.html" : "public.html");
	size_t size = 0;
	bytes html = path ? xrtFileReadAll(path, &size) : NULL;
	xrtFree(path);
	if (html) xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\n", html, size);
	else xsHttpReplyAuto(resp, 500, "Content-Type: text/plain\r\n", "comment page missing", 0);
	xrtFree(html);
}

static int Comment_OnStart(XAdminPluginHandle handle)
{
	if (!Comment_Schema()) return -1;
	const XAdminRouteDecl routes[] = {
		{"/api/plugin/comment-system/meta", Comment_Read},
		{"/api/plugin/comment-system/list", Comment_Read},
		{"/api/plugin/comment-system/post", Comment_Write},
		{"/plugin/comment-system", Comment_View},
		{"/admin/api/plugin/comment-system/meta", Comment_Read, true, true},
		{"/admin/api/plugin/comment-system/list", Comment_Read, true, true},
		{"/admin/api/plugin/comment-system/approve", Comment_Write, true, true},
		{"/admin/api/plugin/comment-system/delete", Comment_Write, true, true},
		{"/admin/view/plugin/comment-system", Comment_View, true, true}
	};
	for (size_t i = 0; i < sizeof(routes)/sizeof(routes[0]); i++) {
		const XAdminRouteDecl* route = &routes[i];
		int rc;
		if (!strcmp(route->path, "/api/plugin/comment-system/list"))
			rc = XAdmin_RegisterParallelReadRoute(handle, route);
		else if (route->admin_only && route->proc == Comment_Write)
			rc = XAdmin_RegisterIsolatedWriteRoute(handle, route);
		else rc = XAdmin_RegisterRoute(handle, route, NULL);
		if (rc != 0) return -1;
	}
	XAdminMenuDecl menu = {0};
	menu.title = "Comments";
	menu.icon = "layui-icon layui-icon-dialogue";
	menu.type = 1;
	menu.open_type = "_iframe";
	menu.href = "/admin/view/plugin/comment-system";
	menu.sort = 990080;
	menu.visible = true;
	menu.remark = "Comment capability provider";
	int rc = XAdmin_RegisterMenu(handle, &menu, NULL, NULL);
	if (!rc) G_Readers = xrtSemCreate(3, 3);
	return rc;
}

static void Comment_OnStop(XAdminPluginHandle handle)
{
	(void)handle;
	if (G_Readers) xrtSemDestroy(G_Readers);
	G_Readers = NULL;
}

static int Comment_OnConfigChanged(XAdminPluginHandle handle, xvalue* config)
{
	(void)handle;
	const char* title = XP_Text(config, "publicTitle", sizeof(G_Title)-1);
	const char* author = XP_Text(config, "defaultAuthor", sizeof(G_Author)-1);
	strcpy(G_Title, Comment_Blank(title) ? "Comments" : title);
	strcpy(G_Author, Comment_Blank(author) ? "Guest" : author);
	G_Moderation = Comment_Flag(config, "moderationEnabled");
	return 0;
}

static const XAdminPluginDescriptor G_CommentPlugin = {
	XADMIN_ABI_VERSION, sizeof(XAdminPluginDescriptor),
	"comment-system", "0.1.0", "Comment System",
	NULL, NULL, Comment_OnStart, Comment_OnConfigChanged, NULL, Comment_OnStop, NULL
};

XADMIN_DECLARE_PLUGIN(G_CommentPlugin)
