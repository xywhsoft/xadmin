/* Appended to revision_store.c in the isolated benchmark site. */
static bool RevisionBench_Hand(sqlite3_stmt* insert, sqlite3_stmt* prune, const ContentMutation* change, int keep)
{
	const xvalue* row = change->after;
	size_t size;
	char* json = xrtJsonStringify(ValueGet(row, "data"), false, &size);
	bool ok = json && size <= INT32_MAX && Pack_Done(insert, Pack_BindInt(insert, 1, change->id) &&
		Pack_BindText(insert, 2, ValueText(row, "title")) && Pack_BindInt(insert, 3, ValueInt(row, "status")) &&
		Pack_BindInt(insert, 4, ValueInt(row, "categoryId")) && Pack_BindInt(insert, 5, ValueBool(row, "isDraft")) &&
		sqlite3_bind_text(insert, 6, json, (int)size, SQLITE_STATIC) == SQLITE_OK &&
		Pack_BindText(insert, 7, "save") && Pack_BindInt(insert, 8, ValueInt(change->session, "id")) &&
		Pack_BindInt(insert, 9, xrtNow())) && sqlite3_changes(Revision.db) == 1;
	xrtFree(json);
	return ok && Pack_Done(prune, Pack_BindInt(prune, 1, change->id) && Pack_BindInt(prune, 2, keep - 1));
}

static xvalue* RevisionBench_Verify(int64 id, int expectedVersion)
{
	sqlite3_stmt* query = NULL;
	xvalue* value = NULL;
	if (sqlite3_prepare_v2(Revision.db,
		"SELECT id,revision_no,payload_json,action,operator_id,(SELECT COUNT(*) FROM content_revision WHERE content_id=?1) "
		"FROM content_revision WHERE content_id=?1 ORDER BY revision_no DESC LIMIT 1",
		-1, &query, NULL) == SQLITE_OK && Pack_BindInt(query, 1, id) && sqlite3_step(query) == SQLITE_ROW &&
		sqlite3_column_int(query, 1) == expectedVersion && sqlite3_column_int(query, 5) == 8) {
		value = ValueObject();
		const char* const fields[] = {"id", "version", "payload", "action", "operator"};
		if (!value || !Pack_ReadColumns(value, query, fields, 5, 12)) { xrtValueRelease(value); value = NULL; }
	}
	sqlite3_finalize(query);
	return value;
}

static int64 RevisionBench_Steps(sqlite3_stmt* stmt, bool* ok)
{
	*ok = *ok && sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 1) == 0 &&
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 1) == 0 &&
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 1) == 0;
	return sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 1);
}

void RevisionBench_Record(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	sqlite3_stmt* handInsert = NULL, *handPrune = NULL;
	const char* insertSql = "INSERT INTO content_revision(content_id,revision_no,title,status,category_id,is_draft,payload_json,action,operator_id,create_time) "
		"VALUES(?1,COALESCE((SELECT revision_no FROM content_revision WHERE content_id=?1 ORDER BY revision_no DESC LIMIT 1),0)+1,"
		"?2,?3,?4,?5,?6,?7,?8,?9)";
	const char* pruneSql = "DELETE FROM content_revision WHERE content_id=?1 AND revision_no<"
		"(SELECT revision_no FROM content_revision WHERE content_id=?1 ORDER BY revision_no DESC LIMIT 1 OFFSET ?2)";
	xvalue* row = xrtJsonParse(xrtStrView("{\"title\":\"Bench\",\"categoryId\":0,\"status\":1,\"isDraft\":false,"
		"\"data\":{\"title\":\"Bench\",\"score\":42}}"));
	ContentMutation change = {.kind = CONTENT_SAVE_ITEM, .id = 1250, .after = row, .session = session};
	bool ok = row && Revision.keep == 8 && Pack_Exec(Revision.db, "PRAGMA journal_mode=MEMORY; PRAGMA synchronous=OFF;") &&
		sqlite3_prepare_v3(Revision.db, insertSql, -1, SQLITE_PREPARE_PERSISTENT, &handInsert, NULL) == SQLITE_OK &&
		sqlite3_prepare_v3(Revision.db, pruneSql, -1, SQLITE_PREPARE_PERSISTENT, &handPrune, NULL) == SQLITE_OK;
	const int iterations = 1000;
	int64 elapsed[2] = {0}, steps[2] = {0};
	xvalue* outputs[2] = {NULL,NULL};
	int order = (int)(Pack_Query(req, "sample", 0) & 1);
	for (int pass = 0; ok && pass < 2; pass++) {
		int path = pass ^ order;
		sqlite3_stmt* insert = path ? handInsert : Revision.sql[REVISION_INSERT];
		sqlite3_stmt* prune = path ? handPrune : Revision.sql[REVISION_PRUNE];
		bool unused = true;
		RevisionBench_Steps(insert, &unused);
		unused = true;
		RevisionBench_Steps(prune, &unused);
		if (!Pack_Exec(Revision.db, "BEGIN IMMEDIATE")) { ok = false; break; }
		double start = xrtTimer();
		for (int i = 0; ok && i < iterations; i++)
			ok = path ? RevisionBench_Hand(handInsert, handPrune, &change, 8) : Revision_AfterWrite(Revision.db, &change) == NULL;
		elapsed[path] = (int64)((xrtTimer() - start) * 1000000);
		steps[path] = RevisionBench_Steps(insert, &ok);
		steps[path] += RevisionBench_Steps(prune, &ok);
		outputs[path] = ok ? RevisionBench_Verify(change.id, 8 + iterations) : NULL;
		ok = Pack_Exec(Revision.db, "ROLLBACK") && outputs[path] && ok;
	}
	ok = ok && xrtValueEqual(outputs[0], outputs[1]) && steps[0] == steps[1] && steps[0] > 0;
	xrtValueRelease(outputs[0]);
	xrtValueRelease(outputs[1]);
	xrtValueRelease(row);
	sqlite3_finalize(handInsert);
	sqlite3_finalize(handPrune);
	xvalue* reply = ValueObject();
	bool report = reply && ValueSetInt(reply, "iterations", iterations) && ValueSetInt(reply, "generatedUs", elapsed[0]) &&
		ValueSetInt(reply, "handwrittenUs", elapsed[1]) && ValueSetInt(reply, "vm", steps[0]) &&
		ValueSetInt(reply, "handVm", steps[1]);
	Pack_Reply(resp, 200, reply, ok && report, ok && report ? NULL : "generated and handwritten revision recording differ");
}
