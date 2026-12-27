static bool Content_ParseCursor(const char* cursor, bool byId, int64* key, int64* id)
{
	if (!strcmp(cursor, "start")) return true;
	if (!byId) {
		if (strncmp(cursor, "xrt:", 4)) return false;
		cursor += 4;
	}
	if (*cursor < '0' || *cursor > '9') return false;
	if (byId) return Core_ParseInteger(cursor, key) && *key > 0;
	const char* end = strchr(cursor, ':');
	return end && end[1] >= '0' && end[1] <= '9' &&
		xrtIntParse(xrtStrViewN(cursor, (size_t)(end - cursor)), 10, 0, key) &&
		Core_ParseInteger(end + 1, id) && *id > 0;
}

static xvalue* Content_ReadListOn(ContentStatements* runtime, XS_RequestObject req, xvalue* session,
	enum ContentListScope scope, bool html, int* statusCode)
{
	if (xsReqMethodID(req) != XHTTP_METHOD_GET && xsReqMethodID(req) != XHTTP_METHOD_HEAD) {
		*statusCode = 405;
		return Core_Result("method not allowed");
	}
	char sortBy[100] = {0}, sortDir[16] = {0};
	xsReqQueryValue(req, "sortBy", sortBy, sizeof(sortBy));
	xsReqQueryValue(req, "sortDir", sortDir, sizeof(sortDir));
	int64 pageSize = xrtAtomic32Load(&G_PageSize, XMEMORY_RELAXED);
	int64 page = Core_QueryInteger(req, "page", 1), limit = Core_QueryInteger(req, "limit", pageSize);
	int64 status = Core_QueryInteger(req, "status", -1), draft = Core_QueryInteger(req, "draft", -1);
	if (page < 1) page = 1;
	if (limit < 1) limit = pageSize;
	if (limit > 200) limit = 200;
	if (page - 1 > INT64_MAX / limit) {
		*statusCode = 400;
		return Core_Result("page out of range");
	}
	bool publicOnly = scope == CONTENT_LIST_PUBLIC;
	char cursor[48] = {0};
	int cursorLength = publicOnly ? xsReqQueryValue(req, "cursor", cursor, sizeof(cursor)) : 0;
	bool cursorMode = cursorLength > 0;
	int sort = Content_SortIndex(sortBy, publicOnly);
	bool unknownSort = *sortBy && sort < 0;
	bool ascending = sort < 0 ? CONTENT_ASC : !strcmp(sortDir, "asc");
	if (sort < 0) sort = publicOnly ? CONTENT_PUBLIC_SORT : CONTENT_SORT;
	if (cursorMode && !*sortBy) { sort = 4; ascending = !strcmp(sortDir, "asc"); }
	bool byId = sort == 0;
	int64 cursorKey = 0, cursorId = 0;
	if (cursorMode && (unknownSort || cursorLength >= (int)sizeof(cursor) - 1 || (!byId && sort != 4) ||
		!Content_ParseCursor(cursor, byId, &cursorKey, &cursorId))) {
		*statusCode = 400;
		return Core_Result("cursor requires id or update_time sort and a valid position");
	}
	if (scope == CONTENT_LIST_DRAFTS) draft = 1;
	if (publicOnly) draft = -1;
	int64 category = CONTENT_HAS_CATEGORY ? Core_QueryInteger(req, "categoryId", 0) : 0;
	int queryScope = scope + (category > 0 ? CONTENT_LIST_BASE_COUNT : 0);
	bool after = cursorMode && strcmp(cursor, "start");
	int cursorSort = byId ? CONTENT_CURSOR_ID : CONTENT_CURSOR_UPDATED;
	sqlite3_stmt** rowSlot = cursorMode ? &runtime->cursors[category > 0][cursorSort][ascending][after] : &runtime->lists[queryScope][sort][ascending];
	sqlite3_stmt** countSlot = !cursorMode || Core_QueryInteger(req, "count", 0) == 1 ? &runtime->counts[queryScope] : NULL;
	if (!*rowSlot || (countSlot && !*countSlot)) {
		const char* sql = cursorMode ? CONTENT_CURSORS[category > 0][cursorSort][ascending][after] : CONTENT_LISTS[queryScope][sort][ascending];
		int columns = publicOnly ? CONTENT_LIST_COLUMN_COUNT : CONTENT_ADMIN_COLUMN_COUNT;
		if (
#if CONTENT_PARALLEL_LIST
			(runtime != &G_Content && !Content_ConnectReader(runtime)) ||
#endif
			(!*rowSlot && !Content_PrepareProjection(runtime->db, rowSlot, sql, columns)) ||
			(countSlot && !*countSlot && !Core_Prepare(runtime->db, countSlot, CONTENT_COUNTS[queryScope]))) {
			*statusCode = 500;
			return Core_Result("content reader unavailable");
		}
	}
	sqlite3_stmt* rows = *rowSlot;
	sqlite3_stmt* count = countSlot ? *countSlot : NULL;
	char local[161];
	char* search = Core_QueryText(req, "q", local, sizeof(local));
	xvalue* items = ValueArray();
	xvalue* result = NULL;
	bool bound = true;
#if CONTENT_POLICY_ENABLED
	ContentPolicyReader reader;
	if (publicOnly) {
		ContentPolicy_Init(&reader, req, session);
		ContentPolicy_Batch(&reader, true);
		bound = (!count || sqlite3_bind_pointer(count, CONTENT_LIST_READER_INDEX, &reader, CONTENT_PUBLIC_READER_TYPE, NULL) == SQLITE_OK) &&
			sqlite3_bind_pointer(rows, CONTENT_LIST_READER_INDEX, &reader, CONTENT_PUBLIC_READER_TYPE, NULL) == SQLITE_OK;
	}
#else
	(void)session;
#endif
	/* Keep the count cursor on its result while the rows are selected, so both
	 * statements see the same SQLite snapshot. */
	bool ok = search && items && bound && (!count || (Content_BindList(count, status, draft, search, req, publicOnly, category) &&
		sqlite3_step(count) == SQLITE_ROW));
	int64 total = ok && count ? sqlite3_column_int64(count, 0) : 0;
	int64 offset = cursorMode ? 0 : (page - 1) * limit;
	/* LIMIT 0 bypasses the row scan and sorter for an empty or out-of-range page. */
	int64 take = count && offset >= total ? 0 : limit + cursorMode;
	ok = ok && Content_BindList(rows, status, draft, search, req, publicOnly, category) &&
		sqlite3_bind_int64(rows, 4, take) == SQLITE_OK;
	if (ok && after)
		ok = sqlite3_bind_int64(rows, CONTENT_CURSOR_FIRST_PARAMETER, cursorKey) == SQLITE_OK &&
			(byId || sqlite3_bind_int64(rows, CONTENT_CURSOR_SECOND_PARAMETER, cursorId) == SQLITE_OK);
	if (ok && !cursorMode) ok = sqlite3_bind_int64(rows, 5, offset) == SQLITE_OK;
	int rc = SQLITE_ERROR;
	bool more = false;
	int64 seen = 0;
	while (ok && (rc = sqlite3_step(rows)) == SQLITE_ROW) {
		if (cursorMode && ++seen >= limit) {
			if (seen > limit) { more = true; break; }
			cursorId = sqlite3_column_int64(rows, 0);
			if (!byId) cursorKey = sqlite3_column_int64(rows, 5);
		}
		xvalue* item = Content_ReadItem(rows, publicOnly ? CONTENT_PROJECT_LIST : CONTENT_PROJECT_ADMIN);
		ok = item && ValueArrayOwn(items, item);
	}
	Core_Reset(rows);
	if (ok && (rc == SQLITE_DONE || more)) {
		char next[48] = {0};
		if (more && byId) snprintf(next, sizeof(next), "%lld", (long long)cursorId);
		else if (more) snprintf(next, sizeof(next), "xrt:%lld:%lld", (long long)cursorKey, (long long)cursorId);
		result = Core_Result(NULL);
		if (result) {
			ok = (!count || ValueSetInt(result, "count", total)) &&
				(!html || ValueSetText(result, "query", search)) &&
				(cursorMode ? ValueSetText(result, "nextCursor", next) && ValueSetBool(result, "hasMore", more) : ValueSetInt(result, "page", page)) &&
				ValueSetInt(result, "pageSize", limit) && ValueSetBool(result, "scanLimitReached", false) &&
				(category <= 0 || ValueSetInt(result, "categoryId", category)) &&
				ValueSetRef(result, "data", items);
			if (!ok) { xrtValueRelease(result); result = NULL; }
		}
	}
	if (count) Core_Reset(count);
	if (search != local) xrtFree(search);
	if (publicOnly) ContentPolicy_Batch(&reader, false);
	xrtValueRelease(items);
	*statusCode = result ? 200 : 500;
	return result ? result : Core_Result("content query failed");
}

