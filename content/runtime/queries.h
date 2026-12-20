#ifndef XADMIN_CONTENT_QUERIES_H
#define XADMIN_CONTENT_QUERIES_H

/* SQL literals use the columns and field mappings written by the generator. */
#define CONTENT_ADMIN_WHERE " WHERE content_item.delete_time=0"
#define CONTENT_DRAFT_WHERE " WHERE content_item.delete_time=0 AND content_item.is_draft=1"
#ifdef CONTENT_DETAIL_KEY_COLUMN
#define CONTENT_DETAIL_KEY_WHERE " AND content_item." CONTENT_DETAIL_KEY_COLUMN "=?1 AND content_item." CONTENT_DETAIL_KEY_COLUMN "<>''"
#define CONTENT_DETAIL_KEY_ORDER " ORDER BY content_item.id LIMIT 1"
#endif
#define CONTENT_PARAMETER_TEXT(index) #index
#define CONTENT_PARAMETER(index) "?" CONTENT_PARAMETER_TEXT(index)
#if CONTENT_POLICY_ENABLED || CONTENT_SITE_COUNT
#define CONTENT_PUBLIC_HTML "Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\nReferrer-Policy: no-referrer\r\n"
#else
#define CONTENT_PUBLIC_HTML CORE_HTML
#endif
#if !CONTENT_POLICY_ENABLED
#define CONTENT_POLICY_SQL(parameter) ""
#endif
#ifndef ContentPolicy_Batch
#define ContentPolicy_Batch(reader, begin) ((void)0)
#endif
#define CONTENT_LIST_POLICY CONTENT_POLICY_SQL(CONTENT_PARAMETER(CONTENT_LIST_READER_INDEX))
#define CONTENT_PAGE_SQL(query, key, direction) query " ORDER BY content_item." key " " direction ",content_item.id " direction " LIMIT ?4 OFFSET ?5"
#define CONTENT_LIST_SQL(query, key) {CONTENT_PAGE_SQL(query, key, "DESC"), CONTENT_PAGE_SQL(query, key, "ASC")}
#define CONTENT_LIST_SCOPE_SQL(query, extra) {CONTENT_LIST_SQL(query, "id"), CONTENT_LIST_SQL(query, "title"), \
	CONTENT_LIST_SQL(query, "status"), CONTENT_LIST_SQL(query, "create_time"), CONTENT_LIST_SQL(query, "update_time") extra(query)}

#define CONTENT_CURSOR_ORDER(key, direction) " ORDER BY content_item." key " " direction ",content_item.id " direction " LIMIT ?4"
#define CONTENT_CURSOR_AT CONTENT_PARAMETER(CONTENT_CURSOR_FIRST_PARAMETER)
#define CONTENT_CURSOR_TIE CONTENT_PARAMETER(CONTENT_CURSOR_SECOND_PARAMETER)
#define CONTENT_CURSOR_STATEMENTS(query, key, comparison, direction, bound) { \
	query CONTENT_CURSOR_ORDER(key, direction), query " AND " bound comparison CONTENT_CURSOR_ORDER(key, direction)}
#define CONTENT_CURSOR_PLANS(query) { \
	{CONTENT_CURSOR_STATEMENTS(query, "id", "<" CONTENT_CURSOR_AT, "DESC", "content_item.id"), \
	 CONTENT_CURSOR_STATEMENTS(query, "id", ">" CONTENT_CURSOR_AT, "ASC", "content_item.id")}, \
	{CONTENT_CURSOR_STATEMENTS(query, "update_time", "<(" CONTENT_CURSOR_AT "," CONTENT_CURSOR_TIE ")", "DESC", "(content_item.update_time,content_item.id)"), \
	 CONTENT_CURSOR_STATEMENTS(query, "update_time", ">(" CONTENT_CURSOR_AT "," CONTENT_CURSOR_TIE ")", "ASC", "(content_item.update_time,content_item.id)")}}
