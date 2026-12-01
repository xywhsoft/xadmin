/* Appended to transfer_fields.c in the disposable generated plugin. */
static xvalue* TransferBench_Hand(sqlite3_stmt* count, sqlite3_stmt* page, TransferPage* request)
{
	bool ok = sqlite3_step(count) == SQLITE_ROW;
	if (ok) request->total = sqlite3_column_int64(count, 0);
	Pack_Reset(count);
	xvalue* rows = ValueArray();
	ok = ok && rows && Pack_BindInt(page, 1, request->limit) && Pack_BindInt(page, 2, request->offset);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(page)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		const char* text = (const char*)sqlite3_column_text(page, 3);
		ok = row && ValueSetInt(row, "id", sqlite3_column_int64(page, 0)) &&
			ValueSetInt(row, "status", sqlite3_column_int64(page, 1)) &&
			ValueSetBool(row, "isDraft", sqlite3_column_int(page, 2) != 0) &&
			text && ValueSetOwn(row, "title", xrtValueString(xrtStrViewN(text, sqlite3_column_bytes(page, 3)))) &&
			ValueSetInt(row, "score", sqlite3_column_int64(page, 4)) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	Pack_Reset(page);
	if (ok && rc == SQLITE_DONE) return rows;
	xrtValueRelease(rows);
	return NULL;
}

static int64 TransferBench_VM(sqlite3_stmt* count, sqlite3_stmt* page, bool* ok)
{
	*ok = *ok && sqlite3_stmt_status(page, SQLITE_STMTSTATUS_SORT, 1) == 0 &&
		sqlite3_stmt_status(page, SQLITE_STMTSTATUS_REPREPARE, 1) == 0 &&
		sqlite3_stmt_status(count, SQLITE_STMTSTATUS_REPREPARE, 1) == 0;
	return (int64)sqlite3_stmt_status(count, SQLITE_STMTSTATUS_VM_STEP, 1) +
		sqlite3_stmt_status(page, SQLITE_STMTSTATUS_VM_STEP, 1);
}

void TransferBench_Export(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	sqlite3_stmt* hand = NULL, *count = NULL;
	xvalue* names = xrtJsonParse(xrtStrView("[\"title\",\"score\"]"));
	TransferSelection selected = {0};
	bool ok = names && Transfer_SelectFields(&selected, names) &&
		sqlite3_prepare_v3(TransferDb, "SELECT COUNT(*) FROM content_item WHERE delete_time=0",
			-1, SQLITE_PREPARE_PERSISTENT, &count, NULL) == SQLITE_OK &&
		sqlite3_prepare_v3(TransferDb, "SELECT id,status,is_draft,title,f_points FROM content_item WHERE delete_time=0 ORDER BY id LIMIT ?1 OFFSET ?2",
			-1, SQLITE_PREPARE_PERSISTENT, &hand, NULL) == SQLITE_OK;
	TransferPage request = {.limit = 20, .offset = 250}, reference = request;
	xvalue* rows = ok ? Transfer_ExportFields(&selected, &request) : NULL;
	xvalue* expected = ok ? TransferBench_Hand(count, hand, &reference) : NULL;
	char* actualJson = rows ? xrtJsonStringify(rows, false, NULL) : NULL;
	char* expectedJson = expected ? xrtJsonStringify(expected, false, NULL) : NULL;
	ok = ok && actualJson && expectedJson && !strcmp(actualJson, expectedJson) &&
		ValueCount(rows) == 20 && request.total == reference.total && request.total > 16000;
	xrtFree(actualJson);
	xrtFree(expectedJson);
	xrtValueRelease(rows);
	xrtValueRelease(expected);
	TransferProjection* projection = ok ? Transfer_Projection(&selected) : NULL;
	ok = projection && sqlite3_column_count(projection->stmt) == 5 &&
		!strstr(sqlite3_sql(projection->stmt), "f_body");
	const int repeats = 150;
	int64 vm[2] = {0}, elapsed[2] = {0};
	if (ok) {
		bool discard = true;
		TransferBench_VM(TransferSql[TRANSFER_CONTENT_COUNT], projection->stmt, &discard);
		TransferBench_VM(count, hand, &discard);
		int first = (int)(Pack_Query(req, "sample", 0) & 1);
		for (int pass = 0; ok && pass < 2; pass++) {
			int path = first ^ pass;
			double start = xrtTimer();
			for (int i = 0; ok && i < repeats; i++) {
				rows = path ? TransferBench_Hand(count, hand, &reference) : Transfer_ExportFields(&selected, &request);
				ok = ValueCount(rows) == 20;
				xrtValueRelease(rows);
			}
			elapsed[path] = (int64)((xrtTimer() - start) * 1000000);
			vm[path] = path ? TransferBench_VM(count, hand, &ok) :
				TransferBench_VM(TransferSql[TRANSFER_CONTENT_COUNT], projection->stmt, &ok);
		}
		ok = ok && vm[0] > 0 && vm[0] == vm[1];
	}
	sqlite3_finalize(hand);
	sqlite3_finalize(count);
	Transfer_FreeSelection(&selected);
	xrtValueRelease(names);
	xvalue* reply = ValueObject();
	bool result = reply && ValueSetInt(reply, "iterations", repeats) && ValueSetInt(reply, "generatedUs", elapsed[0]) &&
		ValueSetInt(reply, "handwrittenUs", elapsed[1]) && ValueSetInt(reply, "vm", vm[0]);
	Pack_Reply(resp, 200, reply, ok && result, ok && result ? NULL : "generated and handwritten export differ");
}

