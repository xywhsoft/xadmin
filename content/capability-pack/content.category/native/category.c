#include "category_internal.h"
#include "util.h"
#include <string.h>

#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
#include "packs/content.audit-log/native/audit_log.h"
#endif
#ifdef XADMIN_CAP_CONTENT_SEO
#include "packs/content.seo/native/seo.h"
#endif

extern const char CategoryPage[];
CategoryState Category;

#define CAT_COLUMNS "SELECT c.id,c.parent_id,c.title,c.slug,c.path,c.level,c.sort,c.status,c.description,c.cover_url," \
	"c.template_key,c.seo_title,c.seo_keywords,c.seo_description,c.create_time,c.update_time,"
#define CAT_COUNT_ITEMS "(SELECT count(*) FROM content_item i WHERE i.category_id=c.id AND i.delete_time=0"
#define CAT_COUNT_CHILDREN "(SELECT count(*) FROM content_category child WHERE child.parent_id=c.id AND child.delete_time=0"
#define CAT_ADMIN_ROW CAT_COLUMNS CAT_COUNT_ITEMS ")," CAT_COUNT_CHILDREN ") FROM content_category c WHERE c.delete_time=0"
#define CAT_PUBLIC_ROW CAT_COLUMNS "CASE WHEN ?1 IS NULL THEN 0 ELSE " CAT_COUNT_ITEMS " AND i.is_draft=0 AND i.status>=?1) END," \
	CAT_COUNT_CHILDREN " AND child.status=1) FROM content_category c WHERE c.delete_time=0 AND c.status=1"
#define CAT_MISSING_LINK "i.category_id>0 AND i.delete_time=0 AND NOT EXISTS(" \
	"SELECT 1 FROM content_category_bind b WHERE b.content_id=i.id AND b.category_id=i.category_id AND b.status=1 AND b.delete_time=0)"
#define CAT_MISMATCH "b.status=1 AND b.delete_time=0 AND i.delete_time=0 AND b.category_id<>i.category_id"

static const char* const CATEGORY_SQL[CAT_STATEMENT_COUNT] = {
	[CAT_ADMIN_LIST] = CAT_ADMIN_ROW " ORDER BY c.parent_id,c.sort,c.id LIMIT ?1",
	[CAT_ADMIN_GET] = CAT_ADMIN_ROW " AND c.id=?1",
	[CAT_PUBLIC_LIST] = CAT_PUBLIC_ROW " ORDER BY c.path,c.sort,c.id LIMIT ?2",
	[CAT_PUBLIC_GET] = CAT_PUBLIC_ROW " AND c.id=?2",
	[CAT_PUBLIC_SLUG] = CAT_PUBLIC_ROW " AND c.slug=?2 ORDER BY c.path,c.id LIMIT 1",
	[CAT_NAV] = "SELECT id,title FROM content_category WHERE delete_time=0 AND status=1 ORDER BY path,sort,id LIMIT ?1",
	[CAT_NODE] = "SELECT slug,path,level FROM content_category WHERE id=?1 AND delete_time=0",
	[CAT_DESCENDANT_LEVEL] = "SELECT coalesce(max(level),?3),count(*)-1 FROM content_category WHERE path>=?1 AND path<?2 AND delete_time=0",
	[CAT_DESCENDANT_MOVE] = "UPDATE content_category SET path=?3||substr(path,length(?1)+1),level=level+?4,update_time=?5 "
		"WHERE path>=?1 AND path<?2 AND delete_time=0 AND id<>?6",
	[CAT_INSERT] = "INSERT INTO content_category(parent_id,title,slug,path,level,sort,status,description,cover_url,"
		"template_key,seo_title,seo_keywords,seo_description,update_time,create_time) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?14)",
	[CAT_UPDATE] = "UPDATE content_category SET parent_id=?1,title=?2,slug=?3,path=?4,level=?5,sort=?6,status=?7,description=?8,"
		"cover_url=?9,template_key=?10,seo_title=?11,seo_keywords=?12,seo_description=?13,update_time=?14 WHERE id=?15 AND delete_time=0",
	[CAT_SORT] = "UPDATE content_category SET sort=?1,update_time=?2 WHERE id=?3 AND delete_time=0",
	[CAT_MOVE] = "UPDATE content_category SET parent_id=?1,path=?2,level=?3,sort=?4,update_time=?5 WHERE id=?6 AND delete_time=0",
	[CAT_DELETE] = "UPDATE content_category SET delete_time=?1,update_time=?1 WHERE id=?2 AND delete_time=0",
	[CAT_BIND_CURRENT] = "SELECT category_id=?2 AND status=1 FROM content_category_bind WHERE content_id=?1 AND delete_time=0",
	[CAT_BIND_RETIRE] = "UPDATE content_category_bind SET status=0,delete_time=?2,update_time=?2 WHERE content_id=?1 AND delete_time=0",
	[CAT_BIND_INSERT] = "INSERT INTO content_category_bind(content_id,category_id,status,create_time,update_time,delete_time) "
		"VALUES(?1,?2,1,?3,?3,0)",
	[CAT_BIND_STATS] = "SELECT (SELECT count(*) FROM content_item WHERE category_id>0 AND delete_time=0),"
		"(SELECT count(*) FROM content_category_bind WHERE status=1 AND delete_time=0),"
		"(SELECT count(*) FROM content_item i WHERE " CAT_MISSING_LINK "),"
		"(SELECT count(*) FROM content_category_bind b JOIN content_item i ON i.id=b.content_id WHERE " CAT_MISMATCH ")",
	[CAT_BIND_MISSING] = "SELECT i.id,i.title,i.category_id,0 FROM content_item i WHERE " CAT_MISSING_LINK " ORDER BY i.id LIMIT ?1",
	[CAT_BIND_MISMATCH] = "SELECT i.id,i.title,i.category_id,b.category_id FROM content_category_bind b JOIN content_item i ON i.id=b.content_id "
		"WHERE " CAT_MISMATCH " ORDER BY i.id LIMIT ?1",
	[CAT_BIND_SYNC_MIRROR] = "UPDATE content_item AS i SET category_id=(SELECT b.category_id FROM content_category_bind b "
		"WHERE b.content_id=i.id AND b.status=1 AND b.delete_time=0) WHERE i.delete_time=0 AND EXISTS(SELECT 1 FROM content_category_bind b "
		"WHERE b.content_id=i.id AND " CAT_MISMATCH ")",
	[CAT_BIND_BACKFILL] = "INSERT OR IGNORE INTO content_category_bind(content_id,category_id,status,create_time,update_time,delete_time) "
		"SELECT i.id,i.category_id,1,?1,?1,0 FROM content_item i WHERE i.category_id>0 AND i.delete_time=0 "
		"AND NOT EXISTS(SELECT 1 FROM content_category_bind b WHERE b.content_id=i.id AND b.delete_time=0)"
};

