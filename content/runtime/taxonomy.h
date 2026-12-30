/* Compile once in each taxonomy package. The package supplies its own SQL identifiers. */
#include "pack_http.h"

#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
#include "packs/content.audit-log/native/audit_log.h"
#endif

enum TaxStatement {
	TAX_LIST, TAX_ADMIN_LIST, TAX_GET, TAX_BY_SLUG, TAX_FIND, TAX_FIND_SLUG, TAX_CONTENT,
	TAX_INSERT, TAX_UPDATE, TAX_DELETE, TAX_ENABLE,
	TAX_LINKS, TAX_LINK, TAX_ADD_LINK, TAX_DELETE_LINK, TAX_REMOVE_ENTITY, TAX_REMOVE_CONTENT,
	TAX_ENTITY_LINKS, TAX_CONTENT_LINKS,
	TAX_TOTALS, TAX_LINK_COUNT, TAX_STATUS_STATS, TAX_TOP,
#if TAX_IS_TOPIC
	TAX_SORT,
#else
	TAX_INLINE, TAX_MERGE, TAX_MERGE_INCOMPLETE,
#endif
	TAX_STATEMENT_COUNT
};

#define TAX_SELECT "SELECT id," TAX_NAME ",slug," TAX_DESCRIPTION "," TAX_COVER_SELECT ",sort,status,content_count,create_time FROM " TAX_TABLE
#define TAX_LINK_SELECT "SELECT r.id,r." TAX_FOREIGN ",coalesce(t." TAX_NAME ",''),r.content_id,coalesce(c.title,''),r.sort,r.create_time FROM " \
	TAX_RELATION " r LEFT JOIN " TAX_TABLE " t ON t.id=r." TAX_FOREIGN " LEFT JOIN content_item c ON c.id=r.content_id"

static const char* const TaxSql[TAX_STATEMENT_COUNT] = {
	[TAX_LIST] = TAX_SELECT " WHERE delete_time=0 AND status=1 ORDER BY sort,id LIMIT ?1",
	[TAX_ADMIN_LIST] = TAX_SELECT " WHERE delete_time=0 ORDER BY sort,id LIMIT ?1",
	[TAX_GET] = TAX_SELECT " WHERE id=?1 AND status=1 AND delete_time=0",
	[TAX_BY_SLUG] = TAX_SELECT " WHERE slug=?1 AND status=1 AND delete_time=0",
	[TAX_FIND] = "SELECT 1 FROM " TAX_TABLE " WHERE id=?1 AND delete_time=0",
	[TAX_FIND_SLUG] = "SELECT id FROM " TAX_TABLE " WHERE slug=?1 AND delete_time=0",
	[TAX_CONTENT] = "SELECT 1 FROM content_item WHERE id=?1 AND delete_time=0",
	[TAX_INSERT] = "INSERT INTO " TAX_TABLE "(" TAX_NAME ",slug," TAX_DESCRIPTION TAX_COVER_COLUMN ",sort,status,create_time,update_time) "
		"VALUES(?1,?2,?3" TAX_COVER_BIND ",?5,?6,?7,?7)",
	[TAX_UPDATE] = "UPDATE " TAX_TABLE " SET " TAX_NAME "=?1,slug=?2," TAX_DESCRIPTION "=?3" TAX_COVER_UPDATE
		",sort=?5,status=?6,update_time=?7 WHERE id=?8 AND delete_time=0",
	[TAX_DELETE] = "UPDATE " TAX_TABLE " SET delete_time=?2,update_time=?2 WHERE id=?1 AND delete_time=0",
	[TAX_ENABLE] = "UPDATE " TAX_TABLE " SET status=?2,update_time=?3 WHERE id=?1 AND delete_time=0",
	[TAX_LINKS] = TAX_LINK_SELECT " WHERE (?2<=0 OR r." TAX_FOREIGN "=?2) AND (?3<=0 OR r.content_id=?3) " TAX_ADMIN_LINK_ORDER " LIMIT ?1",
	[TAX_LINK] = "SELECT 1 FROM " TAX_RELATION " WHERE " TAX_FOREIGN "=?1 AND content_id=?2",
	[TAX_ADD_LINK] = "INSERT INTO " TAX_RELATION "(" TAX_FOREIGN ",content_id,sort,create_time) VALUES(?1,?2,?3,?4) ON CONFLICT DO NOTHING",
	[TAX_DELETE_LINK] = "DELETE FROM " TAX_RELATION " WHERE id=?1",
	[TAX_REMOVE_ENTITY] = "DELETE FROM " TAX_RELATION " WHERE " TAX_FOREIGN "=?1",
	[TAX_REMOVE_CONTENT] = "DELETE FROM " TAX_RELATION " WHERE content_id=?1",
	[TAX_ENTITY_LINKS] = "SELECT 1 FROM " TAX_RELATION " WHERE " TAX_FOREIGN "=?1 LIMIT 1",
	[TAX_CONTENT_LINKS] = "SELECT 1 FROM " TAX_RELATION " WHERE content_id=?1 LIMIT 1",
	[TAX_TOTALS] = "SELECT count(*),coalesce(sum(status=1),0),coalesce(sum(status<>1),0),coalesce(sum(content_count),0),"
		"coalesce(max(update_time),0) FROM " TAX_TABLE " WHERE delete_time=0",
	[TAX_LINK_COUNT] = "SELECT count(*) FROM " TAX_RELATION,
	[TAX_STATUS_STATS] = "SELECT status,count(*),coalesce(max(update_time),0) FROM " TAX_TABLE " WHERE delete_time=0 GROUP BY status ORDER BY status DESC",
	[TAX_TOP] = "SELECT id," TAX_NAME ",slug,content_count,content_count,status,update_time FROM " TAX_TABLE
		" WHERE delete_time=0 ORDER BY content_count DESC,id LIMIT ?1",
#if TAX_IS_TOPIC
	[TAX_SORT] = "UPDATE " TAX_RELATION " SET sort=?2 WHERE id=?1",
#else
	[TAX_INLINE] = "INSERT INTO " TAX_TABLE "(name,slug,create_time,update_time) VALUES(?1,?1,?2,?2) ON CONFLICT DO NOTHING",
	[TAX_MERGE] = "INSERT INTO " TAX_RELATION "(" TAX_FOREIGN ",content_id,sort,create_time) SELECT ?2,content_id,sort,create_time FROM "
		TAX_RELATION " WHERE " TAX_FOREIGN "=?1 ON CONFLICT DO NOTHING",
	[TAX_MERGE_INCOMPLETE] = "SELECT 1 FROM content_tag src WHERE src.tag_id=?1 AND NOT EXISTS(SELECT 1 FROM content_tag dst "
		"WHERE dst.tag_id=?2 AND dst.content_id=src.content_id) LIMIT 1",
#endif
};

