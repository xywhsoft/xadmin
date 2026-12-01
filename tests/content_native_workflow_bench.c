/* Appended to workflow_actions.c inside the benchmark fixture. */
enum WorkflowBenchStatement {BENCH_ITEM, BENCH_UPDATE, BENCH_LOG, BENCH_NOTICE, BENCH_STATEMENT_COUNT};

static bool WorkflowBench_Hand(sqlite3_stmt** sql, int64 id, int64 now)
{
	sqlite3_stmt* item = sql[BENCH_ITEM];
	bool ok = Pack_BindInt(item, 1, id) && sqlite3_step(item) == SQLITE_ROW;
	int status = ok ? sqlite3_column_int(item, 0) : -1;
	int draft = ok ? sqlite3_column_int(item, 1) : 0;
	Pack_Reset(item);
	if (!ok || status != 1) return false;
	int64 update = XAdmin_UnixNowUs();
	sqlite3_stmt* stmt = sql[BENCH_UPDATE];
	if (!Pack_Exec(Workflow.db, "SAVEPOINT row_write")) return false;
	ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, 2) && Pack_BindInt(stmt, 2, 0) &&
		Pack_BindInt(stmt, 3, update) && Pack_BindInt(stmt, 4, id)) &&
		sqlite3_changes(Workflow.db) == 1 && Pack_Exec(Workflow.db, "RELEASE row_write");
	if (!ok) return false;
	stmt = sql[BENCH_LOG];
	ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindText(stmt, 2, "approve") &&
		Pack_BindInt(stmt, 3, status) && Pack_BindInt(stmt, 4, 2) && Pack_BindInt(stmt, 5, draft) &&
		Pack_BindInt(stmt, 6, 0) && Pack_BindText(stmt, 7, "bench") && Pack_BindInt(stmt, 8, 7) &&
		Pack_BindInt(stmt, 9, 11) && Pack_BindInt(stmt, 10, now)) && sqlite3_changes(Workflow.db) == 1;
	if (!ok) return false;
	stmt = sql[BENCH_NOTICE];
	str message = xrtFormat("workflow approve for content #%lld: bench", (long long)id);
	ok = message && Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindText(stmt, 2, "approve") &&
		Pack_BindText(stmt, 3, message) && Pack_BindInt(stmt, 4, 11) && Pack_BindInt(stmt, 5, now)) &&
		sqlite3_changes(Workflow.db) == 1;
	xrtFree(message);
	return ok;
}

static bool WorkflowBench_Verify(int iterations)
{
	const char* checks[] = {
		"SELECT count(*) FROM content_item WHERE id<=?1 AND status=2 AND is_draft=0 AND publish_time=update_time "
			"AND update_time>0 AND title='Benchmark' AND f_body='Unchanged text' AND payload_json='{}'",
		"SELECT count(*) FROM content_workflow_log WHERE content_id<=?1 AND action='approve' AND from_status=1 AND to_status=2 "
			"AND from_draft=0 AND to_draft=0 AND reason='bench' AND operator_id=7 AND assignee_id=11",
		"SELECT count(*) FROM content_workflow_notification WHERE content_id<=?1 AND action='approve' AND assignee_id=11 "
			"AND read_status=0 AND message=printf('workflow approve for content #%d: bench',content_id)"
	};
	for (size_t i = 0; i < sizeof(checks) / sizeof(*checks); i++) {
		sqlite3_stmt* stmt = NULL;
		bool ok = sqlite3_prepare_v2(Workflow.db, checks[i], -1, &stmt, NULL) == SQLITE_OK &&
			Pack_BindInt(stmt, 1, iterations) && sqlite3_step(stmt) == SQLITE_ROW &&
			sqlite3_column_int(stmt, 0) == iterations;
		sqlite3_finalize(stmt);
		if (!ok) return false;
	}
	return true;
}

static int64 WorkflowBench_Measure(sqlite3_stmt** sql, bool* ok)
{
	int64 steps = 0;
	for (size_t i = 0; i < BENCH_STATEMENT_COUNT; i++) {
		steps += sqlite3_stmt_status(sql[i], SQLITE_STMTSTATUS_VM_STEP, 1);
		int sorts = sqlite3_stmt_status(sql[i], SQLITE_STMTSTATUS_SORT, 1);
		int scans = sqlite3_stmt_status(sql[i], SQLITE_STMTSTATUS_FULLSCAN_STEP, 1);
		int recompiles = sqlite3_stmt_status(sql[i], SQLITE_STMTSTATUS_REPREPARE, 1);
		*ok = *ok && !sorts && !scans && !recompiles;
		if (sorts || scans || recompiles)
			printf("[workflow benchmark] statement %zu: %d sorts, %d scan steps, %d recompiles\n", i, sorts, scans, recompiles);
	}
	return steps;
}

