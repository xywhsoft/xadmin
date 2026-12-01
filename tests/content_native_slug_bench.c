/* Appended to the slug route source in the disposable benchmark plugin. */
static bool SlugBench_Read(sqlite3_stmt* stmt, const char* key, bool handwritten, xvalue* row)
{
	if (!handwritten) return Pack_BindText(stmt, Slug.lookupParameter, key) &&
		Content_RunPublicQuery(&Slug.resolve, NULL, NULL, Slug_ReadInfo, row);
	bool ok = sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC) == SQLITE_OK && Slug_ReadInfo(stmt, row);
	sqlite3_reset(stmt);
	sqlite3_clear_bindings(stmt);
	return ok;
}

void SlugBench_Resolve(XS_ServerObject server, XS_HostObject host, XS_RequestObject req,
	XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	sqlite3_stmt* manual = XP_SQL(Slug.db, "SELECT content_item.id,content_item.title,content_item.f_slug "
		"FROM content_item WHERE content_item.delete_time=0 AND content_item.is_draft=0 AND content_item.status>=1 "
		"AND content_item.f_slug=?1 AND content_item.f_slug<>'' ORDER BY content_item.id LIMIT 1");
	sqlite3_stmt* generated = Slug.resolve.statement;
	xvalue* actual = ValueObject(), *expected = ValueObject();
	bool ok = manual && actual && expected && SlugBench_Read(generated, "item-1", false, actual) &&
		SlugBench_Read(manual, "item-1", true, expected) && ValueInt(actual, "id") == 1 && xrtValueEqual(actual, expected);
	xrtValueRelease(actual);
	xrtValueRelease(expected);
	const int reads = 1000;
	int first = (int)(Pack_Query(req, "sample", 0) & 1);
	int steps[2] = {0}, scans = 0, sorts = 0, reprepares = 0;
	int64 elapsed[2] = {0};
	for (int pass = 0; ok && pass < 2; pass++) {
		int mode = (first + pass) & 1;
		sqlite3_stmt* stmt = mode ? manual : generated;
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 1);
		uint64 start = XAdmin_MonotonicUs();
		for (int i = 0; ok && i < reads; i++) {
			int id = i * 19 + 1;
			char key[32];
			snprintf(key, sizeof(key), "item-%d", id);
			xvalue* row = ValueObject();
			ok = row && SlugBench_Read(stmt, key, mode != 0, row) && ValueInt(row, "id") == (id % 3 ? id : 0);
			xrtValueRelease(row);
		}
		elapsed[mode] = (int64)(XAdmin_MonotonicUs() - start);
		steps[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 0);
		scans += sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 0);
		sorts += sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 0);
		reprepares += sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 0);
	}
	sqlite3_finalize(manual);
	xvalue* result = ValueObject();
	ok = result && ValueSetInt(result, "reads", reads) && ValueSetInt(result, "vmSteps", steps[0]) &&
		ValueSetInt(result, "handwrittenVmSteps", steps[1]) && ValueSetInt(result, "scans", scans) &&
		ValueSetInt(result, "sorts", sorts) && ValueSetInt(result, "reprepares", reprepares) &&
		ValueSetInt(result, "generatedUs", elapsed[0]) && ValueSetInt(result, "handwrittenUs", elapsed[1]) &&
		ok && steps[0] == steps[1] && !scans && !sorts && !reprepares;
	Pack_Reply(resp, 200, result, ok, ok ? NULL : "fixed-link query projections differ");
}
