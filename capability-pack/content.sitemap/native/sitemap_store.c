#include "sitemap_internal.h"
#ifdef XADMIN_CAP_CONTENT_SLUG
#include "packs/content.slug/native/slug.h"
#endif
#include <stdio.h>

struct SitemapPack Sitemap;

static const char* const SitemapSql[] = {
	[SITEMAP_UPSERT] = "INSERT INTO content_sitemap_entry(content_id,loc,title,type,status,update_time) VALUES(?1,?2,?3,'content',1,?4) "
		"ON CONFLICT(content_id,type) DO UPDATE SET loc=excluded.loc,title=excluded.title,status=1,update_time=excluded.update_time",
	[SITEMAP_DISABLE] = "UPDATE content_sitemap_entry SET status=0,update_time=?2 WHERE content_id=?1 AND type='content' AND status<>0",
	[SITEMAP_DIRTY] = "UPDATE content_sitemap_cache SET revision=revision+1,dirty_reason=?1,dirty_content=?2,dirty_time=?3 WHERE id=1",
	[SITEMAP_STATE] = "SELECT revision,dirty_reason,dirty_content,dirty_time,export_revision,generated_at FROM content_sitemap_cache WHERE id=1",
	[SITEMAP_REVISION] = "SELECT revision FROM content_sitemap_cache WHERE id=1",
	[SITEMAP_PUBLISH] = "UPDATE content_sitemap_cache SET export_revision=revision,generated_at=?1 WHERE id=1 AND revision=?2",
	[SITEMAP_STATS] = "SELECT coalesce(sum(status=1),0),coalesce(sum(status<>1),0),coalesce(max(update_time),0),"
		"coalesce(sum(status=1 AND type='content' AND loc<>''),0) FROM content_sitemap_entry"
};

static char* Sitemap_BaseUrl(const xvalue* options)
{
	xstrview input = {0};
	if (!xrtValueGetString(ValueGet(options, "siteUrl"), &input) || !input.Size) return xrtStrDup("");
	size_t scheme = !strncmp(input.Data, "https://", 8) ? 8 : !strncmp(input.Data, "http://", 7) ? 7 : 0;
	size_t length = input.Size;
	while (length > scheme && (input.Data[length - 1] == '/' || input.Data[length - 1] == ' ')) length--;
	if (!scheme || length <= scheme || input.Data[scheme] == '/') return xrtStrDup("");
	for (size_t i = scheme; i < length; i++) {
		unsigned char ch = (unsigned char)input.Data[i];
		if (ch <= 32 || ch == 127 || ch == '#' || ch == '?' || ch == '\\') return xrtStrDup("");
	}
	return xrtStrDupN(input.Data, length);
}

bool Sitemap_Configure(const xvalue* options)
{
	Sitemap.baseUrl = Sitemap_BaseUrl(options);
	Sitemap.maxEntries = Pack_Limit(ValueInt(options, "maxEntryListRows"), 500, 1000);
	Sitemap.maxRefresh = Pack_Limit(ValueInt(options, "maxRefreshRows"), 5000, 20000);
	Sitemap.maxRss = Pack_Limit(ValueInt(options, "maxRssRows"), 100, 1000);
	int64 ttl = ValueHas(options, "cacheTtlSeconds") ? ValueInt(options, "cacheTtlSeconds") : 3600;
	Sitemap.ttl = ttl < 0 ? 0 : ttl > INT32_MAX ? INT32_MAX : (int)ttl;
	return Sitemap.baseUrl != NULL;
}

static bool Sitemap_MarkDirty(const char* reason, int64 id)
{
	sqlite3_stmt* stmt = Sitemap.stmt[SITEMAP_DIRTY];
	return Pack_Done(stmt, Pack_BindText(stmt, 1, reason) && Pack_BindInt(stmt, 2, id) && Pack_BindInt(stmt, 3, xrtNow())) &&
		sqlite3_changes(Sitemap.db) == 1;
}

bool Sitemap_Invalidate(sqlite3* db, const char* reason)
{
	return db == Sitemap.db && Sitemap_MarkDirty(reason, 0);
}

