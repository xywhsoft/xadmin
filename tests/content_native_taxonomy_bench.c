/* Compiled into the isolated taxonomy benchmark plugin. */
static xvalue* TaxonomyBenchManual(sqlite3_stmt* stmt, int64 id)
{
	bool bound = sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK;
	xvalue* item = bound && sqlite3_step(stmt) == SQLITE_ROW ? Content_ReadItem(stmt, CONTENT_PROJECT_DETAIL) : NULL;
	sqlite3_reset(stmt);
	sqlite3_clear_bindings(stmt);
	return item;
}

static void TaxonomyBenchmark(XS_ServerObject server, XS_HostObject host, XS_RequestObject req,
	XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	const char* sql = "SELECT id,title,status,is_draft,create_time,update_time,category_id,publish_time,\"f_score\","
		TAG_PROJECTION_SQL "," TOPIC_PROJECTION_SQL " FROM content_item WHERE delete_time=0 AND is_draft=0 AND status>=1 AND id=?1";
	sqlite3_stmt* native = G_Content.publicDetail, *manual = NULL;
	bool ok = Core_Prepare(G_Content.db, &manual, sql);
	int status;
	xvalue* actual = ok ? Content_ReadDetail(native, 1, true, &status) : NULL;
	xvalue* expected = ok ? TaxonomyBenchManual(manual, 1) : NULL;
	ok = actual && expected && ValueCount(ValueGet(actual, "tagIds")) == 3 && ValueCount(ValueGet(actual, "topicIds")) == 2 &&
		xrtValueEqual(actual, expected);
	xrtValueRelease(actual);
	xrtValueRelease(expected);
	const int total = 500;
	int first = (int)(Core_QueryInteger(req, "sample", 0) & 1);
	int64 elapsed[2] = {0};
	int steps[2] = {0}, scans[2] = {0}, sorts[2] = {0}, reprepares[2] = {0};
	for (int pass = 0; ok && pass < 2; pass++) {
		int mode = (first + pass) & 1;
		sqlite3_stmt* stmt = mode ? manual : native;
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 1);
		uint64 start = XAdmin_MonotonicUs();
		for (int i = 0; ok && i < total; i++) {
			int64 id = (i * 31) % 10000 + 1;
			xvalue* item = mode ? TaxonomyBenchManual(stmt, id) : Content_ReadDetail(stmt, id, true, &status);
			ok = item != NULL;
			xrtValueRelease(item);
		}
		elapsed[mode] = (int64)(XAdmin_MonotonicUs() - start);
		steps[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 0);
		scans[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 0);
		sorts[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 0);
		reprepares[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 0);
	}
	sqlite3_finalize(manual);
	ok = ok && steps[0] == steps[1] && !scans[0] && !scans[1] && !sorts[0] && !sorts[1] && !reprepares[0] && !reprepares[1];
	xvalue* result = Core_Result(ok ? NULL : "taxonomy query paths differ");
	ValueSetInt(result, "queries", total);
	ValueSetInt(result, "vmSteps", steps[0]);
	ValueSetInt(result, "manualSteps", steps[1]);
	ValueSetInt(result, "scans", scans[0] + scans[1]);
	ValueSetInt(result, "sorts", sorts[0] + sorts[1]);
	ValueSetInt(result, "reprepares", reprepares[0] + reprepares[1]);
	ValueSetInt(result, "generatedUs", elapsed[0]);
	ValueSetInt(result, "handwrittenUs", elapsed[1]);
	Core_Reply(resp, 200, result);
}
