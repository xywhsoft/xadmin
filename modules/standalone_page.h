/* 独立页面只在主路由未命中时按 URI 输出原文，不参与路由权限配置。
 * useTemplate/cacheSeconds 仅保留数据库和管理 API 兼容性。 */

typedef struct StandalonePage {
	str header;
	str content;
	size_t size;
	struct StandalonePage* next;
} StandalonePage;

typedef struct StandaloneIndex {
	xmap* byUri; /* value: StandalonePage*；多个 URI 可指向同一页 */
	StandalonePage* pages;
} StandaloneIndex;

static StandaloneIndex G_StandaloneIndex;
static char* G_SitePagePath;

static str Standalone_NormalizeHeader(const char* header)
{
	size_t len, i, n = 0;
	str out;

	if (!header || !header[0]) return xrtStrDup(HTTP_CT_HTML);
	len = strlen(header);
	if (len > ((size_t)-1 - 4) / 2) return NULL;
	out = xrtMalloc(len * 2 + 4);
	if (!out) return NULL;
	for (i = 0; i < len; i++) {
		if (header[i] == '\n' && (i == 0 || header[i-1] != '\r')) out[n++] = '\r';
		out[n++] = header[i];
	}
	if (n < 2 || out[n-2] != '\r' || out[n-1] != '\n') {
		out[n++] = '\r'; out[n++] = '\n';
	}
	out[n] = '\0';
	return out;
}

/* Protocol 持有 G_RequestLock，且注册的静态/动态路由优先。 */
bool StandalonePage_Dispatch(const char* uri, XS_ResponseObject resp)
{
	StandalonePage* const* found;
	const StandalonePage* page;
	if (!G_StandaloneIndex.byUri || !uri) return false;
	found = xrtMapGet(G_StandaloneIndex.byUri, KeyView(uri));
	if (!found) return false;
	page = *found;
	if (xsHttpReplyAuto(resp, 200, page->header, page->content, page->size) != 0 && !resp->replied)
		xsHttpReplyAuto(resp, 500, HTTP_CT_TEXT, "could not reply with standalone page", 0);
	return true;
}

static void Standalone_FreeIndex(StandaloneIndex* index)
{
	if (index->byUri) xrtMapDestroy(index->byUri);
	while (index->pages) {
		StandalonePage* page = index->pages;
		index->pages = page->next;
		xrtFree(page->header);
		xrtFree(page->content);
		xrtFree(page);
	}
	index->byUri = NULL;
}

static bool Standalone_BindingSpace(char c)
{
	return c == ' ' || c == '\t' || c == '\r';
}

static bool Standalone_IndexUris(xmap* byUri, const char* uris, StandalonePage* page)
{
	/* /plugin-static/ is a separate fallback after standalone dispatch.
	 * Leave it to that handler, including when reloading legacy bindings. */
	static const char pluginStatic[] = "/plugin-static/";
	const char* line = uris;
	while (*line) {
		const char* next = strchr(line, '\n');
		const char* end = next ? next : line + strlen(line);
		while (line < end && Standalone_BindingSpace(*line)) line++;
		while (end > line && Standalone_BindingSpace(end[-1])) end--;
		size_t len = (size_t)(end - line);
		if (len && !(len >= sizeof(pluginStatic) - 1 && !memcmp(line, pluginStatic, sizeof(pluginStatic) - 1))) {
			StandalonePage** slot = xrtMapGetOrAdd(byUri, KeyViewN(line, len), NULL);
			if (!slot) return false;
			if (!*slot) *slot = page; /* highest enabled id wins, as before */
		}
		if (!next) break;
		line = next + 1;
	}
	return true;
}

/* Build a separate snapshot. A failed read or allocation leaves the live index
 * untouched. Do not insert/update uris: those rows configure registered routes,
 * possibly for a different owner now or after a plugin starts. */