#define CONTENT_CURSOR_BASE CONTENT_LIST_SELECT CONTENT_PUBLIC_WHERE CONTENT_PUBLIC_FILTER CONTENT_PACK_LIST_FILTER_SQL CONTENT_LIST_POLICY
static const char* const CONTENT_CURSORS[1 + CONTENT_HAS_CATEGORY][CONTENT_CURSOR_SORT_COUNT][2][2] = {
	CONTENT_CURSOR_PLANS(CONTENT_CURSOR_BASE),
#if CONTENT_HAS_CATEGORY
	CONTENT_CURSOR_PLANS(CONTENT_CURSOR_BASE " AND content_item.category_id=?6"),
#endif
};
#undef CONTENT_CURSOR_BASE
#undef CONTENT_CURSOR_PLANS
#undef CONTENT_CURSOR_STATEMENTS
#undef CONTENT_CURSOR_TIE
#undef CONTENT_CURSOR_AT
#undef CONTENT_CURSOR_ORDER

static const char* const CONTENT_LISTS[CONTENT_LIST_SCOPE_COUNT][CONTENT_SORT_COUNT][2] = {
	CONTENT_LIST_SCOPE_SQL(CONTENT_LIST_SELECT CONTENT_PUBLIC_WHERE CONTENT_PUBLIC_FILTER CONTENT_PACK_LIST_FILTER_SQL CONTENT_LIST_POLICY, CONTENT_PUBLIC_SORTS),
	CONTENT_LIST_SCOPE_SQL(CONTENT_SELECT CONTENT_ADMIN_WHERE CONTENT_FILTER CONTENT_PACK_LIST_FILTER_SQL, CONTENT_ADMIN_SORTS),
	CONTENT_LIST_SCOPE_SQL(CONTENT_SELECT CONTENT_DRAFT_WHERE CONTENT_FILTER CONTENT_PACK_LIST_FILTER_SQL, CONTENT_ADMIN_SORTS),
#if CONTENT_HAS_CATEGORY
	CONTENT_LIST_SCOPE_SQL(CONTENT_LIST_SELECT CONTENT_PUBLIC_WHERE " AND content_item.category_id=?6" CONTENT_PUBLIC_FILTER CONTENT_PACK_LIST_FILTER_SQL CONTENT_LIST_POLICY, CONTENT_PUBLIC_SORTS),
	CONTENT_LIST_SCOPE_SQL(CONTENT_SELECT CONTENT_ADMIN_WHERE " AND content_item.category_id=?6" CONTENT_FILTER CONTENT_PACK_LIST_FILTER_SQL, CONTENT_ADMIN_SORTS),
	CONTENT_LIST_SCOPE_SQL(CONTENT_SELECT CONTENT_DRAFT_WHERE " AND content_item.category_id=?6" CONTENT_FILTER CONTENT_PACK_LIST_FILTER_SQL, CONTENT_ADMIN_SORTS),
#endif
};
/* Reuse the active sort index for counts without visiting every article body.
 * Category counts keep their own more selective plan. */
#define CONTENT_COUNT_SELECT "SELECT count(*) FROM content_item INDEXED BY idx_cms_active_order"
static const char* const CONTENT_COUNTS[CONTENT_LIST_SCOPE_COUNT] = {
	CONTENT_COUNT_SELECT CONTENT_PUBLIC_WHERE CONTENT_PUBLIC_FILTER CONTENT_PACK_LIST_FILTER_SQL CONTENT_LIST_POLICY,
	CONTENT_COUNT_SELECT CONTENT_ADMIN_WHERE CONTENT_FILTER CONTENT_PACK_LIST_FILTER_SQL,
	CONTENT_COUNT_SELECT CONTENT_DRAFT_WHERE CONTENT_FILTER CONTENT_PACK_LIST_FILTER_SQL,
#if CONTENT_HAS_CATEGORY
	"SELECT count(*) FROM content_item" CONTENT_PUBLIC_WHERE " AND category_id=?6" CONTENT_PUBLIC_FILTER CONTENT_PACK_LIST_FILTER_SQL CONTENT_LIST_POLICY,
	"SELECT count(*) FROM content_item" CONTENT_ADMIN_WHERE " AND category_id=?6" CONTENT_FILTER CONTENT_PACK_LIST_FILTER_SQL,
	"SELECT count(*) FROM content_item" CONTENT_DRAFT_WHERE " AND category_id=?6" CONTENT_FILTER CONTENT_PACK_LIST_FILTER_SQL,
#endif
};
#undef CONTENT_COUNT_SELECT
#undef CONTENT_PAGE_SQL
#undef CONTENT_LIST_SQL
#undef CONTENT_LIST_SCOPE_SQL
#undef CONTENT_LIST_POLICY

