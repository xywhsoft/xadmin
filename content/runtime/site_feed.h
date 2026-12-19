/* Called under the host lock. A provider only reads its own published rows,
 * never recursively renders a page and never borrows the caller's query string. */
typedef struct ContentFeedService {
	size_t size;
	xvalue* (*recent)(xvalue* session, int limit);
} ContentFeedService;

#if CONTENT_INDEX_PAGE
static ContentPublicQuery ContentFeedQuery;

static bool Content_CollectFeed(sqlite3_stmt* stmt, void* output)
{
	int rc;
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		bool ok = row && Core_ReadText(row, "title", stmt, 1) &&
			ValueSetBool(row, "linked", CONTENT_DETAIL_PAGE_ENABLED) &&
			ValueSetBool(row, "plain", !CONTENT_DETAIL_PAGE_ENABLED);
#if CONTENT_DETAIL_PAGE_ENABLED
		char url[160];
		snprintf(url, sizeof(url), "/plugin/%s/detail?id=%lld", CONTENT_XID, (long long)sqlite3_column_int64(stmt, 0));
		ok = ok && ValueSetText(row, "href", url);
#endif
		ok = ok && ValueArrayRef(output, row);
		xrtValueRelease(row);
		if (!ok) return false;
	}
	return rc == SQLITE_DONE;
}

static xvalue* Content_Recent(xvalue* session, int limit)
{
	if (limit < 1 || limit > 12) return NULL;
	xvalue* rows = ValueArray();
	Content_LockWriter();
	bool ok = rows && sqlite3_bind_int(ContentFeedQuery.statement, sqlite3_bind_parameter_index(ContentFeedQuery.statement, ":site_limit"), limit) == SQLITE_OK &&
		Content_RunPublicQuery(&ContentFeedQuery, NULL, session, Content_CollectFeed, rows);
	Content_UnlockWriter();
	if (ok) return rows;
	xrtValueRelease(rows);
	return NULL;
}

static bool Content_StartFeed(XAdminPluginHandle handle)
{
	static const ContentFeedService service = {sizeof(ContentFeedService), Content_Recent};
	XAdminServiceDecl decl = {"content.feed." CONTENT_XID, 1, 0, CONTENT_XID, 0, sizeof(service), ""};
	return Content_PreparePublicQuery(&ContentFeedQuery, "SELECT id,title FROM content_item",
		" ORDER BY content_item.id DESC LIMIT :site_limit") &&
		!XAdmin_RegisterService(handle, &decl, &service);
}
#endif

#if CONTENT_SITE_COUNT
static bool Content_AssembleFeeds(xvalue* page, xvalue* session)
{
	for (unsigned i = 0; i < CONTENT_SITE_COUNT; i++) {
		char name[128], key[32];
		snprintf(name, sizeof(name), "content.feed.%s", CONTENT_SITE_MODELS[i]);
		XAdminServiceLease lease = NULL;
		const void* table = NULL;
		xvalue* rows = NULL;
		if (XAdmin_AcquireService(NULL, name, 1, &lease, &table) == 0) {
			const ContentFeedService* service = table;
			if (service && service->size == sizeof(*service) && service->recent)
				rows = service->recent(session, CONTENT_SITE_LIMIT);
			XAdmin_ReleaseService(lease);
		}
		snprintf(key, sizeof(key), "siteMissing%u", i);
		bool ok = ValueSetBool(page, key, !rows);
		snprintf(key, sizeof(key), "siteEmpty%u", i);
		ok = ok && ValueSetBool(page, key, rows && !ValueCount(rows));
		snprintf(key, sizeof(key), "siteItems%u", i);
		if (!rows) rows = ValueArray();
		ok = ok && rows && ValueSetRef(page, key, rows);
		xrtValueRelease(rows);
		if (!ok) return false;
	}
	return true;
}
#endif