static bool TransferBench_StoreHand(sqlite3_stmt* stmt, const xvalue* row)
{
	int64 now = XAdmin_UnixNowUs();
	return Pack_Exec(TransferDb, "SAVEPOINT content_batch_row") &&
		Pack_Done(stmt, Pack_BindText(stmt, 1, ValueText(row, "title")) && Pack_BindInt(stmt, 2, now) &&
			Pack_BindInt(stmt, 3, ValueInt(row, "score"))) &&
		sqlite3_changes(TransferDb) == 1 && Pack_Exec(TransferDb, "RELEASE content_batch_row");
}

static bool TransferBench_WriteBatch(sqlite3_stmt* hand, const xvalue* row, bool manual, int64* sample)
{
	const int count = 50;
	ContentMutationBatch batch = {0};
	bool begun = manual ? Pack_Exec(TransferDb, "BEGIN IMMEDIATE") : Content_BeginMutationBatch(&batch, count);
	if (!begun) return false;
	bool ok = true;
	int64 first = 0;
	for (int i = 0; ok && i < count; i++) {
		if (manual) ok = TransferBench_StoreHand(hand, row);
		else {
			ContentMutation change = {.kind = CONTENT_SAVE_ITEM, .data = row, .origin = CONTENT_MUTATION_IMPORT};
			ok = Content_ApplyBatchMutation(&batch, &change);
		}
		if (ok && !i) first = sqlite3_last_insert_rowid(TransferDb);
	}
	if (ok && sample) {
		sqlite3_stmt* stmt = NULL;
		ok = sqlite3_prepare_v2(TransferDb,
			"SELECT COUNT(*),SUM(f_points) FROM content_item WHERE id>=?1 AND title='typed import' AND status=1 AND is_draft=0 AND publish_time=create_time",
			-1, &stmt, NULL) == SQLITE_OK && Pack_BindInt(stmt, 1, first) &&
			sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int(stmt, 0) == count;
		if (ok) *sample = sqlite3_column_int64(stmt, 1);
		sqlite3_finalize(stmt);
	}
	if (manual) return Pack_Exec(TransferDb, "ROLLBACK") && ok;
	Content_EndMutationBatch(&batch, false);
	return ok && sqlite3_get_autocommit(TransferDb);
}

void TransferBench_Import(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	sqlite3_stmt* hand = NULL;
	xvalue* row = xrtJsonParse(xrtStrView("{\"title\":\"typed import\",\"score\":29}"));
	bool ok = row && Pack_Exec(TransferDb, "PRAGMA journal_mode=MEMORY; PRAGMA synchronous=OFF;") &&
		sqlite3_prepare_v3(TransferDb,
			"INSERT INTO content_item(title,status,is_draft,create_time,update_time,publish_time,f_points,f_body)"
			" VALUES(?1,1,0,?2,?2,?2,?3,NULL)", -1, SQLITE_PREPARE_PERSISTENT, &hand, NULL) == SQLITE_OK;
	int64 a, b;
	ok = ok && TransferBench_WriteBatch(hand, row, false, &a) && TransferBench_WriteBatch(hand, row, true, &b) &&
		a == 50 * 29 && a == b;
	const int repeats = 80;
	int64 elapsed[2] = {0};
	int first = (int)(Pack_Query(req, "sample", 0) & 1);
	for (int pass = 0; ok && pass < 2; pass++) {
		int path = first ^ pass;
		double start = xrtTimer();
		for (int i = 0; ok && i < repeats; i++) ok = TransferBench_WriteBatch(hand, row, path != 0, NULL);
		elapsed[path] = (int64)((xrtTimer() - start) * 1000000);
	}
	sqlite3_finalize(hand);
	xrtValueRelease(row);
	xvalue* reply = ValueObject();
	bool result = reply && ValueSetInt(reply, "iterations", repeats * 50) && ValueSetInt(reply, "generatedUs", elapsed[0]) &&
		ValueSetInt(reply, "handwrittenUs", elapsed[1]);
	Pack_Reply(resp, 200, reply, ok && result, ok && result ? NULL : "generated and handwritten import differ");
}