static int Content_SortIndex(const char* name, bool publicOnly)
{
	static const char* const keys[] = {"id", "title", "status", "create_time", "update_time"};
	for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
		if (!strcmp(name, keys[i])) return i;
	if (!strcmp(name, "createTime")) return 3;
	if (!strcmp(name, "updateTime")) return 4;
	for (int i = 0; CONTENT_FIELD_SORTS[i].name; i++)
		if ((!publicOnly || CONTENT_FIELD_SORTS[i].publicField) && !strcmp(name, CONTENT_FIELD_SORTS[i].name))
			return (int)(sizeof(keys) / sizeof(keys[0])) + i;
	return -1;
}

static bool Content_PrepareProjection(sqlite3* db, sqlite3_stmt** stmt, const char* sql, int columns)
{
	if (!Core_Prepare(db, stmt, sql)) return false;
	int actual = sqlite3_column_count(*stmt);
	if (actual == columns) return true;
	printf("[content] expected %d projection columns, prepared %d\n", columns, actual);
	sqlite3_finalize(*stmt);
	*stmt = NULL;
	return false;
}

static bool Content_PrepareQueries(sqlite3* db)
{
	if (!Core_Exec(db, "CREATE INDEX IF NOT EXISTS idx_cms_public_title ON content_item(title,id) "
		"WHERE delete_time=0 AND is_draft=0;" CONTENT_INDEXED_SORTS_SQL)) return false;
#ifdef CONTENT_MODEL_SELECT
	if (!Content_PrepareProjection(db, &G_Content.modelDetail, CONTENT_MODEL_SELECT CONTENT_ADMIN_WHERE
		" AND content_item.id=?1", 8 + CONTENT_FIELD_COUNT)) return false;
#endif
#ifdef CONTENT_DETAIL_KEY_COLUMN
	if (!Core_Exec(db, "CREATE INDEX IF NOT EXISTS " CONTENT_DETAIL_KEY_INDEX " ON content_item("
			CONTENT_DETAIL_KEY_COLUMN ",id) WHERE delete_time=0 AND " CONTENT_DETAIL_KEY_COLUMN "<>''") ||
		!Content_PrepareProjection(db, &G_Content.publicDetailKey, CONTENT_DETAIL_SELECT CONTENT_PUBLIC_WHERE
			CONTENT_DETAIL_KEY_WHERE CONTENT_POLICY_SQL("?2") CONTENT_DETAIL_KEY_ORDER, CONTENT_DETAIL_COLUMN_COUNT) ||
		!Content_PrepareProjection(db, &G_Content.adminDetailKey, CONTENT_SELECT CONTENT_ADMIN_WHERE
			CONTENT_DETAIL_KEY_WHERE CONTENT_DETAIL_KEY_ORDER, CONTENT_ADMIN_COLUMN_COUNT)) return false;
#endif
#if CONTENT_HAS_CATEGORY
	if (!Core_Exec(db, "CREATE INDEX IF NOT EXISTS idx_content_category_order ON content_item(category_id,update_time DESC,id DESC) WHERE delete_time=0") ||
		!Content_PrepareProjection(db, &G_Content.categoryContents, CONTENT_LIST_PROJECTION " FROM content_item INDEXED BY idx_content_category_order"
		CONTENT_READ_JOINS CONTENT_PUBLIC_WHERE " AND content_item.category_id=?1" CONTENT_POLICY_SQL("?3")
		" ORDER BY content_item.update_time DESC,content_item.id DESC LIMIT ?2", CONTENT_LIST_COLUMN_COUNT)) return false;
#endif
#if CONTENT_POLICY_ENABLED
	if (!Core_Prepare(db, &G_Content.publicExists, "SELECT 1 FROM content_item" CONTENT_PUBLIC_WHERE " AND id=?1")) return false;
#endif
	if (!Content_PrepareProjection(db, &G_Content.adminDetail, CONTENT_SELECT CONTENT_ADMIN_WHERE " AND content_item.id=?",
		CONTENT_ADMIN_COLUMN_COUNT) ||
		!Content_PrepareProjection(db, &G_Content.publicDetail, CONTENT_DETAIL_SELECT CONTENT_PUBLIC_WHERE
		" AND content_item.id=?1" CONTENT_POLICY_SQL("?2"), CONTENT_DETAIL_COLUMN_COUNT) ||
		!Core_Prepare(db, &G_Content.publicReadable, "SELECT 1 FROM content_item" CONTENT_PUBLIC_WHERE " AND id=?1" CONTENT_POLICY_SQL("?2")) ||
		!Core_Prepare(db, &G_Content.insert, CONTENT_INSERT_SQL) ||
		!Core_Prepare(db, &G_Content.update, CONTENT_UPDATE_SQL) ||
		!Core_Prepare(db, &G_Content.remove, CONTENT_SOFT_DELETE ?
			"UPDATE content_item SET delete_time=?2 WHERE id=?1 AND delete_time=0" :
			"DELETE FROM content_item WHERE id=? AND delete_time=0")) return false;
	for (size_t scope = 0; scope < CONTENT_LIST_SCOPE_COUNT; scope++) {
		if (!Core_Prepare(db, &G_Content.counts[scope], CONTENT_COUNTS[scope])) return false;
		int columns = scope % CONTENT_LIST_BASE_COUNT == CONTENT_LIST_PUBLIC ? CONTENT_LIST_COLUMN_COUNT : CONTENT_ADMIN_COLUMN_COUNT;
		for (size_t sort = 0; sort < CONTENT_SORT_COUNT; sort++)
			for (size_t asc = 0; asc < 2; asc++)
				if (!Content_PrepareProjection(db, &G_Content.lists[scope][sort][asc], CONTENT_LISTS[scope][sort][asc], columns)) return false;
	}
	/* Independent API readers own their cursor cache. HTML requests can still
	 * use cursors on the writer connection, prepared on first use below. */
#if !CONTENT_PARALLEL_LIST
	for (size_t scope = 0; scope <= CONTENT_HAS_CATEGORY; scope++)
		for (size_t sort = 0; sort < CONTENT_CURSOR_SORT_COUNT; sort++)
			for (size_t asc = 0; asc < 2; asc++)
				for (size_t after = 0; after < 2; after++)
					if (!Content_PrepareProjection(db, &G_Content.cursors[scope][sort][asc][after],
						CONTENT_CURSORS[scope][sort][asc][after], CONTENT_LIST_COLUMN_COUNT)) return false;
#endif
	return true;
}