static bool Sitemap_PrepareRows(void)
{
	const char* summary = Content_PublicTextColumn("summary");
	char* key = Sitemap.keyField ? xrtFormat("content_item.%s", Sitemap.keyField) : xrtStrDup("''");
	char* description = summary ? xrtFormat("content_item.\"%s\"", summary) : xrtStrDup("''");
	char* page = key ? xrtFormat("SELECT content_item.id,%s FROM content_item", key) : NULL;
	char* rows = key ? xrtFormat("SELECT content_item.id,%s,content_item.title FROM content_item", key) : NULL;
	char* feed = key && description ? xrtFormat(
		"SELECT content_item.id,%s,content_item.title,%s FROM content_item", key, description) : NULL;
	bool ok = page && rows && feed &&
		Content_PreparePublicQuery(&Sitemap.page, page, SITEMAP_ORDER " LIMIT :limit OFFSET :offset") &&
		Content_PreparePublicQuery(&Sitemap.feed, feed, SITEMAP_ORDER " LIMIT :limit") &&
		Content_PreparePublicQuery(&Sitemap.rebuild, rows, SITEMAP_ORDER " LIMIT :limit") &&
		Content_PreparePublicQuery(&Sitemap.item, rows, " AND content_item.id=:id") &&
		Content_PreparePublicQuery(&Sitemap.count, "SELECT count(*) FROM content_item", "") &&
		Content_PreparePublicQuery(&Sitemap.prune,
			"UPDATE content_sitemap_entry SET status=0,update_time=:now WHERE id IN("
			"SELECT e.id FROM content_sitemap_entry AS e WHERE e.status=1 AND e.type='content' "
			"AND NOT EXISTS(SELECT 1 FROM content_item",
			" AND content_item.id=e.content_id) ORDER BY e.update_time DESC,e.id DESC LIMIT :limit)");
	xrtFree(feed);
	xrtFree(rows);
	xrtFree(page);
	xrtFree(description);
	xrtFree(key);
	if (!ok) return false;
	Sitemap.pageLimit = sqlite3_bind_parameter_index(Sitemap.page.statement, ":limit");
	Sitemap.pageOffset = sqlite3_bind_parameter_index(Sitemap.page.statement, ":offset");
	Sitemap.feedLimit = sqlite3_bind_parameter_index(Sitemap.feed.statement, ":limit");
	Sitemap.rebuildLimit = sqlite3_bind_parameter_index(Sitemap.rebuild.statement, ":limit");
	Sitemap.itemId = sqlite3_bind_parameter_index(Sitemap.item.statement, ":id");
	Sitemap.pruneLimit = sqlite3_bind_parameter_index(Sitemap.prune.statement, ":limit");
	Sitemap.pruneTime = sqlite3_bind_parameter_index(Sitemap.prune.statement, ":now");
	return Sitemap.pageLimit && Sitemap.pageOffset && Sitemap.feedLimit && Sitemap.rebuildLimit && Sitemap.itemId &&
		Sitemap.pruneLimit && Sitemap.pruneTime;
}

bool Sitemap_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	Sitemap.db = db;
	Sitemap.xid = xid;
	Sitemap.dataPath = Content_PluginDataPath();
	Sitemap.access = Content_PublicCountsHidden();
#ifdef XADMIN_CAP_CONTENT_SLUG
	Sitemap.keyField = Content_DetailKeyColumn();
#endif
	for (size_t i = 0; i < SITEMAP_STATEMENT_COUNT; i++)
		if (SitemapSql[i] && !(Sitemap.stmt[i] = XP_SQL(db, SitemapSql[i]))) return false;
	if (!Sitemap.dataPath || !Sitemap_PrepareRows() ||
		!Content_PrepareAdminPublishedItems(&Sitemap.stmt[SITEMAP_ENTRIES],
			" AND (?1<=0 OR content_item.id=?1) AND (?2=2147483647 OR content_item.status=?2)" SITEMAP_ORDER " LIMIT ?3") ||
		!Sitemap_MarkDirty("plugin-start", 0)) return false;
	char* href = xrtFormat("/admin/view/plugin/%s/pack/content_sitemap", xid);
	XAdminMenuDecl menu = {.key = "content.sitemap", .parent_id = Content_PackMenuParent(), .title = "站点地图",
		.type = 1, .open_type = "_component", .href = href, .sort = 280, .visible = true};
	bool ok = href && XAdmin_RegisterMenu(handle, &menu, NULL, NULL) == 0;
	xrtFree(href);
	return ok;
}

void Sitemap_Stop(void)
{
	for (size_t i = 0; i < SITEMAP_STATEMENT_COUNT; i++) sqlite3_finalize(Sitemap.stmt[i]);
	sqlite3_finalize(Sitemap.page.statement);
	sqlite3_finalize(Sitemap.feed.statement);
	sqlite3_finalize(Sitemap.rebuild.statement);
	sqlite3_finalize(Sitemap.item.statement);
	sqlite3_finalize(Sitemap.count.statement);
	sqlite3_finalize(Sitemap.prune.statement);
	for (size_t i = 0; i < SITEMAP_DOCUMENT_COUNT; i++) xrtStrBufFree(&Sitemap.memory[i].body);
	xrtFree(Sitemap.baseUrl);
	memset(&Sitemap, 0, sizeof(Sitemap));
}

char* Sitemap_ItemPath(int64 id, const char* key, char fallback[128])
{
#ifdef XADMIN_CAP_CONTENT_SLUG
	if (key && *key) return Slug_PublicUrl(key);
#else
	(void)key;
#endif
	int length = snprintf(fallback, 128, "/plugin/%s?id=%lld", Sitemap.xid, (long long)id);
	return length > 0 && length < 128 ? fallback : NULL;
}

char* Sitemap_Absolute(const char* path)
{
	if (!path) return NULL;
	return xrtFormat("%s%s", Sitemap.baseUrl, path);
}

