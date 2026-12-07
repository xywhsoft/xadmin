#include "slug_internal.h"
#ifdef XADMIN_CAP_CONTENT_REDIRECT
#include "packs/content.redirect/native/redirect.h"
#endif

static const char* const SlugSql[] = {
	[SLUG_ITEM_KEY] = "SELECT coalesce($field,'') FROM content_item WHERE id=?1 AND delete_time=0",
	[SLUG_CONFLICT] = "SELECT id FROM content_item WHERE $field=?1 AND $field<>'' AND delete_time=0 AND id<>?2 ORDER BY id LIMIT 1",
	[SLUG_RECORD_HISTORY] = "INSERT INTO content_slug_history(content_id,old_slug,new_slug,create_time) VALUES(?1,?2,?3,?4)",
	[SLUG_HISTORY_ROWS] = "SELECT id,content_id,old_slug,new_slug,status,create_time FROM content_slug_history "
		"WHERE (?1<=0 OR content_id=?1) AND (?2='' OR old_slug LIKE '%'||?2||'%') AND (?3='' OR new_slug LIKE '%'||?3||'%') "
		"AND (?4=999 OR status=?4) ORDER BY create_time DESC,id DESC LIMIT ?5",
	[SLUG_REPAIR_ROWS] = "SELECT id,title,coalesce($field,'') FROM content_item WHERE id>?1 AND delete_time=0 ORDER BY id LIMIT ?2",
	[SLUG_REPAIR_KEY] = "UPDATE content_item SET $field=?1,update_time=?2 WHERE id=?3 AND coalesce($field,'')=?4 AND delete_time=0"
};

SlugState Slug;

bool Slug_Configure(const xvalue* options)
{
	Slug.maxHistory = Pack_Limit(ValueInt(options, "maxHistoryRows"), 200, 1000);
	Slug.maxRepair = Pack_Limit(ValueInt(options, "maxRepairRows"), 500, 2000);
	Slug.maxBody = Pack_Limit(ValueInt(options, "maxRequestBytes"), 65536, 262144);
	Slug.pretty = !ValueHas(options, "enablePrettySlugRoute") || ValueBool(options, "enablePrettySlugRoute");
	const char* prefix = ValueText(options, "slugRoutePrefix");
	Slug.prefixOption = xrtStrDup(prefix && *prefix ? prefix : "/{pluginXid}");
	return Slug.prefixOption != NULL;
}

bool Slug_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	Slug.db = db;
	Slug.xid = xid;
	xstrview column = xrtStrView(Content_DetailKeyColumn());
	for (size_t i = 0; i < SLUG_STATEMENT_COUNT; i++) {
		char* sql = xrtStrReplace(xrtStrView(SlugSql[i]), XRT_STR_LITERAL("$field"), column);
		Slug.stmt[i] = sql ? XP_SQL(db, sql) : NULL;
		xrtFree(sql);
		if (!Slug.stmt[i]) return false;
	}
	char* select = xrtStrReplace(XRT_STR_LITERAL("SELECT content_item.id,content_item.title,content_item.$field FROM content_item"),
		XRT_STR_LITERAL("$field"), column);
	char* where = xrtStrReplace(XRT_STR_LITERAL(" AND content_item.$field=:key AND content_item.$field<>'' ORDER BY content_item.id LIMIT 1"),
		XRT_STR_LITERAL("$field"), column);
	bool prepared = select && where && Content_PreparePublicQuery(&Slug.resolve, select, where);
	xrtFree(select);
	xrtFree(where);
	if (!prepared) return false;
	Slug.lookupParameter = sqlite3_bind_parameter_index(Slug.resolve.statement, ":key");
	if (Slug.lookupParameter <= 0 || !Slug_AddRouteProvider()) return false;
	char* href = xrtFormat("/admin/view/plugin/%s/pack/content_slug", xid);
	XAdminMenuDecl menu = {.key = "content.slug", .parent_id = Content_PackMenuParent(), .title = "固定链接",
		.type = 1, .open_type = "_component", .href = href, .sort = 210, .visible = true};
	bool ok = href && XAdmin_RegisterMenu(handle, &menu, NULL, NULL) == 0;
	xrtFree(href);
	return ok;
}