static int64 CategoryBound(int64 value, int64 fallback, int64 max)
{
	return value <= 0 ? fallback : value > max ? max : value;
}

bool Category_Configure(const xvalue* options)
{
	Category.maxDepth = CategoryBound(ValueInt(options, "maxDepth"), 8, 32);
	Category.maxPublicContents = CategoryBound(ValueInt(options, "maxPublicContentRows"), 200, 1000);
	Category.maxAdminRows = CategoryBound(ValueInt(options, "maxAdminTreeRows"), 1000, 5000);
	Category.maxPublicRows = CategoryBound(ValueInt(options, "maxPublicTreeRows"), 1000, 5000);
	Category.maxSortRows = CategoryBound(ValueInt(options, "maxSortRows"), 500, 5000);
	Category.maxBody = CategoryBound(ValueInt(options, "maxRequestBytes"), 65536, 262144);
	Category.maxSamples = CategoryBound(ValueInt(options, "maxDriftSampleRows"), 10, 50);
	return true;
}

static void CategoryPageRoute(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (Category_Method(req, resp, XHTTP_METHOD_GET))
		xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\n", CategoryPage, 0);
}

bool Category_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	Category.db = db;
	for (size_t i = 0; i < CAT_STATEMENT_COUNT; i++)
		if (sqlite3_prepare_v3(db, CATEGORY_SQL[i], -1, SQLITE_PREPARE_PERSISTENT, &Category.stmt[i], NULL) != SQLITE_OK)
			return false;
	char* path = xrtFormat("/admin/view/plugin/%s/categories", xid);
	XAdminRouteDecl route = {.path = path, .proc = CategoryPageRoute, .need_auth = true, .admin_only = true};
	XAdminMenuDecl menu = {.key = "content.category", .title = "栏目管理",
		.type = 1, .open_type = "_component", .href = path, .sort = 10, .visible = true};
	bool ok = path && XAdmin_RegisterRoute(handle, &route, NULL) == 0 && Content_RegisterPackMenu(handle, &menu) == 0;
	xrtFree(path);
	return ok;
}