static xvalue* Content_ReadList(XS_RequestObject req, xvalue* session, enum ContentListScope scope, bool html, int* statusCode)
{
	Content_LockWriter();
	xvalue* result = Content_ReadListOn(&G_Content, req, session, scope, html, statusCode);
	Content_UnlockWriter();
	return result;
}

void Content_ReplyStandardList(XS_RequestObject req, XS_ResponseObject resp, xvalue* session, bool admin)
{
	int status;
	xvalue* result = Content_ReadList(req, session, admin ? CONTENT_LIST_ADMIN : CONTENT_LIST_PUBLIC, false, &status);
	Content_ReplyRead(resp, status, result, !admin);
}

#define CONTENT_LIST_HANDLER(name, scope) \
	static void name(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, \
		XS_ResponseObject resp, xvalue* session) \
	{ \
		(void)server; (void)host; \
		int status; \
		xvalue* result = Content_ReadList(req, session, scope, false, &status); \
		Content_ReplyRead(resp, status, result, scope == CONTENT_LIST_PUBLIC); \
	}

static void Content_PublicList(XS_ServerObject server, XS_HostObject host, XS_RequestObject req,
	XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	int status;
#if CONTENT_PARALLEL_LIST
	ContentStatements* reader = Content_BorrowReader();
	xvalue* result = Content_ReadListOn(reader, req, session, CONTENT_LIST_PUBLIC, false, &status);
	Content_ReturnReader(reader);
#else
	xvalue* result = Content_ReadList(req, session, CONTENT_LIST_PUBLIC, false, &status);
#endif
	Content_ReplyRead(resp, status, result, true);
}
CONTENT_LIST_HANDLER(Content_AdminList, CONTENT_LIST_ADMIN)
CONTENT_LIST_HANDLER(Content_AdminDrafts, CONTENT_LIST_DRAFTS)
#undef CONTENT_LIST_HANDLER