int Content_PublicStatus(void)
{
	return CONTENT_PUBLISH_STATUS;
}

bool Content_HasCategory(void)
{
	return CONTENT_HAS_CATEGORY;
}

const char* Content_SiteTitle(void)
{
	return CONTENT_TITLE;
}

const char* Content_PublicTextColumn(const char* field)
{
	for (const ContentModelColumn* column = CONTENT_MODEL_COLUMNS; field && column->name; column++)
		if (column->publicField && column->text && !strcmp(field, column->name)) return column->column;
	return NULL;
}

const ContentModelColumn* Content_ModelColumns(void)
{
	return CONTENT_MODEL_COLUMNS;
}

bool Content_PublicCountsHidden(void)
{
#if CONTENT_POLICY_ENABLED
	return true;
#else
	return false;
#endif
}

static void Content_ReplyRead(XS_ResponseObject resp, int status, xvalue* result, bool publicOnly)
{
#if CONTENT_POLICY_ENABLED
	if (publicOnly) {
		Core_ReplyHeaders(resp, status, result, "Content-Type: application/json; charset=utf-8\r\nCache-Control: private, no-store\r\n");
		return;
	}
#else
	(void)publicOnly;
#endif
	Core_Reply(resp, status, result);
}

static bool Content_QueryPublicId(sqlite3_stmt* stmt, int64 id)
{
	bool found = sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW;
	Core_Reset(stmt);
	return found;
}

bool Content_CanReadPublic(int64 id, XS_RequestObject request, xvalue* session)
{
	if (id <= 0) return false;
	sqlite3_stmt* stmt = G_Content.publicReadable;
#if CONTENT_POLICY_ENABLED
	ContentPolicyReader reader;
	ContentPolicy_Init(&reader, request, session);
	if (sqlite3_bind_pointer(stmt, 2, &reader, CONTENT_PUBLIC_READER_TYPE, NULL) != SQLITE_OK) {
		Core_Reset(stmt);
		return false;
	}
#else
	(void)request; (void)session;
#endif
	return Content_QueryPublicId(stmt, id);
}