void Category_Stop(void)
{
	for (size_t i = 0; i < CAT_STATEMENT_COUNT; i++) {
		sqlite3_finalize(Category.stmt[i]);
		Category.stmt[i] = NULL;
	}
	Category.db = NULL;
}

void Category_Reply(XS_ResponseObject resp, int status, const char* error, xvalue* result)
{
	if (!result) result = ValueObject();
	if (result) {
		ValueSetBool(result, "result", !error);
		if (error) ValueSetText(result, "message", error);
	}
	size_t length = 0;
	char* json = result ? xrtJsonStringify(result, false, &length) : NULL;
	const char* headers = Content_PublicCountsHidden() ? "Content-Type: application/json; charset=utf-8\r\nCache-Control: private, no-store\r\n" :
		"Content-Type: application/json; charset=utf-8\r\n";
	xsHttpReplyAuto(resp, json ? status : 500, headers,
		json ? json : "{\"result\":false}", json ? length : 0);
	xrtFree(json);
	xrtValueRelease(result);
}

bool Category_Method(XS_RequestObject req, XS_ResponseObject resp, int method)
{
	int received = xsReqMethodID(req);
	if (received == method || (method == XHTTP_METHOD_GET && received == XHTTP_METHOD_HEAD)) return true;
	Category_Reply(resp, 405, "method not allowed", NULL);
	return false;
}

xvalue* Category_Body(XS_RequestObject req, XS_ResponseObject resp)
{
	if (!Category_Method(req, resp, XHTTP_METHOD_POST)) return NULL;
	size_t size = XAdmin_ReqBodyLen(req);
	const char* body = XAdmin_ReqBody(req);
	if (size > (size_t)Category.maxBody) { Category_Reply(resp, 200, "category request body is too large", NULL); return NULL; }
	xvalue* value = body && size ? xrtJsonParse(xrtStrViewN(body, size)) : NULL;
	if (value && xrtValueType(value) == XVALUE_OBJECT) return value;
	xrtValueRelease(value);
	Category_Reply(resp, 200, "invalid json body", NULL);
	return NULL;
}

bool Category_Audit(const char* action, int64 id, const char* summary, XS_RequestObject req, xvalue* session)
{
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
	return AuditLog_Record("category", id, action, summary, NULL, req, session);
#else
	(void)action; (void)id; (void)summary; (void)req; (void)session;
	return true;
#endif
}

const char* Category_BeforeWrite(sqlite3* db, const ContentMutation* mutation)
{
	(void)db;
	if (mutation->kind != CONTENT_SAVE_ITEM || mutation->stateWrite || mutation->categoryId <= 0) return NULL;
	sqlite3_stmt* stmt = Category.stmt[CAT_NODE];
	bool exists = Category_Int(stmt, 1, mutation->categoryId) && sqlite3_step(stmt) == SQLITE_ROW;
	Category_Reset(stmt);
	return exists ? NULL : "category not found";
}

const char* Category_AfterWrite(sqlite3* db, const ContentMutation* mutation)
{
	if (mutation->stateWrite) return NULL;
	int64 id = mutation->kind == CONTENT_SAVE_ITEM ? mutation->categoryId : 0;
	/* The content transaction holds the writer. Distinguish a matching binding from a skipped write. */
	sqlite3_stmt* stmt = Category.stmt[CAT_BIND_CURRENT];
	int rc = Category_Int(stmt, 1, mutation->id) && Category_Int(stmt, 2, id) ? sqlite3_step(stmt) : SQLITE_ERROR;
	bool current = rc == SQLITE_ROW && id > 0 && sqlite3_column_int(stmt, 0);
	Category_Reset(stmt);
	if (current || (rc == SQLITE_DONE && !id)) return NULL;

	int64 now = xrtNow();
	bool ok = rc == SQLITE_DONE;
	if (rc == SQLITE_ROW) {
		stmt = Category.stmt[CAT_BIND_RETIRE];
		ok = Category_Int(stmt, 1, mutation->id) && Category_Int(stmt, 2, now) &&
			sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) == 1;
		Category_Reset(stmt);
	}
	if (ok && id > 0) {
		stmt = Category.stmt[CAT_BIND_INSERT];
		ok = Category_Int(stmt, 1, mutation->id) && Category_Int(stmt, 2, id) && Category_Int(stmt, 3, now) &&
			sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) == 1;
		Category_Reset(stmt);
	}
	return ok ? NULL : "could not synchronize category binding";
}

