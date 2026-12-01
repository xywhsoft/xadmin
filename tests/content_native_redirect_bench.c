/* Appended to the redirect route source in the disposable benchmark plugin. */
static bool RedirectBench_Handwritten(sqlite3_stmt* stmt, const char* path, int64 now, RedirectHit* hit)
{
	bool ok = sqlite3_bind_int64(stmt, 1, now) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 2, path, -1, SQLITE_STATIC) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW;
	if (ok) {
		const unsigned char* target = sqlite3_column_text(stmt, 2);
		int size = sqlite3_column_bytes(stmt, 2);
		hit->found = true;
		hit->invalid = !target || size <= 0 || target[0] == ' ' || strlen((const char*)target) != (size_t)size;
		for (int i = 0; !hit->invalid && i < size; i++)
			hit->invalid = target[i] < 32 || target[i] == 127;
		hit->status = sqlite3_column_int(stmt, 3) == 301 ? 301 : 302;
		if (!hit->invalid) hit->headers = xrtFormat("Location: %s\r\nContent-Type: text/plain; charset=utf-8\r\nCache-Control: no-store\r\n", target);
		ok = sqlite3_step(stmt) == SQLITE_DONE && (hit->invalid || hit->headers != NULL);
	}
	sqlite3_reset(stmt);
	sqlite3_clear_bindings(stmt);
	return ok;
}

void RedirectBench_Run(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	sqlite3_stmt* manual = XP_SQL(Redirect.db,
		"UPDATE content_redirect SET hit_count=hit_count+1,last_hit_time=?1,update_time=?1 "
		"WHERE source_path=?2 AND status=1 AND delete_time=0 "
		"AND (content_id IS NULL OR content_id=0 OR EXISTS(SELECT 1 FROM content_item "
		"WHERE content_item.delete_time=0 AND content_item.is_draft=0 AND content_item.status>=1 "
		"AND content_item.id=content_redirect.content_id)) RETURNING id,source_path,target_url,status_code,hit_count,last_hit_time");
	const int reads = 1000;
	int first = (int)(Pack_Query(req, "sample", 0) & 1);
	int steps[2] = {0}, scans = 0, sorts = 0, reprepares = 0;
	int64 elapsed[2] = {0};
	bool ok = manual != NULL;
	for (int pass = 0; ok && pass < 2; pass++) {
		int mode = (first + pass) & 1;
		sqlite3_stmt* stmt = mode ? manual : Redirect.hit.statement;
		bool transaction = Pack_Exec(Redirect.db, "BEGIN IMMEDIATE");
		RedirectHit warm = {.http = true};
		ok = transaction && (mode ? RedirectBench_Handwritten(stmt, "/old/2", xrtNow(), &warm) :
			Redirect_RunHit("/old/2", xrtNow(), NULL, NULL, &warm)) && warm.found;
		xrtFree(warm.headers);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 1);
		uint64 start = XAdmin_MonotonicUs();
		for (int i = 0; ok && i < reads; i++) {
			char path[32];
			snprintf(path, sizeof(path), "/old/%d", i * 19 + 1);
			int64 now = xrtNow();
			RedirectHit hit = {.http = true};
			ok = mode ? RedirectBench_Handwritten(stmt, path, now, &hit) : Redirect_RunHit(path, now, NULL, NULL, &hit);
			ok = ok && hit.found && hit.status == 301 && hit.headers && !strncmp(hit.headers, "Location: /destination\r\n", 24);
			xrtFree(hit.headers);
		}
		elapsed[mode] = (int64)(XAdmin_MonotonicUs() - start);
		if (transaction) {
			bool rolledBack = Pack_Exec(Redirect.db, "ROLLBACK");
			ok = ok && rolledBack;
		}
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
	Pack_Reply(resp, 200, result, ok, ok ? NULL : "redirect hit query paths differ");
}