static struct {
	sqlite3* db;
	sqlite3_stmt* stmt[TAX_STATEMENT_COUNT];
	ContentPublicQuery contents;
	int contentsId, contentsLimit;
	int maxList, maxContents, maxLinks, maxBatch, maxBody, maxBind;
	bool mode;
} Tax;

bool TAX_FUNCTION(Configure)(const xvalue* options)
{
	Tax.maxList = Pack_Limit(ValueInt(options, "maxPublicListRows"), 500, 1000);
	Tax.maxContents = Pack_Limit(ValueInt(options, "maxPublicContentRows"), 200, 1000);
	Tax.maxLinks = Pack_Limit(ValueInt(options, "maxAdminLinkRows"), 500, 1000);
	Tax.maxBatch = Pack_Limit(ValueInt(options, "maxBatchRows"), 100, 1000);
	Tax.maxBody = Pack_Limit(ValueInt(options, "maxRequestBytes"), 65536, 262144);
#if TAX_IS_TOPIC
	const char* mode = ValueText(options, "mode");
	Tax.mode = !mode || !strcmp(mode, "single");
	Tax.maxBind = Pack_Limit(ValueInt(options, "maxBindContents"), 200, 1000);
#else
	Tax.mode = ValueBool(options, "allowCreateInline");
	Tax.maxBind = Pack_Limit(ValueInt(options, "maxTags"), 0, 100);
#endif
	return true;
}

bool TAX_FUNCTION(Start)(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	Tax.db = db;
	for (size_t i = 0; i < TAX_STATEMENT_COUNT; i++) {
		Tax.stmt[i] = XP_SQL(db, TaxSql[i]);
		if (!Tax.stmt[i]) return false;
	}
	if (!Content_PreparePublicContentQuery(&Tax.contents,
		" JOIN " TAX_RELATION " AS rel ON rel.content_id=content_item.id",
		" AND rel." TAX_FOREIGN "=:term AND EXISTS(SELECT 1 FROM " TAX_TABLE " WHERE id=:term AND status=1 AND delete_time=0)"
		TAX_PUBLIC_ORDER " LIMIT :limit")) return false;
	Tax.contentsId = sqlite3_bind_parameter_index(Tax.contents.statement, ":term");
	Tax.contentsLimit = sqlite3_bind_parameter_index(Tax.contents.statement, ":limit");
	char* href = xrtFormat("/admin/view/plugin/%s/pack/content_" TAX_KIND, xid);
	XAdminMenuDecl menu = {.key = "content." TAX_KIND, .title = TAX_TITLE,
		.type = 1, .open_type = "_component", .href = href, .sort = TAX_MENU_SORT, .visible = true};
	bool ok = href && Tax.contentsId > 0 && Tax.contentsLimit > 0 && Content_RegisterPackMenu(handle, &menu) == 0;
	xrtFree(href);
	return ok;
}