static bool Category_Time(xvalue* row, const char* key, int64 time)
{
	int64 unixMs;
	char* text = time > 0 && xrtTimeToUnixMs(time, &unixMs) && unixMs >= 0 && unixMs <= INT64_MAX / 1000 ?
		TimeText(unixMs * 1000, TIME_TEXT_DATETIME) : NULL;
	return text ? ValueSetOwnedText(row, key, text) : ValueSetText(row, key, "");
}

static xvalue* Category_ReadRow(sqlite3_stmt* stmt, bool hideCount, bool publicOnly)
{
	static const char* const keys[] = {"id", "parentId", "title", "slug", "path", "level", "sort", "status", "description",
		"coverUrl", "templateKey", "seoTitle", "seoKeywords", "seoDescription"};
	xvalue* row = ValueObject();
	bool ok = row != NULL;
	for (size_t i = 0; ok && i < sizeof(keys) / sizeof(*keys); i++)
		ok = (i < 2 || (i >= 5 && i <= 7)) ? ValueSetInt(row, keys[i], sqlite3_column_int64(stmt, (int)i)) :
			ValueSetText(row, keys[i], (const char*)sqlite3_column_text(stmt, (int)i));
	int level = sqlite3_column_int(stmt, 5);
	const char* title = (const char*)sqlite3_column_text(stmt, 2);
	const char* path = (const char*)sqlite3_column_text(stmt, 4);
	char* treeTitle = ok ? xrtFormat("%*s%s", level >= 0 && level <= 32 ? 2 * level : 0, "", title ? title : "") : NULL;
	xstrbuf breadcrumb = {0};
	for (const char* p = path; ok && p && *p; p++) {
		if (*p != '/') ok = xrtStrBufAppend(&breadcrumb, xrtStrViewN(p, 1));
		else if (breadcrumb.Size && p[1]) ok = xrtStrBufAppend(&breadcrumb, xrtStrView(" / "));
	}
	ok = ok && treeTitle && ValueSetText(row, "treeTitle", treeTitle) &&
		ValueSetText(row, "breadcrumb", breadcrumb.Size ? breadcrumb.Data : title) &&
		Category_Time(row, "createTimeText", sqlite3_column_int64(stmt, 14)) &&
		Category_Time(row, "updateTimeText", sqlite3_column_int64(stmt, 15)) &&
		ValueSetInt(row, "contentCount", sqlite3_column_int64(stmt, 16)) && ValueSetInt(row, "childCount", sqlite3_column_int64(stmt, 17)) &&
		(!hideCount || ValueSetBool(row, "contentCountHiddenByAccess", true));
#ifdef XADMIN_CAP_CONTENT_SEO
	ok = ok && (!publicOnly || Seo_CategoryFields(row));
#else
	(void)publicOnly;
#endif
	xrtFree(treeTitle);
	xrtStrBufFree(&breadcrumb);
	if (ok) return row;
	xrtValueRelease(row);
	return NULL;
}

static xvalue* Category_GetRow(enum CategoryStatement query, int64 id, const char* slug)
{
	sqlite3_stmt* stmt = Category.stmt[query];
	bool hideCount = query != CAT_ADMIN_GET && Content_PublicCountsHidden();
	bool bound = query == CAT_ADMIN_GET ? Category_Int(stmt, 1, id) :
		(hideCount || Category_Int(stmt, 1, Content_PublicStatus())) &&
		(query == CAT_PUBLIC_GET ? Category_Int(stmt, 2, id) : Category_Text(stmt, 2, slug));
	xvalue* row = bound && sqlite3_step(stmt) == SQLITE_ROW ? Category_ReadRow(stmt, hideCount, query != CAT_ADMIN_GET) : NULL;
	Category_Reset(stmt);
	return row;
}

xvalue* Category_GetAdminRow(int64 id)
{
	return Category_GetRow(CAT_ADMIN_GET, id, NULL);
}

