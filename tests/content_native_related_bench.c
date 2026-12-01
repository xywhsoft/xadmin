/* Appended to the related store only in the disposable benchmark plugin. */
static bool Related_BenchManual(sqlite3_stmt* query, int64 id, int limit, xvalue* rows)
{
	bool ok = sqlite3_bind_int64(query, 1, id) == SQLITE_OK && sqlite3_bind_int(query, 2, limit) == SQLITE_OK &&
		Related_CollectTargets(query, rows);
	sqlite3_reset(query);
	sqlite3_clear_bindings(query);
	return ok;
}

void Related_Benchmark(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	sqlite3_stmt* manual = XP_SQL(Related.db, "SELECT content_item.id,content_item.title,content_item.status,"
		"content_item.is_draft,content_item.create_time,content_item.update_time,content_item.category_id,content_item.publish_time,"
		"content_item.f_score,r.relation_type,r.weight FROM content_related r INDEXED BY idx_related_visible_order "
		"CROSS JOIN content_item ON content_item.id=r.related_content_id "
		"WHERE content_item.delete_time=0 AND content_item.is_draft=0 AND content_item.status>=1 "
		"AND r.source_content_id=?1 AND r.delete_time=0 AND r.status=1 ORDER BY r.weight DESC,r.update_time DESC,r.id DESC LIMIT ?2");
	const int limit = 10, total = 500;
	xvalue* actual = ValueArray(), *expected = ValueArray();
	bool ok = manual && actual && expected && Related_ReadTargets(1, limit, NULL, NULL, false, actual) &&
		Related_BenchManual(manual, 1, limit, expected) && ValueCount(actual) == limit && xrtValueEqual(actual, expected);
	xrtValueRelease(actual);
	xrtValueRelease(expected);
	const int first = (int)(Pack_Query(req, "sample", 0) & 1);
	int steps[2] = {0}, scans = 0, sorts = 0, reprepares = 0;
	int64 elapsed[2] = {0};
	for (int pass = 0; ok && pass < 2; pass++) {
		int mode = (pass + first) & 1;
		sqlite3_stmt* stmt = mode ? manual : Related.publicTarget.query.statement;
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 1);
		uint64 start = XAdmin_MonotonicUs();
		for (int i = 0; ok && i < total; i++) {
			int64 id = i % 100 + 1;
			xvalue* rows = ValueArray();
			ok = rows && (mode ? Related_BenchManual(manual, id, limit, rows) : Related_ReadTargets(id, limit, NULL, NULL, false, rows)) &&
				ValueCount(rows) == limit;
			xrtValueRelease(rows);
		}
		elapsed[mode] = (int64)(XAdmin_MonotonicUs() - start);
		steps[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 0);
		scans += sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 0);
		sorts += sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 0);
		reprepares += sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 0);
	}
	sqlite3_finalize(manual);
	xvalue* result = ValueObject();
	ok = result && ValueSetInt(result, "iterations", total) && ValueSetInt(result, "vmSteps", steps[0]) &&
		ValueSetInt(result, "handwrittenVmSteps", steps[1]) && ValueSetInt(result, "fullscanSteps", scans) &&
		ValueSetInt(result, "sorts", sorts) && ValueSetInt(result, "reprepares", reprepares) &&
		ValueSetInt(result, "generatedUs", elapsed[0]) && ValueSetInt(result, "handwrittenUs", elapsed[1]) &&
		ok && steps[0] == steps[1] && !scans && !sorts && !reprepares;
	Pack_Reply(resp, 200, result, ok, ok ? NULL : "related ranking query paths differ");
}