void TAX_FUNCTION(Stop)(void)
{
	for (size_t i = 0; i < TAX_STATEMENT_COUNT; i++) sqlite3_finalize(Tax.stmt[i]);
	sqlite3_finalize(Tax.contents.statement);
	memset(&Tax, 0, sizeof(Tax));
}

static bool Tax_ExecOne(enum TaxStatement kind, int64 id)
{
	sqlite3_stmt* stmt = Tax.stmt[kind];
	return Pack_Done(stmt, Pack_BindInt(stmt, 1, id));
}

static bool Tax_Exists(enum TaxStatement kind, int64 id)
{
	if (id <= 0) return false;
	sqlite3_stmt* stmt = Tax.stmt[kind];
	bool found = Pack_BindInt(stmt, 1, id) && sqlite3_step(stmt) == SQLITE_ROW;
	Pack_Reset(stmt);
	return found;
}

static bool Tax_ClearLinks(bool byTerm, int64 id, int64* removed)
{
	if (!Tax_ExecOne(byTerm ? TAX_REMOVE_ENTITY : TAX_REMOVE_CONTENT, id)) return false;
	int64 changes = sqlite3_changes(Tax.db);
	sqlite3_stmt* stmt = Tax.stmt[byTerm ? TAX_ENTITY_LINKS : TAX_CONTENT_LINKS];
	bool empty = Pack_BindInt(stmt, 1, id) && sqlite3_step(stmt) == SQLITE_DONE;
	Pack_Reset(stmt);
	if (empty && removed) *removed += changes;
	return empty;
}

const char* TAX_FUNCTION(AfterWrite)(sqlite3* db, const ContentMutation* mutation)
{
	if (mutation->kind != CONTENT_REMOVE_ITEM) return NULL;
	return db == Tax.db && Tax_ClearLinks(false, mutation->id, NULL) ? NULL : "could not remove " TAX_KIND " relations";
}

static bool Tax_Audit(int64 id, const char* action, const char* summary, XS_RequestObject req, xvalue* session)
{
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
	return AuditLog_Record(TAX_KIND, id, action, summary, NULL, req, session);
#else
	(void)id; (void)action; (void)summary; (void)req; (void)session;
	return true;
#endif
}

static bool Tax_Blank(const char* text)
{
	return !text || text[strspn(text, " \t\r\n")] == '\0';
}

static xvalue* Tax_ReadLabel(sqlite3_stmt* stmt, bool mask)
{
	xvalue* row = ValueObject();
	bool ok = row && ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0)) &&
		ValueSetText(row, TAX_NAME, (const char*)sqlite3_column_text(stmt, 1)) &&
		ValueSetText(row, "slug", (const char*)sqlite3_column_text(stmt, 2)) &&
		ValueSetText(row, TAX_DESCRIPTION, (const char*)sqlite3_column_text(stmt, 3)) &&
#if TAX_IS_TOPIC
		ValueSetText(row, "cover", (const char*)sqlite3_column_text(stmt, 4)) &&
#endif
		ValueSetInt(row, "sort", sqlite3_column_int64(stmt, 5)) && ValueSetInt(row, "status", sqlite3_column_int64(stmt, 6)) &&
		ValueSetInt(row, "contentCount", mask ? 0 : sqlite3_column_int64(stmt, 7)) && ValueSetInt(row, "createTime", sqlite3_column_int64(stmt, 8)) &&
		(!mask || ValueSetBool(row, "contentCountHiddenByAccess", true));
	if (ok) return row;
	xrtValueRelease(row);
	return NULL;
}

