#include "search_internal.h"
#include <stdlib.h>

struct SearchState Search;

const char* const SearchWeightNames[] = {"titleWeight", "exactTitleWeight", "prefixTitleWeight", "keywordWeight",
	"summaryWeight", "bodyWeight", "exactPhraseWeight", "termCoverageWeight", "cjkBigramWeight", "freshnessWeight"};

#define SEARCH_COLUMNS "content_id,status,update_time,title,summary,keywords,body,public_summary,public_keywords,public_body"
#define SEARCH_TEXT_CHANGED "(content_search_index.title IS NOT excluded.title OR content_search_index.summary IS NOT excluded.summary " \
	"OR content_search_index.keywords IS NOT excluded.keywords OR content_search_index.body IS NOT excluded.body " \
	"OR content_search_index.public_summary IS NOT excluded.public_summary OR content_search_index.public_keywords IS NOT excluded.public_keywords " \
	"OR content_search_index.public_body IS NOT excluded.public_body)"

static const char* const SearchSql[SEARCH_STATEMENT_COUNT] = {
	[SEARCH_WRITE_DOC] = "INSERT INTO content_search_index(" SEARCH_COLUMNS ") VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10) "
		"ON CONFLICT(content_id) DO UPDATE SET status=excluded.status,update_time=excluded.update_time,title=excluded.title,"
		"summary=excluded.summary,keywords=excluded.keywords,body=excluded.body,public_summary=excluded.public_summary,"
		"public_keywords=excluded.public_keywords,public_body=excluded.public_body,"
		"postings_dirty=content_search_index.postings_dirty OR ?11 OR " SEARCH_TEXT_CHANGED " "
		"RETURNING postings_dirty",
	[SEARCH_DELETE_DOC] = "DELETE FROM content_search_index WHERE content_id=?1",
	[SEARCH_DELETE_GRAMS] = "DELETE FROM content_search_gram WHERE content_id=?1",
	[SEARCH_VERIFY_DELETE] = "SELECT 1 FROM content_search_gram WHERE content_id=?1 "
		"UNION ALL SELECT 1 FROM content_search_index WHERE ?2 AND content_id=?1 LIMIT 1",
	[SEARCH_INSERT_GRAM] = "INSERT INTO content_search_gram(gram,content_id,is_public) VALUES(?1,?2,?3)",
	[SEARCH_CLEAN_DOC] = "UPDATE content_search_index SET postings_dirty=0 WHERE content_id=?1",
	[SEARCH_PRUNE] = "DELETE FROM content_search_index WHERE NOT EXISTS(SELECT 1 FROM content_item "
		"WHERE content_item.id=content_search_index.content_id AND content_item.delete_time=0)",
	[SEARCH_STATS] = "SELECT live.total,docs.total,docs.updated,docs.dirty,live.missing FROM "
		"(SELECT count(*) AS total,count(*)-count(idx.content_id) AS missing FROM content_item c "
		"LEFT JOIN content_search_index idx ON idx.content_id=c.id WHERE c.delete_time=0) live CROSS JOIN "
		"(SELECT count(*) AS total,coalesce(max(update_time),0) AS updated,coalesce(sum(postings_dirty),0) AS dirty "
		"FROM content_search_index) docs"
};

bool Search_Configure(const xvalue* options)
{
	static const int defaults[] = {100, 200, 120, 60, 35, 10, 50, 20, 12, 15};
	static const int maximums[] = {1000, 1000, 1000, 1000, 1000, 1000, 200, 1000, 100, 100};
	for (size_t i = 0; i < SEARCH_WEIGHT_COUNT; i++) {
		int64 weight = ValueHas(options, SearchWeightNames[i]) ? ValueInt(options, SearchWeightNames[i]) : defaults[i];
		Search.weights[i] = weight < 0 ? 0 : weight > maximums[i] ? maximums[i] : (int)weight;
	}
	Search.recentDays = Pack_Limit(ValueInt(options, "freshnessWindowDays"), 30, 3650);
	Search.minLength = Pack_Limit(ValueInt(options, "minQueryLength"), 1, 32);
	Search.maxResults = Pack_Limit(ValueInt(options, "maxResultLimit"), 100, 100);
	Search.maxRebuild = Pack_Limit(ValueInt(options, "maxRebuildRows"), 1000, 10000);
	return true;
}

