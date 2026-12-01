/* Appended to the disposable generated form_submit.c so the benchmark can
 * exercise the exact submit path after HTTP parsing. */
enum { FORM_BENCH_LOOKUP, FORM_BENCH_RATE, FORM_BENCH_INSERT, FORM_BENCH_NOTICE, FORM_BENCH_QUERIES };

static sqlite3_stmt* FormBench_Hand[FORM_BENCH_QUERIES];

static bool FormBench_Prepare(void)
{
	const char* const sql[] = {
		"SELECT id,content_id,schema_version FROM content_form WHERE id=?1 AND status=1 AND delete_time=0",
		"SELECT 1 FROM content_form_submission WHERE ip=?1 AND create_time>=?2 AND delete_time=0 LIMIT 1 OFFSET ?3",
		"INSERT INTO content_form_submission(form_id,content_id,data_json,ip,status,create_time) VALUES(?1,?2,?3,?4,1,?5)",
		"INSERT INTO content_form_notification(submission_id,form_id,content_id,event,title,body,create_time) VALUES(?1,?2,?3,?4,?5,?6,?7)"
	};
	for (size_t i = 0; i < FORM_BENCH_QUERIES; i++)
		if (sqlite3_prepare_v3(FormDb, sql[i], -1, SQLITE_PREPARE_PERSISTENT, &FormBench_Hand[i], NULL) != SQLITE_OK) return false;
	return true;
}

static int64 FormBench_HandSubmit(const xvalue* input, const xvalue* data, xvalue* session, int64 now)
{
	int64 id = ValueInt(input, "formId");
	sqlite3_stmt* stmt = FormBench_Hand[FORM_BENCH_LOOKUP];
	bool ok = Pack_BindInt(stmt, 1, id) && sqlite3_step(stmt) == SQLITE_ROW;
	int64 content = ok ? sqlite3_column_int64(stmt, 1) : 0;
	Pack_Reset(stmt);
	if (!ok || (content > 0 && !Content_CanReadPublic(content, NULL, session))) return 0;

	const char* ip = ValueText(session, "ip");
	stmt = FormBench_Hand[FORM_BENCH_RATE];
	ok = Pack_BindText(stmt, 1, ip) && Pack_BindInt(stmt, 2, now - 60 * XRT_TIME_SECOND) &&
		Pack_BindInt(stmt, 3, 19) && sqlite3_step(stmt) == SQLITE_DONE;
	Pack_Reset(stmt);
	if (!ok) return 0;

	xstrview text;
	if (!xrtValueGetString(ValueGet(data, "answer"), &text) || text.Size < 4 || text.Size > 80 ||
		memchr(text.Data, 0, text.Size) || !text.Data[strspn(text.Data, " \t\r\n")]) return 0;
	size_t bytes;
	char* json = xrtJsonStringify(data, false, &bytes);
	stmt = FormBench_Hand[FORM_BENCH_INSERT];
	ok = json && bytes <= 262144 && Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindInt(stmt, 2, content) &&
		Pack_BindText(stmt, 3, json) && Pack_BindText(stmt, 4, ip) && Pack_BindInt(stmt, 5, now)) && sqlite3_changes(FormDb) == 1;
	int64 submission = ok ? sqlite3_last_insert_rowid(FormDb) : 0;
	if (submission) {
		stmt = FormBench_Hand[FORM_BENCH_NOTICE];
		ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, submission) && Pack_BindInt(stmt, 2, id) &&
			Pack_BindInt(stmt, 3, content) && Pack_BindText(stmt, 4, "form.submitted") &&
			Pack_BindText(stmt, 5, "new form submission") && Pack_BindText(stmt, 6, json) && Pack_BindInt(stmt, 7, now)) &&
			sqlite3_changes(FormDb) == 1;
	}
	xrtFree(json);
	if (!ok || !submission) return 0;
	int64 notification = sqlite3_last_insert_rowid(FormDb);
	char payload[256];
	snprintf(payload, sizeof(payload),
		"{\"submissionId\":%lld,\"formId\":%lld,\"contentId\":%lld,\"notificationId\":%lld,\"event\":\"form.submitted\"}",
		(long long)submission, (long long)id, (long long)content, (long long)notification);
	return Content_RecordCompletedTask("content.form.notification.deliver", "content_form_notification", notification, payload,
		"{\"delivery\":\"local-inbox\"}") > 0 ? submission : 0;
}

static char* FormBench_ReadResult(int64 id)
{
	const char* sql = "SELECT json_array(s.form_id,s.content_id,s.data_json,s.ip,s.status,n.event,n.title,n.body,t.task_type,t.payload_json,t.result_json) "
		"FROM content_form_submission s JOIN content_form_notification n ON n.submission_id=s.id "
		"JOIN content_background_task t ON t.target_id=n.id WHERE s.id=?1";
	sqlite3_stmt* stmt = NULL;
	char* result = NULL;
	if (sqlite3_prepare_v2(FormDb, sql, -1, &stmt, NULL) == SQLITE_OK &&
		Pack_BindInt(stmt, 1, id) && sqlite3_step(stmt) == SQLITE_ROW) {
		const char* value = (const char*)sqlite3_column_text(stmt, 0);
		if (value) result = xrtStrDup(value);
	}
	sqlite3_finalize(stmt);
	return result;
}