static void Tax_List(XS_RequestObject req, XS_ResponseObject resp, bool admin)
{
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int limit = Pack_Limit(Pack_Query(req, "limit", Tax.maxList), Tax.maxList, Tax.maxList);
	sqlite3_stmt* stmt = Tax.stmt[admin ? TAX_ADMIN_LIST : TAX_LIST];
	xvalue* rows = ValueArray(), *result = ValueObject();
	bool ok = rows && result && Pack_BindInt(stmt, 1, limit);
	bool mask = !admin && Content_PublicCountsHidden();
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = Tax_ReadLabel(stmt, mask);
		ok = row && ValueArrayOwn(rows, row);
	}
	Pack_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetInt(result, "limit", limit) && ValueSetInt(result, "maxPublicListRows", Tax.maxList) &&
		ValueSetRef(result, "data", rows);
	xrtValueRelease(rows);
	Pack_Reply(resp, ok ? 200 : 500, result, ok, ok ? "ok" : "could not read " TAX_KIND " list");
}

void TAX_FUNCTION(List)(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{ (void)s; (void)h; (void)session; Tax_List(req, resp, false); }

void TAX_FUNCTION(AdminList)(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{ (void)s; (void)h; (void)session; Tax_List(req, resp, true); }

bool TAX_FUNCTION(IndexData)(xvalue* page)
{
	int64 selected = ValueInt(page, TAX_FOREIGN_JSON);
	xvalue* options = ValueArray();
	sqlite3_stmt* stmt = Tax.stmt[TAX_LIST];
	bool ok = options && Pack_BindInt(stmt, 1, Tax.maxList);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		int64 id = sqlite3_column_int64(stmt, 0);
		xvalue* row = ValueObject();
		ok = row && ValueSetInt(row, "id", id) && ValueSetBool(row, "selected", id == selected) &&
			ValueSetText(row, "label", (const char*)sqlite3_column_text(stmt, 1)) && ValueArrayRef(options, row);
		xrtValueRelease(row);
	}
	Pack_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetRef(page, TAX_OPTION_KEY, options);
	xrtValueRelease(options);
	return ok;
}

void TAX_FUNCTION(Detail)(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)s; (void)h; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 id = Pack_Query(req, "id", 0);
	char local[512];
	char* slug = id > 0 ? NULL : Core_QueryText(req, "slug", local, sizeof(local));
	sqlite3_stmt* stmt = Tax.stmt[id > 0 ? TAX_GET : TAX_BY_SLUG];
	bool bound = id > 0 ? Pack_BindInt(stmt, 1, id) : slug && *slug && Pack_BindText(stmt, 1, slug);
	xvalue* row = bound && sqlite3_step(stmt) == SQLITE_ROW ? Tax_ReadLabel(stmt, Content_PublicCountsHidden()) : NULL;
	Pack_Reset(stmt);
	if (slug && slug != local) xrtFree(slug);
	xvalue* result = row ? ValueObject() : NULL;
	bool ok = result && ValueSetRef(result, "data", row);
	xrtValueRelease(row);
	Pack_Reply(resp, 200, result, ok, ok ? "ok" : TAX_KIND " not found");
}

void TAX_FUNCTION(Contents)(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)s; (void)h;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 id = Pack_Query(req, TAX_FOREIGN_JSON, 0);
	if (id <= 0) { Pack_Reply(resp, 200, NULL, false, "missing " TAX_FOREIGN_JSON); return; }
	int limit = Pack_Limit(Pack_Query(req, "limit", Tax.maxContents), Tax.maxContents, Tax.maxContents);
	xvalue* rows = ValueArray(), *result = ValueObject();
	sqlite3_stmt* stmt = Tax.contents.statement;
	bool bound = rows && result && Pack_BindInt(stmt, Tax.contentsId, id) && Pack_BindInt(stmt, Tax.contentsLimit, limit);
	bool ok = bound && Content_RunPublicQuery(&Tax.contents, req, session, Content_CollectPublicItems, rows) &&
		ValueSetInt(result, "limit", limit) && ValueSetInt(result, "maxPublicContentRows", Tax.maxContents) && ValueSetRef(result, "data", rows);
	if (!bound) Pack_Reset(stmt);
	xrtValueRelease(rows);
	Pack_Reply(resp, ok ? 200 : 500, result, ok, ok ? "ok" : "could not read " TAX_KIND " contents");
}

