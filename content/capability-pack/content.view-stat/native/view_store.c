#include "view_internal.h"

#define VIEW_COUNTER_COLUMNS "SELECT id,content_id,view_count,unique_view_count,last_view_time FROM view_counter"
#define VIEW_LOG_COLUMNS "SELECT id,content_id,visitor_key,ip,referer,user_agent,create_time FROM view_log"
/* The compatibility writer divided native milliseconds by seconds per day.
 * Its numeric keys cover 1/1000 of a day each. Fold them into UTC dates. */
#define VIEW_LEGACY_DAY "date((CAST(stat_date AS INTEGER)/1000)*86400-62135596800,'unixepoch')"
#define VIEW_LEGACY_ROW "length(stat_date) BETWEEN 8 AND 10 AND stat_date NOT GLOB '*[^0-9]*' AND " VIEW_LEGACY_DAY " IS NOT NULL"

static const char* const ViewSql[VIEW_STMT_COUNT] = {
	[VIEW_VISITOR] = "SELECT last_view_time FROM view_visitor WHERE content_id=?1 AND visitor_key=?2",
	[VIEW_LOG] = "INSERT INTO view_log(content_id,visitor_key,ip,referer,user_agent,create_time) VALUES(?1,?2,?3,?4,?5,?6)",
	[VIEW_ADD] = "INSERT INTO view_counter(content_id,view_count,unique_view_count,last_view_time) VALUES(?1,1,?2,?3) "
		"ON CONFLICT(content_id) DO UPDATE SET view_count=view_count+1,unique_view_count=unique_view_count+excluded.unique_view_count,"
		"last_view_time=excluded.last_view_time",
	[VIEW_ADD_DAY] = "INSERT INTO view_daily_stat(content_id,stat_date,view_count,unique_view_count) VALUES(?1,?2,1,?3) "
		"ON CONFLICT(content_id,stat_date) DO UPDATE SET view_count=view_count+1,unique_view_count=unique_view_count+excluded.unique_view_count",
	[VIEW_READ] = "SELECT view_count, unique_view_count FROM view_counter WHERE content_id=?1",
	[VIEW_COUNTERS] = VIEW_COUNTER_COLUMNS " ORDER BY view_count DESC,last_view_time DESC,id DESC LIMIT ?1",
	[VIEW_LOGS] = VIEW_LOG_COLUMNS " ORDER BY create_time DESC,id DESC LIMIT ?1",
	[VIEW_CONTENT_LOGS] = VIEW_LOG_COLUMNS " WHERE content_id=?2 ORDER BY create_time DESC,id DESC LIMIT ?1",
	[VIEW_DAYS] = "SELECT id,content_id,stat_date,view_count,unique_view_count FROM view_daily_stat ORDER BY stat_date DESC,view_count DESC,id DESC LIMIT ?1",
	[VIEW_TOTALS] = "SELECT count(*),coalesce(sum(view_count),0),coalesce(sum(unique_view_count),0),coalesce(max(last_view_time),0) FROM view_counter",
	[VIEW_LOG_TOTALS] = "SELECT count(*),count(DISTINCT visitor_key),coalesce(max(create_time),0) FROM view_log",
	[VIEW_FOLD_DAYS] = "INSERT INTO view_daily_stat(content_id,stat_date,view_count,unique_view_count) "
		"SELECT content_id," VIEW_LEGACY_DAY ",sum(view_count),sum(unique_view_count) FROM view_daily_stat WHERE " VIEW_LEGACY_ROW
		" GROUP BY 1,2 ON CONFLICT(content_id,stat_date) DO UPDATE SET view_count=view_count+excluded.view_count,"
		"unique_view_count=unique_view_count+excluded.unique_view_count",
	[VIEW_REMOVE_OLD_DAYS] = "DELETE FROM view_daily_stat WHERE " VIEW_LEGACY_ROW,
	[VIEW_CLEAN_LOGS] = "DELETE FROM view_log WHERE id IN (SELECT id FROM view_log WHERE create_time<?1 ORDER BY create_time,id LIMIT ?2)"
};

ViewState Views;

bool View_Configure(const xvalue* options)
{
	Views.log = ValueBool(options, "enableViewLog");
	Views.rankEnabled = ValueBool(options, "rankEnabled");
	Views.trackGuest = ValueBool(options, "trackGuest");
	Views.windowSeconds = Pack_Limit(ValueInt(options, "uniqueWindowSeconds"), 0, 2592000);
	Views.maxRank = Pack_Limit(ValueInt(options, "maxRankRows"), 20, 100);
	Views.maxAdmin = Pack_Limit(ValueInt(options, "maxAdminListRows"), 100, 1000);
	Views.maxBody = Pack_Limit(ValueInt(options, "maxRequestBytes"), 8192, 65536);
	return true;
}

bool View_FoldDays(int* processed)
{
	bool ok = Pack_Done(Views.stmt[VIEW_FOLD_DAYS], true) && Pack_Done(Views.stmt[VIEW_REMOVE_OLD_DAYS], true);
	*processed = ok ? sqlite3_changes(Views.db) : 0;
	return ok;
}

bool View_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	/* The compatibility schema can recreate this index. Both daily lists use idx_view_daily_order. */
	if (!Pack_Exec(db, "DROP INDEX IF EXISTS idx_view_daily_date")) return false;
	Views.db = db;
	for (size_t i = 0; i < VIEW_STMT_COUNT; i++) {
		Views.stmt[i] = XP_SQL(db, ViewSql[i]);
		if (!Views.stmt[i]) return false;
	}
	int folded;
	if (!View_FoldDays(&folded) || (Views.rankEnabled && !Content_PreparePublicQuery(&Views.rank,
		"SELECT v.content_id,v.view_count,v.unique_view_count,v.last_view_time FROM view_counter v INDEXED BY idx_view_public_rank "
		"CROSS JOIN content_item ON content_item.id=v.content_id", " ORDER BY v.view_count DESC,v.content_id LIMIT :limit"))) return false;
	if (Views.rankEnabled && !(Views.rankLimitIndex = sqlite3_bind_parameter_index(Views.rank.statement, ":limit"))) return false;
	Views.api = xrtFormat("/api/plugin/%s/view", xid);
	Views.visitorStorageKey = xrtFormat("managed_public_visitor_%s", xid);
	char* url = xrtFormat("/admin/view/plugin/%s/pack/content_view_stat", xid);
	XAdminMenuDecl menu = {.key = "content.view-stat", .parent_id = Content_PackMenuParent(), .title = "访问统计",
		.type = 1, .open_type = "_component", .href = url, .sort = 700, .visible = true};
	bool ok = Views.api && Views.visitorStorageKey && url && XAdmin_RegisterMenu(handle, &menu, NULL, NULL) == 0;
	xrtFree(url);
	return ok;
}

void View_Stop(void)
{
	for (size_t i = 0; i < VIEW_STMT_COUNT; i++) sqlite3_finalize(Views.stmt[i]);
	sqlite3_finalize(Views.rank.statement);
	xrtFree(Views.api);
	xrtFree(Views.visitorStorageKey);
	memset(&Views, 0, sizeof(Views));
}