static bool Search_AppendText(xstrbuf* sql, const ContentModelColumn* column, bool publicOnly)
{
	if (!column || (publicOnly && !column->publicField)) return xrtStrBufAppend(sql, XRT_STR_LITERAL("''"));
	if (*column->searchExpression) return xrtStrBufAppend(sql, xrtStrView(column->searchExpression));
	return xrtStrBufAppendFormat(sql, "coalesce(CAST(content_item.\"%s\" AS TEXT),'')", column->column);
}

static bool Search_AppendBody(xstrbuf* sql, bool publicOnly)
{
	if (!xrtStrBufAppend(sql, XRT_STR_LITERAL("content_item.title"))) return false;
	for (const ContentModelColumn* column = Content_ModelColumns(); column->name; column++) {
		if (!column->searchable || !strcmp(column->column, "title") || (publicOnly && !column->publicField)) continue;
		if (!xrtStrBufAppend(sql, XRT_STR_LITERAL(" || ' ' || ")) || !Search_AppendText(sql, column, publicOnly)) return false;
	}
	return true;
}

static bool Search_PrepareSource(void)
{
	const ContentModelColumn* summary = NULL, *slug = NULL, *keywords = NULL;
	bool privateBody = false;
	for (const ContentModelColumn* column = Content_ModelColumns(); column->name; column++) {
		if (!column->searchable) continue;
		privateBody |= !column->publicField;
		if (!strcmp(column->name, "summary")) summary = column;
		if (!strcmp(column->role, "slug") || (!slug && !strcmp(column->name, "slug"))) slug = column;
		if (!strcmp(column->name, "keywords")) keywords = column;
	}
	if (!keywords) keywords = slug;
	xstrbuf sql = {0};
	xstrview comma = XRT_STR_LITERAL(",");
	xstrview null = XRT_STR_LITERAL("NULL");
	bool ok = xrtStrBufAppend(&sql, XRT_STR_LITERAL("SELECT id,status,update_time,title,")) &&
		Search_AppendText(&sql, summary, false) && xrtStrBufAppend(&sql, comma) &&
		Search_AppendText(&sql, keywords, false) && xrtStrBufAppend(&sql, comma) &&
		Search_AppendBody(&sql, false) && xrtStrBufAppend(&sql, comma) &&
		(summary && !summary->publicField ? Search_AppendText(&sql, summary, true) : xrtStrBufAppend(&sql, null)) &&
		xrtStrBufAppend(&sql, comma) &&
		(keywords && !keywords->publicField ? Search_AppendText(&sql, keywords, true) : xrtStrBufAppend(&sql, null)) &&
		xrtStrBufAppend(&sql, comma) &&
		(privateBody ? Search_AppendBody(&sql, true) : xrtStrBufAppend(&sql, null)) &&
		xrtStrBufAppend(&sql, XRT_STR_LITERAL(" FROM content_item WHERE delete_time=0"));
	char* one = ok ? xrtFormat("%s AND id=?1", sql.Data) : NULL;
	/* Skip unchanged rows before the upsert so a missing RETURNING row always means failure.
	 * Explicit rebuilds must still repair missing postings for identical text. */
	char* batch = one ? xrtFormat("WITH excluded(" SEARCH_COLUMNS ") AS (%s) SELECT * FROM excluded "
		"WHERE ?3 OR NOT EXISTS(SELECT 1 FROM content_search_index WHERE content_id=excluded.content_id "
		"AND postings_dirty=0 AND status=excluded.status AND update_time=excluded.update_time "
		"AND NOT " SEARCH_TEXT_CHANGED ") ORDER BY content_id LIMIT ?1 OFFSET ?2", sql.Data) : NULL;
	ok = one && batch && (Search.stmt[SEARCH_READ_DOC] = XP_SQL(Search.db, one)) &&
		(Search.stmt[SEARCH_READ_BATCH] = XP_SQL(Search.db, batch));
	xrtFree(batch);
	xrtFree(one);
	xrtStrBufFree(&sql);
	return ok;
}