void TAX_FUNCTION(Links)(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)s; (void)h; (void)session;
	static const char* const keys[] = {"id", TAX_FOREIGN_JSON, TAX_FOREIGN_NAME, "contentId", "contentTitle", "sort", "createTime"};
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 term = Pack_Query(req, TAX_FOREIGN_JSON, 0), content = Pack_Query(req, "contentId", 0);
	int limit = Pack_Limit(Pack_Query(req, "limit", Tax.maxLinks), Tax.maxLinks, Tax.maxLinks);
	xvalue* rows = ValueArray(), *result = ValueObject();
	sqlite3_stmt* stmt = Tax.stmt[TAX_LINKS];
	bool ok = rows && result && Pack_BindInt(stmt, 1, limit) && Pack_BindInt(stmt, 2, term) && Pack_BindInt(stmt, 3, content) &&
		Pack_ReadRows(stmt, rows, keys, sizeof(keys) / sizeof(*keys), (1u << 2) | (1u << 4)) &&
		ValueSetInt(result, "limit", limit) && ValueSetInt(result, "maxAdminLinkRows", Tax.maxLinks) && ValueSetRef(result, "data", rows);
	Pack_Reset(stmt);
	xrtValueRelease(rows);
	Pack_Reply(resp, ok ? 200 : 500, result, ok, ok ? "ok" : "could not read " TAX_KIND " relations");
}

void TAX_FUNCTION(Stats)(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)s; (void)h; (void)session;
	static const char* const totals[] = {"totalCount", "enabledCount", "disabledCount", "totalContentCount", "lastUpdateTime"};
	static const char* const statuses[] = {"status", "count", "lastUpdateTime"};
	static const char* const ranking[] = {TAX_FOREIGN_JSON, TAX_NAME, "slug", "contentCount", "linkCount", "status", "updateTime"};
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	xvalue* result = ValueObject(), *data = ValueObject(), *status = ValueArray(), *top = ValueArray();
	sqlite3_stmt* a = Tax.stmt[TAX_TOTALS], *b = Tax.stmt[TAX_LINK_COUNT], *c = Tax.stmt[TAX_STATUS_STATS], *d = Tax.stmt[TAX_TOP];
	int limit = Tax.maxLinks;
	bool ok = result && data && status && top && sqlite3_step(a) == SQLITE_ROW && Pack_ReadColumns(data, a, totals, 5, 0) &&
		Pack_SetTime(data, "lastUpdateTimeText", sqlite3_column_int64(a, 4)) && sqlite3_step(b) == SQLITE_ROW &&
		ValueSetInt(data, "relationCount", sqlite3_column_int64(b, 0)) && Pack_ReadRows(c, status, statuses, 3, 0) &&
		Pack_BindInt(d, 1, limit) && Pack_ReadRows(d, top, ranking, 7, (1u << 1) | (1u << 2)) &&
		ValueSetInt(data, "topStatLimit", limit) && ValueSetRef(data, "statusStats", status) &&
		ValueSetRef(data, TAX_TOP_JSON, top) && ValueSetRef(result, "data", data);
	Pack_Reset(d); Pack_Reset(c); Pack_Reset(b); Pack_Reset(a);
	xrtValueRelease(top); xrtValueRelease(status); xrtValueRelease(data);
	Pack_Reply(resp, ok ? 200 : 500, result, ok, ok ? "ok" : "could not read " TAX_KIND " statistics");
}

static xvalue* Tax_Body(XS_RequestObject req, XS_ResponseObject resp)
{
	return Pack_Body(req, resp, Tax.maxBody, TAX_KIND " request body is too large");
}

void TAX_FUNCTION(Save)(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)s; (void)h;
	xvalue* body = Tax_Body(req, resp);
	if (!body) return;
	int64 id = ValueInt(body, "id"), now = xrtNow();
	const char* title = Content_FormText(body, TAX_NAME), *slug = Content_FormText(body, "slug");
	const char* info = Content_FormText(body, TAX_DESCRIPTION);
	const char* cover = TAX_IS_TOPIC ? Content_FormText(body, "cover") : "";
	bool create = id <= 0;
	const char* error = Tax_Blank(title) ? TAX_NAME " is required" :
		!slug || !info || !cover ? "invalid " TAX_KIND " text" : NULL;
	if (!error && !Pack_Exec(Tax.db, "BEGIN IMMEDIATE")) error = TAX_KIND " save failed";
	if (!error) {
		sqlite3_stmt* stmt = Tax.stmt[create ? TAX_INSERT : TAX_UPDATE];
		bool bound = Pack_BindText(stmt, 1, title) && Pack_BindText(stmt, 2, Tax_Blank(slug) ? title : slug) && Pack_BindText(stmt, 3, info) &&
#if TAX_IS_TOPIC
			Pack_BindText(stmt, 4, cover) &&
#endif
			Pack_BindInt(stmt, 5, ValueInt(body, "sort")) && Pack_BindInt(stmt, 6, ValueInt(body, "status") != 0) && Pack_BindInt(stmt, 7, now) &&
			(create || Pack_BindInt(stmt, 8, id));
		bool ok = Pack_Done(stmt, bound) && sqlite3_changes(Tax.db) == 1;
		if (ok && create) id = sqlite3_last_insert_rowid(Tax.db);
		if (!Pack_Commit(Tax.db, ok && Tax_Audit(id, create ? TAX_KIND ".create" : TAX_KIND ".update", title, req, session))) error = TAX_KIND " save failed";
	}
	xrtValueRelease(body);
	xvalue* result = error ? NULL : ValueObject();
	bool ok = result && ValueSetInt(result, "id", id);
	Pack_Reply(resp, 200, result, ok, error ? error : ok ? "saved" : "could not build response");
}

