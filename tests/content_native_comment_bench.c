/* Injected into the comment translation unit in the isolated fixture. */
static xvalue* Comment_BenchHandwritten(sqlite3_stmt* stmt, int64 content)
{
	xvalue* rows = ValueArray();
	bool ok = rows && sqlite3_bind_int64(stmt, 1, content) == SQLITE_OK && sqlite3_bind_int64(stmt, 2, 20) == SQLITE_OK;
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = row && ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0)) &&
			ValueSetInt(row, "contentId", sqlite3_column_int64(stmt, 1)) && ValueSetInt(row, "parentId", sqlite3_column_int64(stmt, 2)) &&
			ValueSetText(row, "authorName", (const char*)sqlite3_column_text(stmt, 3)) &&
			ValueSetText(row, "body", (const char*)sqlite3_column_text(stmt, 4)) && ValueSetInt(row, "status", sqlite3_column_int64(stmt, 5)) &&
			ValueSetInt(row, "createTime", sqlite3_column_int64(stmt, 6));
		if (ok) ok = ValueArrayOwn(rows, row);
		else xrtValueRelease(row);
	}
	sqlite3_reset(stmt);
	sqlite3_clear_bindings(stmt);
	if (ok && rc == SQLITE_DONE) return rows;
	xrtValueRelease(rows);
	return NULL;
}

void Comment_Benchmark(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	const int count = 500;
	int sample = (int)Comment_Query(req, "sample", 0);
	const char* sql = "SELECT id,content_id,parent_id,author_name,body,status,create_time FROM comment_item INDEXED BY idx_comment_public_order "
		"WHERE content_id=?1 AND status=1 AND delete_time=0 ORDER BY create_time,id LIMIT ?2";
	sqlite3_stmt* manual = XP_SQL(CommentDb, sql), *native = CommentStmt[COMMENT_READ_LIST];
	xvalue* actual = Comment_ReadRows(1, 20), *expected = manual ? Comment_BenchHandwritten(manual, 1) : NULL;
	bool ok = actual && expected && ValueCount(actual) == 20 && xrtValueEqual(actual, expected);
	xrtValueRelease(actual);
	xrtValueRelease(expected);
	int steps[2] = {0}, scans[2] = {0}, sorts[2] = {0}, reprepares[2] = {0};
	int64 elapsed[2] = {0};
	for (int pass = 0; ok && pass < 2; pass++) {
		int mode = (sample + pass) & 1;
		sqlite3_stmt* stmt = mode ? manual : native;
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 1);
		uint64 start = XAdmin_MonotonicUs();
		for (int i = 0; ok && i < count; i++) {
			int64 content = (i + sample) % 100 + 1;
			xvalue* rows = mode ? Comment_BenchHandwritten(stmt, content) : Comment_ReadRows(content, 20);
			ok = rows && ValueCount(rows) == 20;
			xrtValueRelease(rows);
		}
		elapsed[mode] = (int64)(XAdmin_MonotonicUs() - start);
		steps[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 0);
		scans[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 0);
		sorts[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 0);
		reprepares[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 0);
	}
	sqlite3_finalize(manual);
	xvalue* result = ValueObject();
	bool reported = result && ValueSetInt(result, "queries", count) && ValueSetInt(result, "vmSteps", steps[0]) &&
		ValueSetInt(result, "manualVmSteps", steps[1]) && ValueSetInt(result, "scans", scans[0] + scans[1]) &&
		ValueSetInt(result, "sorts", sorts[0] + sorts[1]) && ValueSetInt(result, "reprepares", reprepares[0] + reprepares[1]) &&
		ValueSetInt(result, "generatedUs", elapsed[0]) && ValueSetInt(result, "handwrittenUs", elapsed[1]);
	ok = ok && reported && steps[0] == steps[1] && !scans[0] && !scans[1] && !sorts[0] && !sorts[1] && !reprepares[0] && !reprepares[1];
	Comment_Reply(resp, 200, result, ok ? NULL : "comment benchmark query paths differ", ok);
}