static bool Search_CollectGrams(const char* text, bool publicField)
{
	size_t size = text ? strlen(text) : 0;
	if (size < 3) return true;
	uint32* grams = xrtArrayAdd(&Search.grams, size - 2);
	if (!grams) return false;
	uint32 gram = ((uint32)Search_Fold(text[0]) << 8) | Search_Fold(text[1]);
	for (size_t i = 2; i < size; i++) {
		gram = ((gram << 8) | Search_Fold(text[i])) & 0xffffffu;
		grams[i - 2] = (gram << 1) | (publicField ? 1u : 0u);
	}
	return true;
}

static int Search_CompareGrams(const void* first, const void* second)
{
	uint32 a = *(const uint32*)first, b = *(const uint32*)second;
	return a < b ? -1 : a > b ? 1 : 0;
}

/* A missing index is valid during repair. An ignored delete or an incomplete cascade is not. */
static bool Search_Remove(int64 id, bool document)
{
	sqlite3_stmt* remove = Search.stmt[document ? SEARCH_DELETE_DOC : SEARCH_DELETE_GRAMS];
	sqlite3_stmt* verify = Search.stmt[SEARCH_VERIFY_DELETE];
	return Pack_Done(remove, Pack_BindInt(remove, 1, id)) &&
		Pack_Done(verify, Pack_BindInt(verify, 1, id) && Pack_BindInt(verify, 2, document));
}

static bool Search_WriteGrams(sqlite3_stmt* source, int64 id)
{
	/* Search_AppendBody already includes the title and every searchable field,
	 * including summary and keywords. A NULL public body shares the full text. */
	const char* body = (const char*)sqlite3_column_text(source, 6);
	const char* visible = (const char*)sqlite3_column_text(source, 9);
	Search.grams.Count = 0;
	if (!body || !Search_CollectGrams(body, !visible) || !Search_CollectGrams(visible, true) ||
		!Search_Remove(id, false)) return false;
	uint32* entries = (uint32*)Search.grams.Data;
	size_t count = Search.grams.Count;
	if (count > 1) qsort(entries, count, sizeof(*entries), Search_CompareGrams);
	sqlite3_stmt* insert = Search.stmt[SEARCH_INSERT_GRAM];
	for (size_t i = 0; i < count;) {
		uint32 gram = entries[i] >> 1;
		do { i++; } while (i < count && (entries[i] >> 1) == gram);
		if (!Pack_Done(insert, Pack_BindInt(insert, 1, gram) && Pack_BindInt(insert, 2, id) &&
			Pack_BindInt(insert, 3, entries[i - 1] & 1u)) || sqlite3_changes(Search.db) != 1) return false;
	}
	sqlite3_stmt* clean = Search.stmt[SEARCH_CLEAN_DOC];
	return Pack_Done(clean, Pack_BindInt(clean, 1, id)) && sqlite3_changes(Search.db) == 1;
}

static bool Search_WriteDoc(sqlite3_stmt* source, bool force)
{
	int64 id = sqlite3_column_int64(source, 0);
	xtime updated = sqlite3_column_int64(source, 2);
	sqlite3_stmt* write = Search.stmt[SEARCH_WRITE_DOC];
	bool bound = Pack_BindInt(write, 1, id) && Pack_BindInt(write, 2, sqlite3_column_int64(source, 1)) &&
		Pack_BindInt(write, 3, updated) && Pack_BindInt(write, 11, force);
	for (int i = 3; bound && i < 10; i++) {
		const char* text = (const char*)sqlite3_column_text(source, i);
		bound = text ? Pack_BindText(write, i + 1, text) : sqlite3_bind_null(write, i + 1) == SQLITE_OK;
	}
	bool ok = bound && sqlite3_step(write) == SQLITE_ROW;
	bool dirty = ok && sqlite3_column_int(write, 0) != 0;
	ok = ok && sqlite3_step(write) == SQLITE_DONE;
	Pack_Reset(write);
	return ok && (!dirty || Search_WriteGrams(source, id));
}