static bool Tax_DeleteLabel(int64 id, int64 now)
{
	sqlite3_stmt* stmt = Tax.stmt[TAX_DELETE];
	return Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindInt(stmt, 2, now)) && sqlite3_changes(Tax.db) == 1;
}

static void Tax_Remove(XS_RequestObject req, XS_ResponseObject resp, xvalue* session, bool link)
{
	xvalue* body = Tax_Body(req, resp);
	if (!body) return;
	int64 id = ValueInt(body, "id");
	xrtValueRelease(body);
	if (id <= 0) { Pack_Reply(resp, 200, NULL, false, "missing id"); return; }
	if (!Pack_Exec(Tax.db, "BEGIN IMMEDIATE")) { Pack_Reply(resp, 200, NULL, false, "could not begin " TAX_KIND " transaction"); return; }
	bool ok = link ? Tax_ExecOne(TAX_DELETE_LINK, id) && sqlite3_changes(Tax.db) == 1 :
		Tax_DeleteLabel(id, xrtNow()) && Tax_ClearLinks(true, id, NULL);
	ok = Pack_Commit(Tax.db, ok && Tax_Audit(id, link ? TAX_KIND ".unbind" : TAX_KIND ".delete", link ? "unbind" : "delete", req, session));
	xvalue* result = ok && link ? ValueObject() : NULL;
	if (result) ValueSetBool(result, "counterRefreshed", true);
	Pack_Reply(resp, 200, result, ok, ok ? "deleted" : TAX_KIND " delete failed");
}

