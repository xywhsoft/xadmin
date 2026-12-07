#include "seo_internal.h"

#define SEO_BIND_VALUES "SELECT ?1,?2,?3,?4,?5,?6,?7,?7,0 "
#define SEO_EXISTS "EXISTS (SELECT 1 FROM content_item WHERE id=?1 AND delete_time=0)"

static const char* const SeoSql[] = {
	[SEO_LIST] = "SELECT s.id,s.content_id,coalesce(c.title,''),s.seo_title,s.seo_keywords,s.seo_description,s.canonical,"
		"s.status,s.update_time FROM content_seo_meta s LEFT JOIN content_item c ON c.id=s.content_id "
		"WHERE s.delete_time=0 ORDER BY s.update_time DESC,s.id DESC LIMIT ?1",
	[SEO_UPSERT] = "INSERT INTO content_seo_meta(content_id,seo_title,seo_keywords,seo_description,canonical,status,create_time,update_time,delete_time) "
		SEO_BIND_VALUES "WHERE " SEO_EXISTS " ON CONFLICT(content_id) DO UPDATE SET seo_title=excluded.seo_title,"
		"seo_keywords=excluded.seo_keywords,seo_description=excluded.seo_description,canonical=excluded.canonical,"
		"status=excluded.status,update_time=excluded.update_time,delete_time=0",
	[SEO_EDIT] = "UPDATE content_seo_meta SET content_id=?1,seo_title=?2,seo_keywords=?3,seo_description=?4,canonical=?5,"
		"status=?6,update_time=?7 WHERE id=?8 AND delete_time=0 AND " SEO_EXISTS,
	[SEO_REMOVE] = "UPDATE content_seo_meta SET status=0,delete_time=?2,update_time=?2 WHERE id=?1 AND delete_time=0",
	[SEO_TOUCH_CONTENT] = "INSERT INTO content_seo_meta(content_id,create_time,update_time) VALUES(?1,?2,?2) "
		"ON CONFLICT(content_id) DO UPDATE SET update_time=excluded.update_time",
	[SEO_REMOVE_CONTENT] = "UPDATE content_seo_meta SET status=0,delete_time=?2,update_time=?2 WHERE content_id=?1 AND delete_time=0",
	[SEO_ACTIVE_CONTENT] = "SELECT 1 FROM content_seo_meta WHERE content_id=?1 AND delete_time=0"
};

SeoState Seo;

bool Seo_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	Seo.db = db;
	Seo.xid = xid;
	for (size_t i = 0; i < SEO_STATEMENT_COUNT; i++) {
		Seo.stmt[i] = XP_SQL(db, SeoSql[i]);
		if (!Seo.stmt[i]) return false;
	}
	char* href = xrtFormat("/admin/view/plugin/%s/pack/content_seo", xid);
	XAdminMenuDecl menu = {.key = "content.seo", .parent_id = Content_PackMenuParent(), .title = "SEO 管理",
		.type = 1, .open_type = "_component", .href = href, .sort = 200, .visible = true};
	bool ok = href && XAdmin_RegisterMenu(handle, &menu, NULL, NULL) == 0;
	xrtFree(href);
	return ok;
}

void Seo_Stop(void)
{
	for (size_t i = 0; i < SEO_STATEMENT_COUNT; i++) sqlite3_finalize(Seo.stmt[i]);
	Seo_ReleaseTemplates();
	memset(&Seo, 0, sizeof(Seo));
}

bool Seo_Store(int64 id, int64 contentId, const char* const fields[SEO_FIELD_COUNT], bool active)
{
	sqlite3_stmt* stmt = Seo.stmt[id > 0 ? SEO_EDIT : SEO_UPSERT];
	return Pack_Done(stmt, Pack_BindInt(stmt, 1, contentId) && Pack_BindText(stmt, 2, fields[SEO_TITLE]) &&
		Pack_BindText(stmt, 3, fields[SEO_KEYWORDS]) && Pack_BindText(stmt, 4, fields[SEO_DESCRIPTION]) &&
		Pack_BindText(stmt, 5, fields[SEO_CANONICAL]) && Pack_BindInt(stmt, 6, active) &&
		Pack_BindInt(stmt, 7, xrtNow()) && (id <= 0 || Pack_BindInt(stmt, 8, id))) && sqlite3_changes(Seo.db) == 1;
}

const char* Seo_AfterWrite(sqlite3* db, const ContentMutation* mutation)
{
	if (db != Seo.db) return "seo database unavailable";
	if (mutation->kind == CONTENT_SAVE_ITEM) {
		/* Model fields are read through the configured projection, including
		 * its visibility rules. This row holds independently edited values. */
		sqlite3_stmt* stmt = Seo.stmt[SEO_TOUCH_CONTENT];
		bool ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, mutation->id) && Pack_BindInt(stmt, 2, xrtNow())) &&
			sqlite3_changes(db) == 1;
		return ok ? NULL : "could not synchronize seo meta";
	}
	sqlite3_stmt* stmt = Seo.stmt[SEO_REMOVE_CONTENT];
	if (!Pack_Done(stmt, Pack_BindInt(stmt, 1, mutation->id) && Pack_BindInt(stmt, 2, xrtNow())))
		return "could not remove seo meta";
	if (sqlite3_changes(db) == 1) return NULL;
	stmt = Seo.stmt[SEO_ACTIVE_CONTENT];
	bool gone = Pack_BindInt(stmt, 1, mutation->id) && sqlite3_step(stmt) == SQLITE_DONE;
	Pack_Reset(stmt);
	return gone ? NULL : "could not remove seo meta";
}