bool Search_RebuildRows(int limit, int64 offset, bool force, int* indexed, bool* more)
{
	*indexed = 0;
	*more = false;
	sqlite3_stmt* stmt = Search.stmt[SEARCH_READ_BATCH];
	bool ok = Pack_BindInt(stmt, 1, limit < 0 ? -1 : limit + 1) && Pack_BindInt(stmt, 2, offset) && Pack_BindInt(stmt, 3, force);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		if (limit >= 0 && *indexed == limit) { *more = true; break; }
		ok = Search_WriteDoc(stmt, force);
		if (ok && limit >= 0) ++*indexed;
	}
	Pack_Reset(stmt);
	return ok && (*more || rc == SQLITE_DONE);
}

bool Search_SyncItem(sqlite3* db, int64 id)
{
	if (db != Search.db) return false;
	sqlite3_stmt* stmt = Search.stmt[SEARCH_READ_DOC];
	int rc = Pack_BindInt(stmt, 1, id) ? sqlite3_step(stmt) : SQLITE_ERROR;
	bool ok = rc == SQLITE_ROW && Search_WriteDoc(stmt, false);
	Pack_Reset(stmt);
	return ok;
}

const char* Search_AfterWrite(sqlite3* db, const ContentMutation* mutation)
{
	if (db != Search.db) return "search database unavailable";
	bool ok = mutation->kind == CONTENT_SAVE_ITEM ? Search_SyncItem(db, mutation->id) :
		Search_Remove(mutation->id, true);
	return ok ? NULL : "could not update search index";
}

bool Search_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	Search.db = db;
	if (!xrtArrayInit(&Search.grams, sizeof(uint32))) return false;
	for (size_t i = 0; i < SEARCH_STATEMENT_COUNT; i++)
		if (SearchSql[i] && !(Search.stmt[i] = XP_SQL(db, SearchSql[i]))) return false;
	int indexed;
	bool more;
	if (!Search_PrepareSource() ||
		sqlite3_create_function_v2(db, "content_search_weighted_score", 6, SQLITE_UTF8 | SQLITE_DIRECTONLY, NULL,
			Search_ScoreSql, NULL, NULL, NULL) != SQLITE_OK ||
		sqlite3_create_function_v2(db, "content_search_matches", 5, SQLITE_UTF8 | SQLITE_DIRECTONLY, NULL,
			Search_MatchSql, NULL, NULL, NULL) != SQLITE_OK ||
		!Search_PrepareQueries() || !Pack_Done(Search.stmt[SEARCH_PRUNE], true) ||
		!Search_RebuildRows(-1, 0, false, &indexed, &more)) return false;
	char* href = xrtFormat("/admin/view/plugin/%s/pack/content_search", xid);
	XAdminMenuDecl menu = {.key = "content.search", .title = "内容搜索",
		.type = 1, .open_type = "_component", .href = href, .sort = 270, .visible = true};
	bool ok = href && Content_RegisterPackMenu(handle, &menu) == 0;
	xrtFree(href);
	return ok;
}

void Search_Stop(void)
{
	for (size_t i = 0; i < SEARCH_STATEMENT_COUNT; i++) sqlite3_finalize(Search.stmt[i]);
	for (size_t scope = 0; scope < SEARCH_SCOPE_COUNT; scope++) {
		for (size_t variant = 0; variant < SEARCH_QUERY_VARIANTS; variant++) {
			SearchQueryPair* reads = &Search.reads[scope][variant];
			sqlite3_finalize(reads->count.query.statement);
			sqlite3_finalize(reads->list.query.statement);
		}
	}
	xrtArrayUnit(&Search.grams);
	memset(&Search, 0, sizeof(Search));
}