void TAX_FUNCTION(Delete)(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{ (void)s; (void)h; Tax_Remove(req, resp, session, false); }

void TAX_FUNCTION(Unbind)(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{ (void)s; (void)h; Tax_Remove(req, resp, session, true); }

void TAX_FUNCTION(Page)(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)s; (void)h; (void)session;
	if (Pack_Method(req, resp, XHTTP_METHOD_GET)) xsHttpReplyAuto(resp, 200,
		"Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\n", TAX_PAGE, strlen(TAX_PAGE));
}

static bool Tax_AddLink(int64 term, int64 content, size_t order, int64 now, int64* inserted)
{
	sqlite3_stmt* stmt = Tax.stmt[TAX_ADD_LINK];
	if (!Pack_Done(stmt, Pack_BindInt(stmt, 1, term) && Pack_BindInt(stmt, 2, content) &&
		Pack_BindInt(stmt, 3, (int64)order) && Pack_BindInt(stmt, 4, now))) return false;
	if (sqlite3_changes(Tax.db) == 1) { (*inserted)++; return true; }
	stmt = Tax.stmt[TAX_LINK];
	bool duplicate = Pack_BindInt(stmt, 1, term) && Pack_BindInt(stmt, 2, content) && sqlite3_step(stmt) == SQLITE_ROW;
	Pack_Reset(stmt);
	return duplicate;
}

#if !TAX_IS_TOPIC
static int64 Tax_EnsureName(const char* name, int64 now)
{
	sqlite3_stmt* stmt = Tax.stmt[TAX_INLINE];
	if (!Pack_Done(stmt, Pack_BindText(stmt, 1, name) && Pack_BindInt(stmt, 2, now))) return 0;
	stmt = Tax.stmt[TAX_FIND_SLUG];
	int64 id = Pack_BindText(stmt, 1, name) && sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : 0;
	Pack_Reset(stmt);
	return id;
}
#endif

static void Tax_Bind(XS_RequestObject req, XS_ResponseObject resp, xvalue* session, bool byTerm)
{
	xvalue* body = Tax_Body(req, resp);
	if (!body) return;
	int64 parent = ValueInt(body, byTerm ? TAX_FOREIGN_JSON : "contentId"), now = xrtNow();
	const xvalue* ids = ValueGet(body, byTerm ? "contentIds" : TAX_IDS_JSON);
	const char* error = parent <= 0 ? (byTerm ? "missing " TAX_FOREIGN_JSON : "contentId is required") :
		ids && xrtValueType(ids) != XVALUE_ARRAY ? "relation IDs must be an array" : NULL;
	size_t count = ValueCount(ids);
#if !TAX_IS_TOPIC
	const xvalue* names = ValueGet(body, "tagNames");
	if (!names) names = ValueGet(body, "tags");
	if (!error && names && xrtValueType(names) != XVALUE_ARRAY) error = "tagNames must be an array";
	size_t namesCount = 0;
	for (size_t i = 0; !error && i < ValueCount(names); i++) if (!Tax_Blank(ValueTextOf(xrtValueArrayGet(names, i)))) namesCount++;
	if (!error && namesCount && !Tax.mode) error = "inline tag creation is disabled";
	count += namesCount;
#endif
	if (!error && Tax.maxBind && count > (size_t)Tax.maxBind) error = TAX_KIND " binding exceeds configured limit";
	if (!error && !Pack_Exec(Tax.db, "BEGIN IMMEDIATE")) error = TAX_KIND " bind transaction failed";
	int64 deleted = 0, inserted = 0;
	if (!error) {
		bool ok = Tax_Exists(byTerm ? TAX_FIND : TAX_CONTENT, parent) && Tax_ClearLinks(byTerm, parent, &deleted);
		for (size_t i = 0; ok && i < ValueCount(ids); i++) {
			int64 id = ValueArrayInt(ids, i);
			if (id <= 0) continue;
			ok = Tax_Exists(byTerm ? TAX_CONTENT : TAX_FIND, id);
#if TAX_IS_TOPIC
			if (ok && byTerm && Tax.mode) ok = Tax_ClearLinks(false, id, &deleted);
#endif
		}
		for (size_t i = 0; ok && i < ValueCount(ids); i++) {
			int64 id = ValueArrayInt(ids, i);
			if (id > 0) ok = Tax_AddLink(byTerm ? parent : id, byTerm ? id : parent, i, now, &inserted);
		}
#if !TAX_IS_TOPIC
		size_t order = ValueCount(ids);
		for (size_t i = 0; ok && i < ValueCount(names); i++) {
			const char* name = ValueTextOf(xrtValueArrayGet(names, i));
			if (Tax_Blank(name)) continue;
			int64 id = Tax_EnsureName(name, now);
			ok = id > 0 && Tax_AddLink(id, parent, order++, now, &inserted);
		}
#endif
		if (!Pack_Commit(Tax.db, ok && (count == 0 || inserted > 0) &&
			Tax_Audit(parent, TAX_KIND ".bind", "replace relations", req, session))) error = TAX_KIND " bind failed";
	}
	xrtValueRelease(body);
	xvalue* result = error ? NULL : ValueObject();
	bool ok = result && ValueSetInt(result, "deletedCount", deleted) && ValueSetInt(result, "insertedCount", inserted);
	Pack_Reply(resp, 200, result, ok, error ? error : ok ? "bound" : "could not build response");
}

void TAX_FUNCTION(BindContent)(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{ (void)s; (void)h; Tax_Bind(req, resp, session, false); }

void TAX_FUNCTION(Batch)(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)s; (void)h;
	xvalue* body = Tax_Body(req, resp);
	if (!body) return;
	const xvalue* ids = ValueGet(body, "ids");
	size_t count = ValueCount(ids), success = 0;
	bool enabled = !ValueHas(body, "status") || ValueInt(body, "status") != 0;
	const char* error = xrtValueType(ids) != XVALUE_ARRAY || !count ? "ids array is required" :
		count > (size_t)Tax.maxBatch ? TAX_KIND " batch rows exceeded configured limit" : NULL;
	xvalue* result = error ? NULL : ValueObject(), *rows = error ? NULL : ValueArray();
	if (!error && (!result || !rows || !Pack_Exec(Tax.db, "BEGIN IMMEDIATE"))) error = TAX_KIND " batch transaction failed";
	if (!error) {
		int64 now = xrtNow();
		sqlite3_stmt* stmt = Tax.stmt[TAX_ENABLE];
		bool ok = true;
		for (size_t i = 0; ok && i < count; i++) {
			int64 id = ValueArrayInt(ids, i);
			if (id > 0) ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindInt(stmt, 2, enabled) && Pack_BindInt(stmt, 3, now));
			bool changed = ok && id > 0 && sqlite3_changes(Tax.db) == 1;
			success += changed;
			xvalue* row = ValueObject();
			ok = ok && row && ValueSetInt(row, "id", id) && ValueSetBool(row, "ok", changed) &&
				ValueSetText(row, "message", changed ? "updated" : TAX_KIND " not found") && ValueArrayRef(rows, row);
			xrtValueRelease(row);
		}
		ok = ok && ValueSetInt(result, "status", enabled) && ValueSetInt(result, "totalCount", count) &&
			ValueSetInt(result, "successCount", success) && ValueSetInt(result, "failCount", count - success) && ValueSetRef(result, "data", rows);
		if (!Pack_Commit(Tax.db, ok && (!success || Tax_Audit(0, TAX_KIND ".batch-status", "batch update status", req, session))))
			error = TAX_KIND " batch failed";
	}
	xrtValueRelease(rows);
	xrtValueRelease(body);
	Pack_Reply(resp, 200, result, !error, error ? error : "updated");
}