bool Category_IndexData(xvalue* page)
{
	xvalue* nav = ValueArray();
	sqlite3_stmt* stmt = Category.stmt[CAT_NAV];
	bool ok = nav && Category_Int(stmt, 1, Category.maxPublicRows);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = row && ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0)) &&
			ValueSetText(row, "title", (const char*)sqlite3_column_text(stmt, 1)) && ValueArrayRef(nav, row);
		xrtValueRelease(row);
	}
	Category_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetRef(page, "categoryNav", nav);
	xrtValueRelease(nav);
	int64 selected = ValueInt(page, "categoryId");
	xvalue* category = ok && selected > 0 ? Category_GetRow(CAT_PUBLIC_GET, selected, NULL) : NULL;
	if (category) {
		const char* layout = ValueText(category, "templateKey");
		const char* style = !layout ? "category-content" : !strcmp(layout, "compact") ? "category-content compact" :
			!strcmp(layout, "grid") ? "category-content grid" :
			!strcmp(layout, "feature") ? "category-content feature" : "category-content";
		const char* title = ValueText(category, "seoTitle");
		const char* keywords = ValueText(category, "seoKeywords");
		const char* description = ValueText(category, "seoDescription");
		const char* canonical = "";
#ifdef XADMIN_CAP_CONTENT_SEO
		const xvalue* seo = ValueGet(category, "seo");
		title = ValueText(seo, "title");
		keywords = ValueText(seo, "keywords");
		description = ValueText(seo, "description");
		canonical = ValueText(seo, "canonical");
#endif
		if (!title || !*title) title = ValueText(category, "title");
		ok = ValueSetRef(page, "category", category) && ValueSetText(page, "listClass", style) &&
			ValueSetText(page, "documentTitle", title) && ValueSetText(page, "categoryKeywords", keywords ? keywords : "") &&
			ValueSetText(page, "categoryDescription", description ? description : "") &&
			ValueSetText(page, "categoryCanonical", canonical ? canonical : "");
	}
	xrtValueRelease(category);
	return ok;
}

static void Category_List(XS_RequestObject req, XS_ResponseObject resp, bool publicOnly)
{
	if (!Category_Method(req, resp, XHTTP_METHOD_GET)) return;
	const int64 limit = publicOnly ? Category.maxPublicRows : Category.maxAdminRows;
	bool hideCount = publicOnly && Content_PublicCountsHidden();
	sqlite3_stmt* stmt = Category.stmt[publicOnly ? CAT_PUBLIC_LIST : CAT_ADMIN_LIST];
	xvalue* rows = ValueArray(), *result = ValueObject();
	bool ok = rows && result && (publicOnly ? (hideCount || Category_Int(stmt, 1, Content_PublicStatus())) && Category_Int(stmt, 2, limit) :
		Category_Int(stmt, 1, limit));
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = Category_ReadRow(stmt, hideCount, publicOnly);
		ok = row && ValueArrayOwn(rows, row);
	}
	Category_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetInt(result, "count", ValueCount(rows)) && ValueSetInt(result, "limit", limit) &&
		ValueSetInt(result, publicOnly ? "maxPublicTreeRows" : "maxAdminTreeRows", limit) && ValueSetRef(result, "data", rows);
	xrtValueRelease(rows);
	Category_Reply(resp, 200, ok ? NULL : "could not list categories", result);
}

void Category_AdminList(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Category_List(req, resp, false);
}

void Category_PublicList(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Category_List(req, resp, true);
}