static bool Standalone_BuildIndex(StandaloneIndex* staged)
{
	sqlite3_stmt* stmt = NULL;
	int rc;
	bool ok = false;

	staged->byUri = xrtMapCreate(sizeof(StandalonePage*));
	if (!staged->byUri || sqlite3_prepare_v2(G_DB,
		"SELECT uris,header,content FROM standalone_page WHERE status='enabled' ORDER BY id DESC",
		-1, &stmt, NULL) != SQLITE_OK) goto done;
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		const char* uris = (const char*)sqlite3_column_text(stmt, 0);
		const char* header = (const char*)sqlite3_column_text(stmt, 1);
		const char* content = (const char*)sqlite3_column_text(stmt, 2);
		StandalonePage* page;
		if (!uris || !header || !content) goto done;
		if (!uris[0]) continue;
		page = xrtMalloc(sizeof(*page));
		if (!page) goto done;
		page->next = staged->pages;
		staged->pages = page;
		page->header = xrtStrDup(header[0] ? header : HTTP_CT_HTML);
		page->content = xrtStrDup(content);
		if (!page->header || !page->content) goto done;
		page->size = strlen(page->content);
		if (!Standalone_IndexUris(staged->byUri, uris, page)) goto done;
	}
	ok = rc == SQLITE_DONE;
done:
	if (sqlite3_finalize(stmt) != SQLITE_OK) ok = false;
	return ok;
}

static void Standalone_PublishIndex(StandaloneIndex* staged)
{
	StandaloneIndex old = G_StandaloneIndex;
	G_StandaloneIndex = *staged;
	*staged = (StandaloneIndex){0};
	Standalone_FreeIndex(&old);
}

static bool Standalone_BeginWrite(void)
{
	/* Own the outer transaction: only a durable commit can publish the index. */
	return sqlite3_exec(G_DB, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK;
}

static bool Standalone_FinishWrite(bool written)
{
	StandaloneIndex staged = {0};
	if (written && Standalone_BuildIndex(&staged) &&
		sqlite3_exec(G_DB, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) {
		Standalone_PublishIndex(&staged);
		return true;
	}
	if (!sqlite3_get_autocommit(G_DB) && sqlite3_exec(G_DB, "ROLLBACK", NULL, NULL, NULL) != SQLITE_OK)
		printf("[xadmin][error] could not roll back standalone page write\n");
	Standalone_FreeIndex(&staged);
	return false;
}

bool StandalonePage_Init(void)
{
	StandaloneIndex staged = {0};
	char* sitePath = xrtPathJoin(AppPath, "site");
	printf("        StandalonePage_Init\n");
	if (!sitePath || sqlite3_exec(G_DB,
		"CREATE TABLE IF NOT EXISTS standalone_page ("
		"id INTEGER PRIMARY KEY AUTOINCREMENT,"
		"title TEXT NOT NULL DEFAULT '',"
		"status TEXT NOT NULL DEFAULT 'draft',"
		"uris TEXT NOT NULL DEFAULT '',"
		"header TEXT NOT NULL DEFAULT '',"
		"useTemplate INTEGER NOT NULL DEFAULT 0,"
		"content TEXT NOT NULL DEFAULT '',"
		"cacheSeconds INTEGER NOT NULL DEFAULT 0,"
		"createTime INTEGER NOT NULL DEFAULT 0,"
		"updateTime INTEGER NOT NULL DEFAULT 0)", NULL, NULL, NULL) != SQLITE_OK ||
		!Standalone_BuildIndex(&staged)) {
		printf("[xadmin][error] could not initialize standalone pages\n");
		Standalone_FreeIndex(&staged);
		xrtFree(sitePath);
		return false;
	}
	Standalone_PublishIndex(&staged);
	xrtFree(G_SitePagePath);
	G_SitePagePath = sitePath;

	/* Built-in public site routes retain their existing permission defaults. */
	Notify_ExecSQLIgnore("UPDATE uris SET isBackend = 0, needAuth = 0 WHERE uri IN "
		"('/', '/features', '/plugins', '/capabilities', '/content-system', '/docs', "
		"'/docs/plugin', '/docs/content', '/docs/capability', '/download', '/demo')");
	return true;
}

void StandalonePage_Unit(void)
{
	printf("        StandalonePage_Unit \n");
	Standalone_FreeIndex(&G_StandaloneIndex);
	xrtFree(G_SitePagePath);
	G_SitePagePath = NULL;
}

/* ---- 前台站点页面 ---- */

static void Site_LoadPage(XS_ResponseObject resp, int code, const char* contentType, const char* page)
{
	char* file = G_SitePagePath ? xrtPathJoin(G_SitePagePath, page) : NULL;
	size_t size = 0;
	str html = file ? (str)xrtFileReadAll(file, &size) : NULL;

	if (!html) {
		xsHttpReplyAuto(resp, 404, HTTP_CT_HTML, "<h1>404</h1>", 0);
		xrtFree(file);
		return;
	}
	xsHttpReplyAuto(resp, code, contentType, html, size);
	xrtFree(html);
	xrtFree(file);
}
