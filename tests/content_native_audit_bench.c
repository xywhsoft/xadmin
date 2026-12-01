/* Compiled only into the disposable benchmark plugin after write.inc. */
static bool AuditBenchHandwritten(ContentMutation* mutation)
{
	mutation->created = true;
	mutation->status = CONTENT_PUBLISH_STATUS;
	mutation->time = XAdmin_UnixNowUs();
	mutation->fields = CONTENT_WRITE_FIELDS;
	mutation->fieldCount = sizeof(CONTENT_WRITE_FIELDS) / sizeof(*CONTENT_WRITE_FIELDS);
	if (!Core_Exec(G_Content.db, "BEGIN IMMEDIATE")) return false;
	bool ok = Content_StoreItem(mutation);
	if (ok) {
		int status;
		mutation->after = Content_ReadStoredItem(G_Content.adminDetail, mutation->id, CONTENT_PROJECT_ADMIN, &status);
		mutation->becamePublic = true;
		ok = mutation->after && !AuditLog_AfterWrite(G_Content.db, mutation);
	}
	if (ok) ok = Core_Exec(G_Content.db, "COMMIT");
	if (!ok) Core_Exec(G_Content.db, "ROLLBACK");
	xrtValueRelease((xvalue*)mutation->after);
	mutation->after = NULL;
	return ok;
}

static int AuditBenchTrace(unsigned event, void* output, void* stmt, void* sql)
{
	(void)stmt; (void)sql;
	if (event == SQLITE_TRACE_STMT) (*(int*)output)++;
	return 0;
}

static bool AuditBenchRun(bool handwritten, const xvalue* data, xvalue* session, size_t count)
{
	for (size_t i = 0; i < count; i++) {
		ContentMutation mutation = {.kind = CONTENT_SAVE_ITEM, .data = data, .session = session};
		bool ok = handwritten ? AuditBenchHandwritten(&mutation) : Content_ApplyMutation(&mutation);
		if (!ok || mutation.id <= 0) return false;
	}
	return true;
}

static void AuditBenchRequest(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* data = ValueObject();
	/* Compare CPU and SQL execution with disk flushes disabled for both paths. */
	bool ok = Core_Exec(G_Content.db, "PRAGMA journal_mode=MEMORY; PRAGMA synchronous=OFF") &&
		data && ValueSetText(data, "title", "Benchmark content") && ValueSetInt(data, "score", 7);
	int statements[2] = {0};
	for (int mode = 0; ok && mode < 2; mode++) {
		ok = sqlite3_trace_v2(G_Content.db, SQLITE_TRACE_STMT, AuditBenchTrace, &statements[mode]) == SQLITE_OK &&
			AuditBenchRun(mode != 0, data, session, 1);
		sqlite3_trace_v2(G_Content.db, 0, NULL, NULL);
	}
	const int iterations = 1000;
	int64 elapsed[2] = {0};
	bool handFirst = Core_QueryInteger(req, "sample", 0) % 2 != 0;
	for (int i = 0; ok && i < 2; i++) {
		int mode = handFirst ? 1 - i : i;
		uint64 start = XAdmin_MonotonicUs();
		ok = AuditBenchRun(mode != 0, data, session, iterations);
		elapsed[mode] = (int64)(XAdmin_MonotonicUs() - start);
	}
	xrtValueRelease(data);
	ok = ok && statements[0] == statements[1] && statements[0] == 5;
	xvalue* reply = Core_Result(ok ? NULL : "benchmark paths differ");
	if (reply) {
		ValueSetInt(reply, "writes", iterations);
		ValueSetInt(reply, "generatedUs", elapsed[0]);
		ValueSetInt(reply, "handwrittenUs", elapsed[1]);
		ValueSetInt(reply, "statements", statements[0]);
	}
	Core_Reply(resp, ok ? 200 : 500, reply);
}