static bool Content_PreparePolicyQuery(ContentPublicQuery* query, const char* prefix, const char* suffix, bool enforceAccess)
{
	const char* policy = enforceAccess ? CONTENT_POLICY_SQL(":content_reader") : "";
	char* sql = xrtFormat("%s%s%s%s", prefix, CONTENT_PUBLIC_WHERE, policy, suffix);
	bool ok = sql && Core_Prepare(G_Content.db, &query->statement, sql);
	xrtFree(sql);
#if CONTENT_POLICY_ENABLED
	if (ok && enforceAccess) ok = (query->readerIndex = sqlite3_bind_parameter_index(query->statement, ":content_reader")) > 0;
#endif
	return ok;
}

bool Content_PreparePublicQuery(ContentPublicQuery* query, const char* prefix, const char* suffix)
{
	return Content_PreparePolicyQuery(query, prefix, suffix, true);
}

const char* Content_PublicWhere(void)
{
	return CONTENT_PUBLIC_WHERE CONTENT_POLICY_SQL(":content_reader");
}

bool Content_PrepareReaderQuery(ContentPublicQuery* query, const char* sql)
{
	if (!Core_Prepare(G_Content.db, &query->statement, sql)) return false;
#if CONTENT_POLICY_ENABLED
	query->readerIndex = sqlite3_bind_parameter_index(query->statement, ":content_reader");
	return query->readerIndex > 0;
#else
	return true;
#endif
}

bool Content_PrepareAdminPublishedItems(sqlite3_stmt** stmt, const char* suffix)
{
	char* sql = xrtFormat("%s%s", CONTENT_SELECT CONTENT_PUBLIC_WHERE, suffix);
	bool ok = sql && Content_PrepareProjection(G_Content.db, stmt, sql, CONTENT_ADMIN_COLUMN_COUNT);
	xrtFree(sql);
	return ok;
}

bool Content_PrepareRankedItems(ContentPublicQuery* query, const char* ranked, const char* filter,
	const char* columns, const char* joins, bool admin)
{
	char* prefix = xrtFormat("WITH selected AS MATERIALIZED (%s", ranked);
	char* suffix = xrtFormat("%s ORDER BY score DESC,updated DESC,content_item.id DESC LIMIT :limit OFFSET :offset) "
		"%s%s FROM selected JOIN content_item ON content_item.id=selected.id%s%s "
		"ORDER BY selected.score DESC,selected.updated DESC,selected.id DESC",
		filter, admin ? CONTENT_ADMIN_PROJECTION : CONTENT_LIST_PROJECTION, columns, joins, CONTENT_READ_JOINS);
	bool ok = prefix && suffix;
	if (ok && admin) {
		/* Admin searches also include drafts and review rows. */
		char* sql = xrtFormat("%s%s%s", prefix, CONTENT_ADMIN_WHERE, suffix);
		ok = sql && Core_Prepare(G_Content.db, &query->statement, sql);
		xrtFree(sql);
	} else if (ok) ok = Content_PreparePublicQuery(query, prefix, suffix);
	xrtFree(suffix);
	xrtFree(prefix);
	return ok;
}

bool Content_PreparePublishedProjection(ContentPublicQuery* query, const char* columns, const char* from,
	const char* suffix, bool enforceAccess)
{
	char* prefix = xrtFormat("%s%s%s%s", CONTENT_LIST_PROJECTION, columns, from, CONTENT_READ_JOINS);
	bool ok = prefix && Content_PreparePolicyQuery(query, prefix, suffix, enforceAccess);
	xrtFree(prefix);
	return ok;
}

bool Content_PreparePublicContentQuery(ContentPublicQuery* query, const char* join, const char* suffix)
{
	char* prefix = xrtFormat("%s%s", CONTENT_LIST_SELECT, join);
	bool ok = prefix && Content_PreparePublicQuery(query, prefix, suffix);
	xrtFree(prefix);
	return ok;
}

