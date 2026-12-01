/* Compiled only into the isolated benchmark site. */
static const char* CATEGORY_BENCH_SQL =
	"SELECT id,title,status,is_draft,create_time,update_time,category_id,publish_time,\"f_score\" "
	"FROM content_item INDEXED BY idx_content_category_order "
	"WHERE delete_time=0 AND is_draft=0 AND status>=1 AND category_id=?1 ORDER BY update_time DESC,id DESC LIMIT ?2";

static xvalue* CategoryBenchHandwritten(sqlite3_stmt* stmt, int64 category)
{
	xvalue* rows = ValueArray();
	bool ok = rows && sqlite3_bind_int64(stmt, 1, category) == SQLITE_OK && sqlite3_bind_int64(stmt, 2, 10) == SQLITE_OK;
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* item = Content_ReadItem(stmt, CONTENT_PROJECT_LIST);
		ok = item && ValueArrayOwn(rows, item);
	}
	sqlite3_reset(stmt);
	sqlite3_clear_bindings(stmt);
	if (ok && rc == SQLITE_DONE) return rows;
	xrtValueRelease(rows);
	return NULL;
}

static void CategoryBenchmark(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	sqlite3_stmt* native = G_Content.categoryContents, *manual = NULL;
	bool ok = sqlite3_prepare_v3(G_Content.db, CATEGORY_BENCH_SQL, -1, SQLITE_PREPARE_PERSISTENT, &manual, NULL) == SQLITE_OK;
	if (ok) {
		xvalue* actual = Content_ReadPublicCategory(1, 10, NULL, NULL);
		xvalue* expected = CategoryBenchHandwritten(manual, 1);
		ok = actual && expected && ValueCount(actual) == 10 && xrtValueEqual(actual, expected);
		xrtValueRelease(actual);
		xrtValueRelease(expected);
	}
	const int total = 500;
	int64 elapsed[2] = {0};
	int steps[2] = {0};
	int sample = (int)(Core_QueryInteger(req, "sample", 0) % 100);
	if (sample < 0) sample = 0;
	for (int pass = 0; ok && pass < 2; pass++) {
		int mode = (pass + sample) % 2;
		sqlite3_stmt* stmt = mode ? manual : native;
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_RUN, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 1);
		uint64 began = XAdmin_MonotonicUs();
		for (int i = 0; ok && i < total; i++) {
			int64 category = (i + sample) % 10 + 1;
			xvalue* rows = mode ? CategoryBenchHandwritten(stmt, category) : Content_ReadPublicCategory(category, 10, NULL, NULL);
			ok = rows && ValueCount(rows) == 10;
			xrtValueRelease(rows);
		}
		elapsed[mode] = (int64)(XAdmin_MonotonicUs() - began);
		steps[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 0);
		ok = ok && sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_RUN, 0) == total &&
			!sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 0) && !sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 0);
	}
	sqlite3_finalize(manual);
	ok = ok && steps[0] == steps[1];
	xvalue* result = Core_Result(ok ? NULL : "category benchmark paths differ");
	if (result) {
		ValueSetInt(result, "queries", total);
		ValueSetInt(result, "generatedUs", elapsed[0]);
		ValueSetInt(result, "handwrittenUs", elapsed[1]);
		ValueSetInt(result, "vmSteps", steps[0]);
	}
	Core_Reply(resp, ok ? 200 : 500, result);
}