#if TAX_IS_TOPIC
void TAX_FUNCTION(BindTerm)(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{ (void)s; (void)h; Tax_Bind(req, resp, session, true); }

void TAX_FUNCTION(Sort)(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)s; (void)h;
	xvalue* body = Tax_Body(req, resp);
	if (!body) return;
	const xvalue* items = ValueGet(body, "items");
	size_t total = ValueCount(items), updated = 0;
	const char* error = xrtValueType(items) != XVALUE_ARRAY || !total ? "items array is required" : total > 500 ? "items count must be <= 500" : NULL;
	if (!error && !Pack_Exec(Tax.db, "BEGIN IMMEDIATE")) error = "topic content sort transaction failed";
	if (!error) {
		sqlite3_stmt* stmt = Tax.stmt[TAX_SORT];
		bool ok = true;
		for (size_t i = 0; ok && i < total; i++) {
			const xvalue* item = xrtValueArrayGet(items, i);
			int64 id = ValueInt(item, "id");
			if (id <= 0) continue;
			ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindInt(stmt, 2, ValueInt(item, "sort")));
			if (ok) updated += sqlite3_changes(Tax.db);
		}
		if (!Pack_Commit(Tax.db, ok && updated > 0 && Tax_Audit(0, "topic.content.sort", "arrange topic contents", req, session)))
			error = "topic content sort failed";
	}
	xrtValueRelease(body);
	xvalue* result = error ? NULL : ValueObject();
	bool ok = result && ValueSetInt(result, "updatedCount", updated) && ValueSetInt(result, "itemCount", total);
	Pack_Reply(resp, 200, result, ok, error ? error : ok ? "sorted" : "could not build response");
}
#else
void TAX_FUNCTION(Merge)(XS_ServerObject s, XS_HostObject h, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)s; (void)h;
	xvalue* body = Tax_Body(req, resp);
	if (!body) return;
	int64 source = ValueInt(body, "sourceTagId"), target = ValueInt(body, "targetTagId");
	bool deleteSource = !ValueHas(body, "deleteSource") || ValueBool(body, "deleteSource");
	xrtValueRelease(body);
	const char* error = source <= 0 || target <= 0 || source == target ? "sourceTagId and targetTagId must be different" : NULL;
	if (!error && !Pack_Exec(Tax.db, "BEGIN IMMEDIATE")) error = "tag merge transaction failed";
	int64 moved = 0, deleted = 0;
	if (!error) {
		sqlite3_stmt* stmt = Tax.stmt[TAX_MERGE];
		bool ok = Tax_Exists(TAX_FIND, source) && Tax_Exists(TAX_FIND, target) &&
			Pack_Done(stmt, Pack_BindInt(stmt, 1, source) && Pack_BindInt(stmt, 2, target));
		if (ok) moved = sqlite3_changes(Tax.db);
		stmt = Tax.stmt[TAX_MERGE_INCOMPLETE];
		ok = ok && Pack_BindInt(stmt, 1, source) && Pack_BindInt(stmt, 2, target) && sqlite3_step(stmt) == SQLITE_DONE;
		Pack_Reset(stmt);
		ok = ok && Tax_ClearLinks(true, source, &deleted);
		if (!Pack_Commit(Tax.db, ok && (!deleteSource || Tax_DeleteLabel(source, xrtNow())) &&
			Tax_Audit(target, "tag.merge", "merge tags", req, session))) error = "tag merge failed";
	}
	xvalue* result = error ? NULL : ValueObject();
	bool ok = result && ValueSetInt(result, "sourceTagId", source) && ValueSetInt(result, "targetTagId", target) &&
		ValueSetInt(result, "movedCount", moved) && ValueSetInt(result, "deletedBindingCount", deleted) && ValueSetBool(result, "sourceDeleted", deleteSource);
	Pack_Reply(resp, 200, result, ok, error ? error : ok ? "merged" : "could not build response");
}
#endif