static int64 FormBench_Run(bool handwritten, xvalue* input, xvalue* session, int64 now, char** sample)
{
	if (!Pack_Exec(FormDb, "BEGIN IMMEDIATE")) return 0;
	xvalue* data = ValueGet(input, "data");
	int64 id = 0;
	if (handwritten) id = FormBench_HandSubmit(input, data, session, now);
	else {
		char* validation = NULL;
		const char* error = Form_Accept(input, data, NULL, session, now, &id, &validation);
		if (error) id = 0;
		xrtFree(validation);
	}
	if (sample && id) *sample = FormBench_ReadResult(id);
	return Pack_Exec(FormDb, "ROLLBACK") ? id : 0;
}

static int64 FormBench_VM(sqlite3_stmt* const* statements, bool* ok)
{
	int64 steps = 0;
	for (size_t i = 0; i < FORM_BENCH_QUERIES; i++) {
		steps += sqlite3_stmt_status(statements[i], SQLITE_STMTSTATUS_VM_STEP, 1);
		*ok = *ok && sqlite3_stmt_status(statements[i], SQLITE_STMTSTATUS_FULLSCAN_STEP, 1) == 0 &&
			sqlite3_stmt_status(statements[i], SQLITE_STMTSTATUS_SORT, 1) == 0 &&
			sqlite3_stmt_status(statements[i], SQLITE_STMTSTATUS_REPREPARE, 1) == 0;
	}
	return steps;
}

void FormBench_Submit(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	sqlite3_stmt* generated[] = {FormSql[FORM_LOOKUP_ID], FormSql[FORM_RATE], FormSql[FORM_SUBMIT], FormSql[FORM_NOTIFY]};
	xvalue* input = xrtJsonParse(xrtStrView("{\"formId\":1,\"data\":{\"answer\":\"prepared submission\"}}"));
	xvalue* visitor = xrtJsonParse(xrtStrView("{\"ip\":\"198.51.100.17\"}"));
	int64 now = xrtNow();
	bool ok = input && visitor && Pack_Exec(FormDb, "PRAGMA journal_mode=MEMORY; PRAGMA synchronous=OFF;") && FormBench_Prepare();
	char* actual = NULL, *expected = NULL;
	int64 actualId = ok ? FormBench_Run(false, input, visitor, now, &actual) : 0;
	int64 expectedId = ok ? FormBench_Run(true, input, visitor, now, &expected) : 0;
	ok = ok && actualId > 0 && actualId == expectedId && actual && expected && !strcmp(actual, expected);
	xrtFree(actual);
	xrtFree(expected);
	int64 vm[2] = {0}, elapsed[2] = {0};
	const int repeats = 1000;
	if (ok) {
		bool ignored = true;
		FormBench_VM(generated, &ignored);
		FormBench_VM(FormBench_Hand, &ignored);
		sqlite3_stmt_status(FormSql[FORM_SCHEMA], SQLITE_STMTSTATUS_VM_STEP, 1);
		int first = (int)(Pack_Query(req, "sample", 0) & 1);
		for (int pass = 0; ok && pass < 2; pass++) {
			int path = first ^ pass;
			double start = xrtTimer();
			for (int i = 0; ok && i < repeats; i++) ok = FormBench_Run(path != 0, input, visitor, now, NULL) == actualId;
			elapsed[path] = (int64)((xrtTimer() - start) * 1000000);
			vm[path] = FormBench_VM(path ? FormBench_Hand : generated, &ok);
		}
		ok = ok && vm[0] == vm[1] && vm[0] > 0 && sqlite3_stmt_status(FormSql[FORM_SCHEMA], SQLITE_STMTSTATUS_VM_STEP, 0) == 0;
	}
	for (size_t i = 0; i < FORM_BENCH_QUERIES; i++) {
		sqlite3_finalize(FormBench_Hand[i]);
		FormBench_Hand[i] = NULL;
	}
	xrtValueRelease(input);
	xrtValueRelease(visitor);
	xvalue* reply = ValueObject();
	bool recorded = reply && ValueSetInt(reply, "iterations", repeats) && ValueSetInt(reply, "generatedUs", elapsed[0]) &&
		ValueSetInt(reply, "handwrittenUs", elapsed[1]) && ValueSetInt(reply, "generatedVmSteps", vm[0]) &&
		ValueSetInt(reply, "handwrittenVmSteps", vm[1]);
	Pack_Reply(resp, 200, reply, ok && recorded, ok && recorded ? NULL : "generated and handwritten form submissions differ");
}