void Slug_Stop(void)
{
	for (size_t i = 0; i < SLUG_STATEMENT_COUNT; i++) sqlite3_finalize(Slug.stmt[i]);
	sqlite3_finalize(Slug.resolve.statement);
	xrtFree(Slug.prefixOption);
	xrtFree(Slug.prefix);
	xrtFree(Slug.previous);
	memset(&Slug, 0, sizeof(Slug));
}

bool Slug_Conflict(const char* key, int64 excludedId, int64* conflictId)
{
	*conflictId = 0;
	if (!*key) return true;
	sqlite3_stmt* stmt = Slug.stmt[SLUG_CONFLICT];
	int rc = Pack_BindText(stmt, 1, key) && Pack_BindInt(stmt, 2, excludedId) ? sqlite3_step(stmt) : SQLITE_ERROR;
	if (rc == SQLITE_ROW) *conflictId = sqlite3_column_int64(stmt, 0);
	Pack_Reset(stmt);
	return rc == SQLITE_ROW || rc == SQLITE_DONE;
}

bool Slug_RecordHistory(int64 id, const char* previous, const char* current)
{
	if (!previous || !*previous || !strcmp(previous, current)) return true;
	sqlite3_stmt* stmt = Slug.stmt[SLUG_RECORD_HISTORY];
	bool ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindText(stmt, 2, previous) &&
		Pack_BindText(stmt, 3, current) && Pack_BindInt(stmt, 4, xrtNow())) && sqlite3_changes(Slug.db) == 1;
#ifdef XADMIN_CAP_CONTENT_REDIRECT
	if (ok) {
		char* source = Slug_PublicUrl(previous);
		char* target = *current ? Slug_PublicUrl(current) : xrtFormat("/plugin/%s/detail?id=%lld", Slug.xid, (long long)id);
		ok = source && target && Redirect_SlugChanged(id, source, target);
		xrtFree(source);
		xrtFree(target);
	}
#endif
	return ok;
}

const char* Slug_BeforeWrite(sqlite3* db, const ContentMutation* mutation)
{
	if (db != Slug.db) return "slug database unavailable";
	xrtFree(Slug.previous);
	Slug.previous = NULL;
	if (mutation->kind != CONTENT_SAVE_ITEM || mutation->created || (mutation->stateWrite && !mutation->preparedData)) return NULL;
	sqlite3_stmt* stmt = Slug.stmt[SLUG_ITEM_KEY];
	int rc = Pack_BindInt(stmt, 1, mutation->id) ? sqlite3_step(stmt) : SQLITE_ERROR;
	if (rc == SQLITE_ROW) {
		const char* text = (const char*)sqlite3_column_text(stmt, 0);
		if (text && *text && !(Slug.previous = xrtStrDup(text))) rc = SQLITE_NOMEM;
	}
	Pack_Reset(stmt);
	return rc == SQLITE_ROW || rc == SQLITE_DONE ? NULL : "could not read previous slug";
}

static bool Slug_ValidKey(const char* text, size_t size)
{
	if (!text || size >= SLUG_BUFFER - 1 || strlen(text) != size) return false;
	for (size_t i = 0; i < size; i++)
		if ((unsigned char)text[i] < 32 || text[i] == 127) return false;
	return true;
}

const char* Slug_AfterWrite(sqlite3* db, const ContentMutation* mutation)
{
	if (db != Slug.db) return "slug database unavailable";
	if (mutation->kind != CONTENT_SAVE_ITEM || (mutation->stateWrite && !mutation->preparedData)) return NULL;
	sqlite3_stmt* stmt = Slug.stmt[SLUG_ITEM_KEY];
	bool bound = Pack_BindInt(stmt, 1, mutation->id);
	int rc = bound ? sqlite3_step(stmt) : SQLITE_ERROR;
	const char* error = NULL;
	if (rc == SQLITE_ROW) {
		const char* key = (const char*)sqlite3_column_text(stmt, 0);
		int64 conflict = 0;
		if (!Slug_ValidKey(key, (size_t)sqlite3_column_bytes(stmt, 0))) error = "invalid slug";
		else if (!Slug_Conflict(key, mutation->id, &conflict)) error = "could not check slug";
		else if (conflict) error = "slug already exists";
		else if (!Slug_RecordHistory(mutation->id, Slug.previous, key)) error = "could not record slug history";
	} else error = "could not read stored slug";
	Pack_Reset(stmt);
	xrtFree(Slug.previous);
	Slug.previous = NULL;
	return error;
}
