static bool AccessBenchHandwritten(sqlite3_stmt* stmt, int64 id, xvalue* session)
{
	AccessReader reader;
	Access_InitReader(&reader, NULL, session);
	bool allowed = sqlite3_bind_pointer(stmt, 2, &reader, CONTENT_PUBLIC_READER_TYPE, NULL) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW;
	sqlite3_reset(stmt);
	sqlite3_clear_bindings(stmt);
	return allowed;
}

static void AccessBenchmark(XS_ServerObject server, XS_HostObject host, XS_RequestObject req,
	XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	const int count = 5000;
	const int first = Core_QueryInteger(req, "sample", 0) % 2;
	sqlite3_stmt* native = G_Content.publicReadable, *manual = NULL;
	xvalue* subject = ValueObject(), *paid = ValueArray();
	bool ok = subject && paid && ValueSetInt(subject, "id", 1001) && ValueSetInt(subject, "authLevel", 10) &&
		ValueArrayOwn(paid, xrtValueInt(20001)) && ValueSetRef(subject, "paidContentIds", paid) &&
		Core_Prepare(G_Content.db, &manual, "SELECT 1 FROM content_item WHERE delete_time=0 AND is_draft=0 AND status>=1 AND id=?1"
			ACCESS_PUBLIC_SQL("?2"));
	xrtValueRelease(paid);
	ok = ok && Content_CanReadPublic(20001, NULL, subject) && !Content_CanReadPublic(20001, NULL, NULL) &&
		Content_CanReadPublic(2, NULL, subject) && !Content_CanReadPublic(4, NULL, subject);
	int steps[2] = {0}, allowed[2] = {0}, scans[2] = {0};
	int64 elapsed[2] = {0};
	for (int run = 0; ok && run < 2; run++) {
		int mode = (first + run) % 2;
		sqlite3_stmt* stmt = mode ? manual : native;
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 1);
		int64 start = XAdmin_UnixNowUs();
		for (int i = 0; i < count; i++) {
			int64 id = 1 + (i * 31) % 20000;
			allowed[mode] += mode ? AccessBenchHandwritten(stmt, id, subject) : Content_CanReadPublic(id, NULL, subject);
		}
		elapsed[mode] = XAdmin_UnixNowUs() - start;
		steps[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 1);
		scans[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 1);
	}
	xrtValueRelease(subject);
	sqlite3_finalize(manual);
	ok = ok && allowed[0] > 0 && allowed[0] < count && allowed[0] == allowed[1] && steps[0] == steps[1] && !scans[0] && !scans[1];
	xvalue* result = Core_Result(ok ? NULL : "read policy benchmark outputs or query work differed");
	ValueSetInt(result, "queries", count);
	ValueSetInt(result, "generatedUs", elapsed[0]);
	ValueSetInt(result, "handwrittenUs", elapsed[1]);
	ValueSetInt(result, "vmSteps", steps[0]);
	ValueSetInt(result, "allowed", allowed[0]);
	Core_Reply(resp, 200, result);
}