static bool WorkflowBench_Apply(sqlite3_stmt** hand, ContentMutationBatch* batch, int path, int64 id, int64 now)
{
	if (path) return WorkflowBench_Hand(hand, id, now);
	WorkflowChange change = {.id = id, .action = WORKFLOW_APPROVE, .now = now, .reason = "bench",
		.operatorId = 7, .assigneeId = 11};
	return Workflow_Apply(batch, &change) == NULL && change.toStatus == 2 && change.approvalCount == 1;
}

static bool WorkflowBench_Begin(ContentMutationBatch* batch, int path, int count)
{
	return path ? Pack_Exec(Workflow.db, "BEGIN IMMEDIATE") : Content_BeginMutationBatch(batch, count);
}

static bool WorkflowBench_Reset(ContentMutationBatch* batch, int path)
{
	if (path) return Pack_Exec(Workflow.db, "ROLLBACK");
	Content_EndMutationBatch(batch, false);
	return sqlite3_get_autocommit(Workflow.db);
}

void WorkflowBench_Approve(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	const char* reference[] = {
		"SELECT status,is_draft,category_id FROM content_item WHERE id=?1 AND delete_time=0",
		"UPDATE content_item SET status=?1,is_draft=?2,update_time=?3,publish_time="
			"CASE WHEN publish_time=0 AND ?2=0 AND ?1>=2 THEN ?3 ELSE publish_time END WHERE id=?4 AND delete_time=0",
		"INSERT INTO content_workflow_log(content_id,action,from_status,to_status,from_draft,to_draft,"
			"reason,operator_id,assignee_id,create_time) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10)",
		"INSERT INTO content_workflow_notification(content_id,action,message,assignee_id,create_time) VALUES(?1,?2,?3,?4,?5)"
	};
	sqlite3_stmt* hand[BENCH_STATEMENT_COUNT] = {0};
	sqlite3_stmt* generated[] = {Workflow.sql[WORKFLOW_ITEM], Workflow.state.statement, Workflow.sql[WORKFLOW_LOG_ADD],
		Workflow.sql[WORKFLOW_NOTIFY_ADD]};
	bool ok = Workflow.options.approvals == 1 && Workflow.scheduledState.statement &&
		Pack_Exec(Workflow.db, "PRAGMA journal_mode=MEMORY; PRAGMA synchronous=OFF");
	for (size_t i = 0; ok && i < BENCH_STATEMENT_COUNT; i++)
		ok = sqlite3_prepare_v3(Workflow.db, reference[i], -1, SQLITE_PREPARE_PERSISTENT, &hand[i], NULL) == SQLITE_OK;
	const int iterations = 2000;
	int64 now = xrtNow(), elapsed[2] = {0}, vm[2] = {0};
	int order = (int)(Pack_Query(req, "sample", 0) & 1);
	const char* failure = ok ? NULL : "could not prepare workflow benchmark";
	for (int pass = 0; ok && pass < 2; pass++) {
		int path = order ^ pass;
		sqlite3_stmt** sql = path ? hand : generated;
		ContentMutationBatch batch;
		/* Warm the statements after configuring SQLite, outside the timed loop. */
		if (!WorkflowBench_Begin(&batch, path, 1)) { failure = "could not begin warmup"; ok = false; break; }
		ok = WorkflowBench_Apply(hand, &batch, path, 1, now);
		ok = WorkflowBench_Reset(&batch, path) && ok;
		if (!ok) { failure = "workflow warmup failed"; break; }
		bool unused = true;
		WorkflowBench_Measure(sql, &unused);
		ok = WorkflowBench_Begin(&batch, path, iterations);
		if (!ok) { failure = "could not begin measurement"; break; }
		double start = xrtTimer();
		for (int id = 1; ok && id <= iterations; id++) ok = WorkflowBench_Apply(hand, &batch, path, id, now);
		if (!ok) failure = "workflow batch approval failed";
		elapsed[path] = (int64)((xrtTimer() - start) * 1000000);
		vm[path] = WorkflowBench_Measure(sql, &ok);
		if (!ok && !failure) failure = "statement sorted, scanned or recompiled";
		ok = ok && WorkflowBench_Verify(iterations);
		if (!ok && !failure) failure = "workflow reference rows differ";
		ok = WorkflowBench_Reset(&batch, path) && ok;
		if (!ok && !failure) failure = "could not reset workflow fixture";
	}
	for (size_t i = 0; i < BENCH_STATEMENT_COUNT; i++) sqlite3_finalize(hand[i]);
	xvalue* reply = ValueObject();
	bool report = reply &&
		ValueSetInt(reply, "iterations", iterations) && ValueSetInt(reply, "generatedUs", elapsed[0]) &&
		ValueSetInt(reply, "handwrittenUs", elapsed[1]) && ValueSetInt(reply, "vm", vm[0]) && ValueSetInt(reply, "handVm", vm[1]);
	ok = ok && report && vm[0] == vm[1] && vm[0] > 0;
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : failure ? failure : "generated and handwritten workflow differ");
}