bool Content_RunPublicQuery(ContentPublicQuery* query, XS_RequestObject request, xvalue* session,
	bool (*read)(sqlite3_stmt*, void*), void* data)
{
	sqlite3_stmt* stmt = query->statement;
	bool bound = true;
#if CONTENT_POLICY_ENABLED
	ContentPolicyReader reader;
	if (query->readerIndex > 0) {
		ContentPolicy_Init(&reader, request, session);
		ContentPolicy_Batch(&reader, true);
		bound = sqlite3_bind_pointer(stmt, query->readerIndex, &reader, CONTENT_PUBLIC_READER_TYPE, NULL) == SQLITE_OK;
	}
#else
	(void)request; (void)session;
#endif
	bool ok = bound && read(stmt, data);
	Core_Reset(stmt);
#if CONTENT_POLICY_ENABLED
	if (query->readerIndex > 0) ContentPolicy_Batch(&reader, false);
#endif
	return ok;
}

static xvalue* Content_ReadItem(sqlite3_stmt* stmt, enum ContentProjection projection)
{
	xvalue* item = ValueObject(), *data = ValueObject();
	int64 created = sqlite3_column_int64(stmt, 4), updated = sqlite3_column_int64(stmt, 5);
	bool ok = item && data && ValueSetInt(item, "id", sqlite3_column_int64(stmt, 0)) &&
		Core_ReadText(item, "title", stmt, 1) && Core_ReadInteger(item, "status", stmt, 2) &&
		Core_ReadBoolean(item, "isDraft", stmt, 3) && ValueSetInt(item, "createTime", created) &&
		ValueSetInt(item, "updateTime", updated) && (projection == CONTENT_PROJECT_MODEL ||
			(Core_SetDate(item, "createTimeText", created) &&
				(created == updated ? ValueSetRef(item, "updateTimeText", ValueGet(item, "createTimeText")) :
					Core_SetDate(item, "updateTimeText", updated)))) &&
		Core_ReadInteger(item, "categoryId", stmt, 6) &&
		Core_ReadInteger(item, "publishTime", stmt, 7) &&
		Content_ReadFields(data, stmt, projection) && ValueSetRef(item, "data", data);
#ifdef CONTENT_DETAIL_KEY_FIELD
	const xvalue* key = ValueGet(data, CONTENT_DETAIL_KEY_FIELD);
	if (ok && key) ok = ValueSetRef(item, CONTENT_DETAIL_KEY_PARAMETER, key);
#endif
#if CONTENT_PACK_READ_FIELDS
	if (projection != CONTENT_PROJECT_MODEL) ok = ok && Content_ReadPackFields(item, stmt, projection);
#endif
	/* Preserve the common view keys used by existing templates. */
	const xvalue* summary = ValueGet(data, "summary"), *cover = ValueGet(data, "cover");
	if (ok && summary) ok = ValueSetRef(item, "summary", summary);
	if (ok && cover) ok = ValueSetRef(item, "cover", cover);
	xrtValueRelease(data);
	if (ok) return item;
	xrtValueRelease(item);
	return NULL;
}

xvalue* Content_ReadPublicItem(sqlite3_stmt* stmt)
{
	return Content_ReadItem(stmt, CONTENT_PROJECT_LIST);
}

xvalue* Content_ReadAdminItem(sqlite3_stmt* stmt)
{
	return Content_ReadItem(stmt, CONTENT_PROJECT_ADMIN);
}

bool Content_CollectPublicItems(sqlite3_stmt* stmt, void* result)
{
	xvalue* rows = result;
	int rc;
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = Content_ReadPublicItem(stmt);
		if (!row || !ValueArrayOwn(rows, row)) return false;
	}
	return rc == SQLITE_DONE;
}

static xvalue* Content_ReadBoundItem(sqlite3_stmt* statement, enum ContentProjection projection, int* status)
{
	*status = 500;
	int rc = sqlite3_step(statement);
	xvalue* item = rc == SQLITE_ROW ? Content_ReadItem(statement, projection) : NULL;
	Core_Reset(statement);
	if (rc == SQLITE_DONE) *status = 404;
	else if (item) *status = 200;
	return item;
}

static xvalue* Content_ReadStoredItem(sqlite3_stmt* stmt, int64 id, enum ContentProjection projection, int* status)
{
	if (sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK) return Content_ReadBoundItem(stmt, projection, status);
	Core_Reset(stmt);
	*status = 500;
	return NULL;
}

