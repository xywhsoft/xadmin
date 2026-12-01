/* Included only by the two isolated benchmark translation units. */
#ifdef METRIC_BENCH_LIKE

static bool Like_BenchManual(sqlite3_stmt** stmt, int64 content)
{
	if (!Pack_Exec(Likes.db, "BEGIN IMMEDIATE")) return false;
	bool ok = sqlite3_bind_int64(stmt[0], 1, content) == SQLITE_OK &&
		sqlite3_bind_text(stmt[0], 2, "benchmark", -1, SQLITE_STATIC) == SQLITE_OK && sqlite3_step(stmt[0]) == SQLITE_ROW;
	int64 id = ok ? sqlite3_column_int64(stmt[0], 0) : 0;
	int64 foundContent = ok ? sqlite3_column_int64(stmt[0], 1) : 0;
	bool liked = ok && sqlite3_column_int(stmt[0], 2) != 1;
	Pack_Reset(stmt[0]);
	int64 now = xrtNow();
	ok = ok && sqlite3_bind_int64(stmt[1], 1, id) == SQLITE_OK && sqlite3_bind_int64(stmt[1], 2, liked) == SQLITE_OK &&
		sqlite3_bind_int64(stmt[1], 3, now) == SQLITE_OK && sqlite3_step(stmt[1]) == SQLITE_DONE && sqlite3_changes(Likes.db) == 1;
	Pack_Reset(stmt[1]);
	sqlite3_stmt* counter = stmt[liked ? 2 : 3];
	ok = ok && sqlite3_bind_int64(counter, 1, foundContent) == SQLITE_OK && sqlite3_bind_int64(counter, 2, now) == SQLITE_OK &&
		sqlite3_step(counter) == SQLITE_DONE && sqlite3_changes(Likes.db) == 1;
	Pack_Reset(counter);
	return Pack_Commit(Likes.db, ok);
}

static bool Like_BenchGenerated(int64 content)
{
	if (!Pack_Exec(Likes.db, "BEGIN IMMEDIATE")) return false;
	LikeRow row = {0};
	bool ok = Like_Find(LIKE_FIND_ACTOR, content, "benchmark", &row) && row.id > 0 &&
		Like_SetRecord(row, row.status != 1, NULL, NULL, NULL);
	return Pack_Commit(Likes.db, ok);
}

void Like_Benchmark(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	const char* const sql[] = {
		"SELECT id,content_id,status FROM like_record WHERE content_id=?1 AND actor_key=?2",
		"UPDATE like_record SET status=?2,update_time=?3 WHERE id=?1",
		"INSERT INTO like_counter(content_id,like_count,update_time) VALUES(?1,1,?2) "
		"ON CONFLICT(content_id) DO UPDATE SET like_count=like_count+1,update_time=excluded.update_time",
		"UPDATE like_counter SET like_count=like_count-1,update_time=?2 WHERE content_id=?1 AND like_count>0"
	};
	sqlite3_stmt* statements[2][4] = {{Likes.stmt[LIKE_FIND_ACTOR], Likes.stmt[LIKE_UPDATE], Likes.stmt[LIKE_INCREMENT], Likes.stmt[LIKE_DECREMENT]}, {0}};
	bool ok = Pack_Exec(Likes.db, "PRAGMA synchronous=OFF; PRAGMA journal_mode=MEMORY");
	for (size_t i = 0; ok && i < 4; i++) ok = (statements[1][i] = XP_SQL(Likes.db, sql[i])) != NULL;
	const int total = 600;
	const int first = (int)(Pack_Query(req, "sample", 0) & 1);
	int steps[2] = {0}, scans = 0, reprepares = 0;
	int64 elapsed[2] = {0};
	for (int pass = 0; ok && pass < 2; pass++) {
		int mode = (pass + first) & 1;
		sqlite3_stmt** stmt = statements[mode];
		for (size_t i = 0; i < 4; i++) {
			sqlite3_stmt_status(stmt[i], SQLITE_STMTSTATUS_VM_STEP, 1);
			sqlite3_stmt_status(stmt[i], SQLITE_STMTSTATUS_FULLSCAN_STEP, 1);
			sqlite3_stmt_status(stmt[i], SQLITE_STMTSTATUS_REPREPARE, 1);
		}
		uint64 start = XAdmin_MonotonicUs();
		for (int i = 0; ok && i < total; i++) {
			int64 content = i % 100 + 1;
			ok = mode ? Like_BenchManual(stmt, content) : Like_BenchGenerated(content);
		}
		elapsed[mode] = (int64)(XAdmin_MonotonicUs() - start);
		for (size_t i = 0; i < 4; i++) {
			steps[mode] += sqlite3_stmt_status(stmt[i], SQLITE_STMTSTATUS_VM_STEP, 0);
			scans += sqlite3_stmt_status(stmt[i], SQLITE_STMTSTATUS_FULLSCAN_STEP, 0);
			reprepares += sqlite3_stmt_status(stmt[i], SQLITE_STMTSTATUS_REPREPARE, 0);
		}
	}
	for (size_t i = 0; i < 4; i++) sqlite3_finalize(statements[1][i]);
	ok = ok && steps[0] == steps[1] && !scans && !reprepares;
	xvalue* result = ValueObject();
	ok = result && ValueSetInt(result, "iterations", total) && ValueSetInt(result, "vmSteps", steps[0]) &&
		ValueSetInt(result, "generatedUs", elapsed[0]) && ValueSetInt(result, "handwrittenUs", elapsed[1]) && ok;
	Pack_Reply(resp, 200, result, ok, ok ? NULL : "like write paths differ");
}

