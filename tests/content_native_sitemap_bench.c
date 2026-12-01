/* Appended to the disposable plugin's sitemap_document.c. */
static bool SitemapBench_Manual(sqlite3_stmt* stmt, bool rss, int page, xstrbuf* body)
{
	bool ok = sqlite3_bind_int64(stmt, 1, rss ? Sitemap.maxRss : SITEMAP_PAGE_ROWS) == SQLITE_OK;
	if (rss) ok = ok && xrtStrBufAppendFormat(body, XML_DECL "<rss version=\"2.0\"><channel><title>%s</title><link>", Sitemap.xid) &&
		Sitemap_Escape(body, xrtStrView(Sitemap.baseUrl)) &&
		xrtStrBufAppendFormat(body, "/plugin/%s</link><description>%s feed</description>\n", Sitemap.xid, Sitemap.xid);
	else ok = ok && sqlite3_bind_int64(stmt, 2, (page - 1) * SITEMAP_PAGE_ROWS) == SQLITE_OK && Sitemap_Text(body, XML_DECL URLSET);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) ok = Sitemap_AppendEntry(body, stmt, rss);
	sqlite3_reset(stmt);
	sqlite3_clear_bindings(stmt);
	return ok && rc == SQLITE_DONE && Sitemap_Text(body, rss ? "</channel></rss>\n" : "</urlset>\n");
}

void SitemapBench_Render(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	bool rss = Pack_Query(req, "rss", 0) == 1;
	const char* sql = rss ?
		"SELECT content_item.id,'',content_item.title,content_item.\"f_abstract\" FROM content_item "
		"WHERE content_item.delete_time=0 AND content_item.is_draft=0 AND content_item.status>=1 "
		"ORDER BY content_item.update_time DESC,content_item.id DESC LIMIT ?1" :
		"SELECT content_item.id,'' FROM content_item "
		"WHERE content_item.delete_time=0 AND content_item.is_draft=0 AND content_item.status>=1 "
		"ORDER BY content_item.update_time DESC,content_item.id DESC LIMIT ?1 OFFSET ?2";
	sqlite3_stmt* handwritten = XP_SQL(Sitemap.db, sql);
	sqlite3_stmt* generated = rss ? Sitemap.feed.statement : Sitemap.page.statement;
	enum SitemapDocument kind = rss ? SITEMAP_RSS : SITEMAP_XML;
	xstrbuf generatedBody = {0}, manualBody = {0};
	bool ok = handwritten && Sitemap_BuildDocument(kind, 3, &generatedBody) && SitemapBench_Manual(handwritten, rss, 3, &manualBody) &&
		generatedBody.Size == manualBody.Size && !memcmp(generatedBody.Data, manualBody.Data, generatedBody.Size);
	xrtStrBufFree(&generatedBody);
	xrtStrBufFree(&manualBody);

	const int documents = rss ? 24 : 12;
	int first = (int)(Pack_Query(req, "sample", 0) & 1);
	int steps[2] = {0}, scans[2] = {0}, sorts = 0, reprepares = 0;
	int64 elapsed[2] = {0}, written[2] = {0};
	for (int pass = 0; ok && pass < 2; pass++) {
		int mode = (first + pass) & 1;
		sqlite3_stmt* stmt = mode ? handwritten : generated;
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 1);
		uint64 start = XAdmin_MonotonicUs();
		for (int i = 0; ok && i < documents; i++) {
			int page = (i & 1) ? 1 : 3;
			xstrbuf body = {0};
			ok = mode ? SitemapBench_Manual(stmt, rss, page, &body) : Sitemap_BuildDocument(kind, page, &body);
			written[mode] += body.Size;
			xrtStrBufFree(&body);
		}
		elapsed[mode] = (int64)(XAdmin_MonotonicUs() - start);
		steps[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 0);
		scans[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 0);
		sorts += sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 0);
		reprepares += sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 0);
	}
	sqlite3_finalize(handwritten);
	xvalue* result = ValueObject();
	ok = result && ValueSetInt(result, "documents", documents) && ValueSetInt(result, "bytes", written[0]) &&
		ValueSetInt(result, "vmSteps", steps[0]) && ValueSetInt(result, "handwrittenVmSteps", steps[1]) &&
		ValueSetInt(result, "scanSteps", scans[0]) && ValueSetInt(result, "handwrittenScanSteps", scans[1]) &&
		ValueSetInt(result, "sorts", sorts) && ValueSetInt(result, "reprepares", reprepares) &&
		ValueSetInt(result, "generatedUs", elapsed[0]) && ValueSetInt(result, "handwrittenUs", elapsed[1]) &&
		ok && written[0] == written[1] && steps[0] == steps[1] && scans[0] == scans[1] && !sorts && !reprepares;
	Pack_Reply(resp, 200, result, ok, ok ? NULL : "sitemap queries or output differ");
}