static bool Sitemap_Upsert(sqlite3_stmt* row, int64 time)
{
	int64 id = sqlite3_column_int64(row, 0);
	char fallback[128];
	char* path = Sitemap_ItemPath(id, (const char*)sqlite3_column_text(row, 1), fallback);
	char* loc = Sitemap_Absolute(path);
	if (path != fallback) xrtFree(path);
	sqlite3_stmt* stmt = Sitemap.stmt[SITEMAP_UPSERT];
	bool ok = loc && Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindText(stmt, 2, loc) &&
		Pack_BindText(stmt, 3, (const char*)sqlite3_column_text(row, 2)) && Pack_BindInt(stmt, 4, time)) &&
		sqlite3_changes(Sitemap.db) == 1;
	xrtFree(loc);
	return ok;
}

typedef struct SitemapWrite {
	int count;
	int64 time;
} SitemapWrite;

static bool Sitemap_StoreRows(sqlite3_stmt* stmt, void* opaque)
{
	SitemapWrite* write = opaque;
	int rc;
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		if (!Sitemap_Upsert(stmt, write->time)) return false;
		++write->count;
	}
	return rc == SQLITE_DONE;
}

static bool Sitemap_DisableIneligible(sqlite3_stmt* stmt, void* data)
{
	(void)data;
	return sqlite3_step(stmt) == SQLITE_DONE;
}

bool Sitemap_Rebuild(int limit, int* saved)
{
	SitemapWrite write = {.time = xrtNow()};
	sqlite3_stmt* prune = Sitemap.prune.statement;
	bool bound = Pack_BindInt(prune, Sitemap.pruneTime, write.time) && Pack_BindInt(prune, Sitemap.pruneLimit, limit);
	if (!bound) Pack_Reset(prune);
	if (!bound || !Content_RunPublicQuery(&Sitemap.prune, NULL, NULL, Sitemap_DisableIneligible, NULL)) return false;
	sqlite3_stmt* stmt = Sitemap.rebuild.statement;
	bound = Pack_BindInt(stmt, Sitemap.rebuildLimit, limit);
	if (!bound) Pack_Reset(stmt);
	bool ok = bound && Content_RunPublicQuery(&Sitemap.rebuild, NULL, NULL, Sitemap_StoreRows, &write);
	*saved = write.count;
	return ok;
}

bool Sitemap_SyncItem(sqlite3* db, int64 id, bool removed)
{
	if (db != Sitemap.db) return false;
	SitemapWrite write = {.time = xrtNow()};
	bool ok = true;
	if (!removed) {
		sqlite3_stmt* stmt = Sitemap.item.statement;
		bool bound = Pack_BindInt(stmt, Sitemap.itemId, id);
		if (!bound) Pack_Reset(stmt);
		ok = bound && Content_RunPublicQuery(&Sitemap.item, NULL, NULL, Sitemap_StoreRows, &write);
	}
	if (ok && !write.count) {
		sqlite3_stmt* stmt = Sitemap.stmt[SITEMAP_DISABLE];
		ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindInt(stmt, 2, write.time));
	}
	return ok && Sitemap_MarkDirty(removed ? "content-remove" : "content-sync", id);
}

const char* Sitemap_AfterWrite(sqlite3* db, const ContentMutation* mutation)
{
	return Sitemap_SyncItem(db, mutation->id, mutation->kind == CONTENT_REMOVE_ITEM) ? NULL : "could not sync sitemap entry";
}

static bool Sitemap_ReadCount(sqlite3_stmt* stmt, void* opaque)
{
	if (sqlite3_step(stmt) != SQLITE_ROW) return false;
	*(int64*)opaque = sqlite3_column_int64(stmt, 0);
	return sqlite3_step(stmt) == SQLITE_DONE;
}

bool Sitemap_Count(int64* count)
{
	return Content_RunPublicQuery(&Sitemap.count, NULL, NULL, Sitemap_ReadCount, count);
}

bool Sitemap_ReadState(SitemapState* state)
{
	sqlite3_stmt* stmt = Sitemap.stmt[SITEMAP_STATE];
	bool ok = sqlite3_step(stmt) == SQLITE_ROW;
	if (ok) {
		const char* reason = (const char*)sqlite3_column_text(stmt, 1);
		*state = (SitemapState){.revision = sqlite3_column_int64(stmt, 0), .dirtyContent = sqlite3_column_int64(stmt, 2),
			.dirtyTime = sqlite3_column_int64(stmt, 3), .exportRevision = sqlite3_column_int64(stmt, 4),
			.generatedAt = sqlite3_column_int64(stmt, 5)};
		snprintf(state->reason, sizeof(state->reason), "%s", reason ? reason : "");
	}
	Pack_Reset(stmt);
	return ok;
}

bool Sitemap_ReadRevision(int64* revision)
{
	sqlite3_stmt* stmt = Sitemap.stmt[SITEMAP_REVISION];
	bool ok = Sitemap_ReadCount(stmt, revision);
	Pack_Reset(stmt);
	return ok;
}

bool Sitemap_Publish(int64 generation, const SitemapState* state)
{
	sqlite3_stmt* stmt = Sitemap.stmt[SITEMAP_PUBLISH];
	return Pack_Done(stmt, Pack_BindInt(stmt, 1, generation) && Pack_BindInt(stmt, 2, state->revision)) &&
		sqlite3_changes(Sitemap.db) == 1;
}