static void Category_Detail(XS_RequestObject req, XS_ResponseObject resp, bool publicOnly)
{
	if (!Category_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 id = Core_QueryInteger(req, "id", 0);
	char local[256];
	char* slug = publicOnly && id <= 0 ? Core_QueryText(req, "slug", local, sizeof(local)) : NULL;
	if (id <= 0 && (!slug || !*slug)) { Category_Reply(resp, 200, publicOnly ? "id or slug is required" : "id is required", NULL); return; }
	xvalue* row = publicOnly ? Category_GetRow(id > 0 ? CAT_PUBLIC_GET : CAT_PUBLIC_SLUG, id, slug) : Category_GetAdminRow(id);
	if (slug && slug != local) xrtFree(slug);
	if (!row) { Category_Reply(resp, 200, "category not found", NULL); return; }
	xvalue* result = ValueObject();
	bool ok = result && ValueSetRef(result, "data", row);
	xrtValueRelease(row);
	Category_Reply(resp, 200, ok ? NULL : "could not read category", result);
}

void Category_AdminGet(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Category_Detail(req, resp, false);
}

void Category_PublicDetail(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Category_Detail(req, resp, true);
}

void Category_Contents(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Category_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 id = Core_QueryInteger(req, "categoryId", 0);
	if (id <= 0) id = Core_QueryInteger(req, "id", 0);
	if (id <= 0) { Category_Reply(resp, 200, "categoryId is required", NULL); return; }
	int64 limit = CategoryBound(Core_QueryInteger(req, "limit", 0), Category.maxPublicContents, Category.maxPublicContents);
	xvalue* rows = Content_ReadPublicCategory(id, limit, req, session);
	xvalue* result = ValueObject();
	bool ok = rows && result && ValueSetInt(result, "count", ValueCount(rows)) && ValueSetInt(result, "limit", limit) &&
		ValueSetInt(result, "maxPublicContentRows", Category.maxPublicContents) && ValueSetRef(result, "data", rows);
	xrtValueRelease(rows);
	Category_Reply(resp, 200, ok ? NULL : "could not list category contents", result);
}

static bool Category_ReadBindStats(int64 counts[4])
{
	sqlite3_stmt* stmt = Category.stmt[CAT_BIND_STATS];
	bool ok = sqlite3_step(stmt) == SQLITE_ROW;
	for (int i = 0; ok && i < 4; i++) counts[i] = sqlite3_column_int64(stmt, i);
	Category_Reset(stmt);
	return ok;
}

static bool Category_Samples(xvalue* data, const char* key, enum CategoryStatement query)
{
	xvalue* rows = ValueArray();
	sqlite3_stmt* stmt = Category.stmt[query];
	bool ok = rows && Category_Int(stmt, 1, Category.maxSamples);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = row && ValueSetInt(row, "contentId", sqlite3_column_int64(stmt, 0)) &&
			ValueSetText(row, "title", (const char*)sqlite3_column_text(stmt, 1)) &&
			ValueSetInt(row, "legacyCategoryId", sqlite3_column_int64(stmt, 2)) &&
			ValueSetInt(row, "bindCategoryId", sqlite3_column_int64(stmt, 3)) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	Category_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetRef(data, key, rows);
	xrtValueRelease(rows);
	return ok;
}

void Category_BindStatus(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Category_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 counts[4] = {0};
	xvalue* data = ValueObject(), *result = ValueObject();
	bool ok = data && result && Category_ReadBindStats(counts) &&
		ValueSetBool(data, "categoryBindMigration", true) && ValueSetBool(data, "legacyMirror", true) &&
		ValueSetBool(data, "adminTimeOnly", true) && ValueSetText(data, "sourceTable", "content_item.category_id") &&
		ValueSetText(data, "targetTable", "content_category_bind") && ValueSetInt(data, "legacyContentRows", counts[0]) &&
		ValueSetInt(data, "activeBindRows", counts[1]) && ValueSetInt(data, "missingBindRows", counts[2]) &&
		ValueSetInt(data, "mismatchRows", counts[3]) && ValueSetInt(data, "sampleLimit", Category.maxSamples) &&
		Category_Samples(data, "missingSamples", CAT_BIND_MISSING) && Category_Samples(data, "mismatchSamples", CAT_BIND_MISMATCH) &&
		ValueSetText(data, "nextStep", counts[2] || counts[3] ? "run category bind backfill" : "bind table is aligned with legacy mirror") &&
		ValueSetRef(result, "data", data);
	xrtValueRelease(data);
	Category_Reply(resp, 200, ok ? NULL : "could not read category bindings", result);
}

void Category_BindBackfill(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Category_Method(req, resp, XHTTP_METHOD_POST)) return;
	if (!Category_Exec("BEGIN IMMEDIATE")) { Category_Reply(resp, 200, "could not start category backfill", NULL); return; }
	sqlite3_stmt* mirror = Category.stmt[CAT_BIND_SYNC_MIRROR], *bind = Category.stmt[CAT_BIND_BACKFILL];
	bool ok = sqlite3_step(mirror) == SQLITE_DONE;
	Category_Reset(mirror);
	ok = ok && Category_Int(bind, 1, xrtNow()) && sqlite3_step(bind) == SQLITE_DONE;
	Category_Reset(bind);
	int64 counts[4] = {0};
	ok = ok && Category_ReadBindStats(counts) && Category_Audit("category.bind.backfill", 0, "backfill category bindings", req, session) &&
		Category_Exec("COMMIT");
	if (!ok) Category_Exec("ROLLBACK");
	xvalue* data = ok ? ValueObject() : NULL, *result = ok ? ValueObject() : NULL;
	ok = ok && data && result && ValueSetInt(data, "missingBindRows", counts[2]) && ValueSetInt(data, "mismatchRows", counts[3]) &&
		ValueSetRef(result, "data", data);
	xrtValueRelease(data);
	Category_Reply(resp, 200, ok ? NULL : "category bind backfill failed", result);
}