static void Content_IndexPage(XS_ServerObject server, XS_HostObject host, XS_RequestObject req,
	XS_ResponseObject resp, xvalue* session)
{
#if CONTENT_DETAIL_PAGE_ENABLED
	if (Core_QueryInteger(req, "id", 0) > 0) {
		Content_DetailPage(server, host, req, resp, session);
		return;
	}
#ifdef CONTENT_DETAIL_KEY_COLUMN
	char key[512];
	int length = xsReqQueryValue(req, CONTENT_DETAIL_KEY_PARAMETER, key, sizeof(key));
	if (length > 0 && (size_t)length < sizeof(key) - 1) {
		Content_RenderDetailKey(key, req, resp, session);
		return;
	}
#endif
#endif
	(void)server; (void)host;
	int status;
	xvalue* page = Content_ReadList(req, session, CONTENT_LIST_PUBLIC, true, &status);
	if (status == 200) {
		int64 number = ValueInt(page, "page");
		int64 limit = ValueInt(page, "pageSize");
		int64 total = ValueInt(page, "count");
		bool ready = ValueSetText(page, "title", CONTENT_TITLE) && ValueSetText(page, "documentTitle", CONTENT_TITLE) &&
			ValueSetInt(page, "previousPage", number > 1 ? number - 1 : 0) &&
			ValueSetInt(page, "nextPage", total > 0 && number <= (total - 1) / limit ? number + 1 : 0);
#if CONTENT_PACK_LIST_FILTERS
		ready = ready && Content_SetPackListValues(page, req);
#endif
{{CORE_INDEX_DATA}}
#if CONTENT_SITE_COUNT
		if (ready) ready = Content_AssembleFeeds(page, session);
#endif
		if (ready) Core_RenderPage(resp, G_Content.indexPage, page, CONTENT_PUBLIC_HTML);
		else xsHttpReplyAuto(resp, 500, CONTENT_PUBLIC_HTML, "Could not render content", 0);
	} else xsHttpReplyAuto(resp, status, CONTENT_PUBLIC_HTML, "Could not list content", 0);
	xrtValueRelease(page);
}