#ifdef CONTENT_MODEL_SELECT
xvalue* Content_ReadModelItem(int64 id, int* status)
{
	return Content_ReadStoredItem(G_Content.modelDetail, id, CONTENT_PROJECT_MODEL, status);
}
#endif

static xvalue* Content_ReadBoundPublicDetail(sqlite3_stmt* stmt, XS_RequestObject req, xvalue* session, bool describe, int* status)
{
#if CONTENT_POLICY_ENABLED
	ContentPolicyReader reader;
	ContentPolicy_Init(&reader, req, session);
	if (sqlite3_bind_pointer(stmt, 2, &reader, CONTENT_PUBLIC_READER_TYPE, NULL) != SQLITE_OK) {
		Core_Reset(stmt);
		*status = 500;
		return NULL;
	}
#else
	(void)req; (void)session;
#endif
	xvalue* item = Content_ReadBoundItem(stmt, CONTENT_PROJECT_DETAIL, status);
#ifdef ContentPolicy_Describe
	if (item && describe && !ContentPolicy_Describe(item, &reader)) {
		xrtValueRelease(item);
		item = NULL;
		*status = 500;
	}
#else
	(void)describe;
#endif
	return item;
}

static xvalue* Content_LoadPublicDetail(int64 id, XS_RequestObject req, xvalue* session, bool describe, int* status)
{
	sqlite3_stmt* stmt = G_Content.publicDetail;
	if (sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK)
		return Content_ReadBoundPublicDetail(stmt, req, session, describe, status);
	Core_Reset(stmt);
	*status = 500;
	return NULL;
}

xvalue* Content_ReadPublicDetail(int64 id, XS_RequestObject req, xvalue* session, int* status)
{
	*status = 400;
	return id > 0 ? Content_LoadPublicDetail(id, req, session, false, status) : NULL;
}

#ifdef CONTENT_DETAIL_KEY_COLUMN
const char* Content_DetailKeyColumn(void)
{
	return CONTENT_DETAIL_KEY_COLUMN;
}

static xvalue* Content_LoadDetailKey(const char* key, XS_RequestObject req, xvalue* session,
	bool admin, bool describe, int* status)
{
	*status = 400;
	if (!key || !*key) return NULL;
	sqlite3_stmt* stmt = admin ? G_Content.adminDetailKey : G_Content.publicDetailKey;
	if (sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC) == SQLITE_OK)
		return admin ? Content_ReadBoundItem(stmt, CONTENT_PROJECT_ADMIN, status) :
			Content_ReadBoundPublicDetail(stmt, req, session, describe, status);
	Core_Reset(stmt);
	*status = 500;
	return NULL;
}

xvalue* Content_ReadPublicDetailKey(const char* key, XS_RequestObject req, xvalue* session, int* status)
{
	return Content_LoadDetailKey(key, req, session, false, false, status);
}
#endif

#if CONTENT_HAS_CATEGORY
xvalue* Content_ReadPublicCategory(int64 category, int64 limit, XS_RequestObject request, xvalue* session)
{
	if (category <= 0 || limit <= 0) return NULL;
	xvalue* rows = ValueArray();
	sqlite3_stmt* stmt = G_Content.categoryContents;
	bool ok = rows && sqlite3_bind_int64(stmt, 1, category) == SQLITE_OK && sqlite3_bind_int64(stmt, 2, limit) == SQLITE_OK;
#if CONTENT_POLICY_ENABLED
	ContentPolicyReader reader;
	ContentPolicy_Init(&reader, request, session);
	ContentPolicy_Batch(&reader, true);
	ok = ok && sqlite3_bind_pointer(stmt, 3, &reader, CONTENT_PUBLIC_READER_TYPE, NULL) == SQLITE_OK;
#else
	(void)request; (void)session;
#endif
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* item = Content_ReadItem(stmt, CONTENT_PROJECT_LIST);
		ok = item && ValueArrayOwn(rows, item);
	}
	Core_Reset(stmt);
	ContentPolicy_Batch(&reader, false);
	if (ok && rc == SQLITE_DONE) return rows;
	xrtValueRelease(rows);
	return NULL;
}
#endif

#endif
