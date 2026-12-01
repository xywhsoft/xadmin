/* Included only in the disposable benchmark plugin after detail.inc. */
static const char* BENCH_DETAIL_SQL =
	"SELECT id,title,status,is_draft,create_time,update_time,category_id,publish_time,"
	"\"f_summary\",\"f_stars\" FROM content_item WHERE delete_time=0 AND is_draft=0 AND status>=1 AND id=?";

static xvalue* Bench_ReadByHand(sqlite3_stmt* stmt, int64 id)
{
	xvalue* item = NULL;
	if (sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW) {
		item = ValueObject();
		xvalue* data = ValueObject();
		int64 created = sqlite3_column_int64(stmt, 4), updated = sqlite3_column_int64(stmt, 5);
		bool ok = item && data && ValueSetInt(item, "id", sqlite3_column_int64(stmt, 0)) &&
			Core_ReadText(item, "title", stmt, 1) && Core_ReadInteger(item, "status", stmt, 2) &&
			Core_ReadBoolean(item, "isDraft", stmt, 3) && ValueSetInt(item, "createTime", created) &&
			ValueSetInt(item, "updateTime", updated) && Core_SetDate(item, "createTimeText", created) &&
			Core_SetDate(item, "updateTimeText", updated) && Core_ReadInteger(item, "categoryId", stmt, 6) &&
			Core_ReadInteger(item, "publishTime", stmt, 7) && Core_ReadText(data, "title", stmt, 1) &&
			Core_ReadText(data, "summary", stmt, 8) && Core_ReadInteger(data, "stars", stmt, 9) &&
			ValueSetRef(item, "data", data) && ValueSetRef(item, "summary", ValueGet(data, "summary"));
		xrtValueRelease(data);
		if (!ok) { xrtValueRelease(item); item = NULL; }
	}
	sqlite3_reset(stmt);
	sqlite3_clear_bindings(stmt);
	return item;
}

static void Bench_Detail(XS_ServerObject server, XS_HostObject host, XS_RequestObject req,
	XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	sqlite3_stmt* native = G_Content.publicDetail;
	sqlite3_stmt* manual = NULL;
	if (sqlite3_prepare_v3(G_Content.db, BENCH_DETAIL_SQL, -1, SQLITE_PREPARE_PERSISTENT, &manual, NULL) != SQLITE_OK) {
		Core_Reply(resp, 500, Core_Result("could not prepare baseline"));
		return;
	}
	int status = 0;
	xvalue* actual = Content_ReadDetail(native, 1, true, &status);
	xvalue* expected = Bench_ReadByHand(manual, 1);
	char* actualJson = actual ? xrtJsonStringify(actual, false, NULL) : NULL;
	char* expectedJson = expected ? xrtJsonStringify(expected, false, NULL) : NULL;
	bool ok = status == 200 && actualJson && expectedJson && !strcmp(actualJson, expectedJson);
	xrtValueRelease(actual); xrtValueRelease(expected);
	xrtFree(actualJson); xrtFree(expectedJson);
	int64 elapsed[3] = {0};
	int steps[2] = {0}, runs[2] = {0}, reprepares[2] = {0}, scans[2] = {0};
	const int iterations = 3000;
	/* Rotate the order between requests by using the sample ordinal. */
	int sample = (int)(Core_QueryInteger(req, "sample", 0) % 10000);
	if (sample < 0) sample = 0;
	int offset = sample % 3;
	for (int i = 0; ok && i < 3; i++) {
		int mode = (i + offset) % 3;
		sqlite3_stmt* stmt = mode == 0 ? native : manual;
		if (mode < 2) {
			sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 1);
			sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 1);
			sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_RUN, 1);
			sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 1);
		}
		uint64 start = XAdmin_MonotonicUs();
		for (int run = 0; run < iterations; run++) {
			int64 id = (run + 1613 * sample) % 10000 + 1;
			xvalue* item;
			if (mode == 0) item = Content_ReadDetail(stmt, id, true, &status);
			else if (mode == 1) item = Bench_ReadByHand(stmt, id);
			else {
				sqlite3_stmt* single = NULL;
				int rc = sqlite3_prepare_v2(G_Content.db, BENCH_DETAIL_SQL, -1, &single, NULL);
				item = rc == SQLITE_OK ? Bench_ReadByHand(single, id) : NULL;
				sqlite3_finalize(single);
			}
			if (!item) { ok = false; break; }
			xrtValueRelease(item);
		}
		elapsed[mode] = (int64)(XAdmin_MonotonicUs() - start);
		if (mode < 2) {
			steps[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 0);
			scans[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 0);
			runs[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_RUN, 0);
			reprepares[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 0);
		}
	}
	sqlite3_finalize(manual);
	ok = ok && steps[0] == steps[1] && runs[0] == iterations && runs[1] == iterations &&
		scans[0] == 0 && scans[1] == 0 && reprepares[0] == 0 && reprepares[1] == 0;
	xvalue* result = Core_Result(ok ? NULL : "benchmark paths differ");
	if (result) {
		ValueSetInt(result, "reads", iterations);
		ValueSetInt(result, "nativeUs", elapsed[0]);
		ValueSetInt(result, "handwrittenUs", elapsed[1]);
		ValueSetInt(result, "prepareEachUs", elapsed[2]);
		ValueSetInt(result, "nativeVmSteps", steps[0]);
		ValueSetInt(result, "handwrittenVmSteps", steps[1]);
		ValueSetInt(result, "nativeReprepares", reprepares[0]);
		ValueSetInt(result, "nativeFullscanSteps", scans[0]);
	}
	Core_Reply(resp, ok ? 200 : 500, result);
}
