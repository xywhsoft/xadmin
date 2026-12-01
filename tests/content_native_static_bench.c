/* Added only to the generated static pack in the performance fixture. */
static xfile StaticBench_HandLookup(sqlite3_stmt* stmt, const char* relative, size_t* size)
{
	char url[320];
	int length = snprintf(url, sizeof(url), "%s%s", StaticPack.artifacts.urlPrefix, relative);
	if (length <= 0 || length >= sizeof(url)) return NULL;
	if (!Pack_BindText(stmt, 1, url) || !Pack_BindInt(stmt, 2, Content_PublicStatus()) ||
		sqlite3_step(stmt) != SQLITE_ROW || !sqlite3_column_int(stmt, 1) ||
		!sqlite3_column_int(stmt, 4) || sqlite3_column_int(stmt, 5)) {
		Pack_Reset(stmt);
		return NULL;
	}
	const char* key = (const char*)sqlite3_column_text(stmt, 2);
	int64 bytes = sqlite3_column_int64(stmt, 3);
	char name[70];
	bool valid = key && sqlite3_column_bytes(stmt, 2) == 64 &&
		strspn(key, "0123456789abcdef") == 64 && bytes > 0 && bytes <= 16 * 1024 * 1024;
	if (valid) {
		memcpy(name, key, 64);
		memcpy(name + 64, ".html", sizeof(".html"));
	}
	Pack_Reset(stmt);
	if (!valid) return NULL;
	xfileoptions options = {.Flags = XFILE_READ | XFILE_NOFOLLOW, .Share = XFILE_SHARE_READ | XFILE_SHARE_DELETE};
	xfile file = xrtRootFileOpen(StaticPack.artifacts.root, name, &options);
	xfileinfo info;
	if (file && (!xrtFileStat(file, &info) || info.Type != XFILE_TYPE_FILE || info.Size != (uint64)bytes)) {
		xrtClose(file);
		return NULL;
	}
	*size = (size_t)bytes;
	return file;
}

static xfile StaticBench_PackLookup(const char* relative, size_t* size)
{
	StaticArtifact row;
	if (StaticArtifacts_Find(&StaticPack.artifacts, relative, &row) != STATIC_ARTIFACT_FOUND ||
		!row.published || !row.valid || row.restricted) return NULL;
	*size = row.size;
	return StaticFiles_Read(StaticPack.artifacts.root, row.fileKey, row.size);
}

static bool StaticBench_Sample(sqlite3_stmt* hand, const char* relative, bool manual, xstrbuf* html)
{
	size_t size = 0, read = 0;
	xfile file = manual ? StaticBench_HandLookup(hand, relative, &size) : StaticBench_PackLookup(relative, &size);
	if (!file) return false;
	bool ok = xrtStrBufResize(html, size) && xrtReadFull(file, html->Data, size, &read) && read == size;
	return xrtClose(file) && ok;
}

void StaticBench_Read(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	char relative[64];
	snprintf(relative, sizeof(relative), "content/%lld.html", (long long)Pack_Query(req, "id", 0));
	sqlite3_stmt* hand = XP_SQL(StaticPack.db,
		"SELECT a.target_id,coalesce(c.delete_time=0 AND c.is_draft=0 AND c.status>=?2,0),"
		"f.file_key,f.size,f.valid,f.restricted FROM static_artifact a "
		"LEFT JOIN content_item c ON c.id=a.target_id AND a.target_type='content' "
		"LEFT JOIN static_artifact_file f ON f.artifact_id=a.id "
		"WHERE a.path=?1 COLLATE NOCASE ORDER BY a.id DESC LIMIT 1");
	xstrbuf html[2] = {{0}, {0}};
	const int iterations = 500;
	int64 elapsed[2] = {0}, vm[2] = {0};
	int order = (int)(Pack_Query(req, "sample", 0) & 1);
	bool ok = hand != NULL;
	for (int pass = 0; ok && pass < 2; pass++) {
		int path = pass ^ order;
		sqlite3_stmt* stmt = path ? hand : StaticPack.artifacts.find;
		ok = StaticBench_Sample(hand, relative, path, &html[path]);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 1);
		double start = xrtTimer();
		for (int i = 0; ok && i < iterations; i++) ok = StaticBench_Sample(hand, relative, path, &html[path]);
		elapsed[path] = (int64)((xrtTimer() - start) * 1000000);
		vm[path] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 1);
		ok = ok && !sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 1) &&
			!sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 1) &&
			!sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 1);
	}
	ok = ok && html[0].Size == html[1].Size && html[0].Size > 8192 &&
		!memcmp(html[0].Data, html[1].Data, html[0].Size) && vm[0] == vm[1] && vm[0] > 0;
	xvalue* reply = ValueObject();
	bool report = reply && ValueSetInt(reply, "iterations", iterations) && ValueSetInt(reply, "bytes", html[0].Size) &&
		ValueSetInt(reply, "generatedUs", elapsed[0]) && ValueSetInt(reply, "handwrittenUs", elapsed[1]) && ValueSetInt(reply, "vm", vm[0]);
	xrtStrBufFree(&html[0]);
	xrtStrBufFree(&html[1]);
	sqlite3_finalize(hand);
	Pack_Reply(resp, 200, reply, ok && report, ok && report ? NULL : "static artifact comparison failed");
}