#else

static bool View_BenchManual(sqlite3_stmt* stmt, xvalue* rows)
{
	static const char* const keys[] = {"contentId", "viewCount", "uniqueViewCount", "lastViewTime"};
	bool ok = sqlite3_bind_int64(stmt, 1, 20) == SQLITE_OK && Pack_ReadRows(stmt, rows, keys, 4, 0);
	Pack_Reset(stmt);
	return ok;
}

static bool View_BenchGenerated(xvalue* rows)
{
	return Pack_BindInt(Views.rank.statement, Views.rankLimitIndex, 20) &&
		Content_RunPublicQuery(&Views.rank, NULL, NULL, View_ReadRank, rows);
}

void View_Benchmark(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	sqlite3_stmt* manual = XP_SQL(Views.db, "SELECT v.content_id,v.view_count,v.unique_view_count,v.last_view_time "
		"FROM view_counter v INDEXED BY idx_view_public_rank CROSS JOIN content_item ON content_item.id=v.content_id "
		"WHERE delete_time=0 AND is_draft=0 AND status>=1 ORDER BY v.view_count DESC,v.content_id LIMIT ?1");
	xvalue* expected = ValueArray(), *actual = ValueArray();
	bool ok = manual && expected && actual && View_BenchGenerated(actual) && View_BenchManual(manual, expected) &&
		ValueCount(actual) == 20 && xrtValueEqual(actual, expected);
	xrtValueRelease(actual);
	xrtValueRelease(expected);
	const int total = 500;
	const int first = (int)(Pack_Query(req, "sample", 0) & 1);
	int steps[2] = {0}, orderedSteps[2] = {0}, sorts = 0, reprepares = 0;
	int64 elapsed[2] = {0};
	for (int pass = 0; ok && pass < 2; pass++) {
		int mode = (pass + first) & 1;
		sqlite3_stmt* stmt = mode ? manual : Views.rank.statement;
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 1);
		uint64 start = XAdmin_MonotonicUs();
		for (int i = 0; ok && i < total; i++) {
			xvalue* rows = ValueArray();
			ok = rows && (mode ? View_BenchManual(manual, rows) : View_BenchGenerated(rows)) && ValueCount(rows) == 20;
			xrtValueRelease(rows);
		}
		elapsed[mode] = (int64)(XAdmin_MonotonicUs() - start);
		steps[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 0);
		orderedSteps[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 0);
		sorts += sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 0);
		reprepares += sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 0);
	}
	sqlite3_finalize(manual);
	/* An ordered LIMIT walks the leading index entries, including drafts it skips. */
	ok = ok && steps[0] == steps[1] && orderedSteps[0] == orderedSteps[1] && orderedSteps[0] <= total * 30 && !sorts && !reprepares;
	xvalue* result = ValueObject();
	ok = result && ValueSetInt(result, "iterations", total) && ValueSetInt(result, "vmSteps", steps[0]) &&
		ValueSetInt(result, "sorts", sorts) && ValueSetInt(result, "orderedSteps", orderedSteps[0]) && ValueSetInt(result, "reprepares", reprepares) &&
		ValueSetInt(result, "generatedUs", elapsed[0]) && ValueSetInt(result, "handwrittenUs", elapsed[1]) && ok;
	Pack_Reply(resp, 200, result, ok, ok ? NULL : "ranking query paths differ");
}

#endif
