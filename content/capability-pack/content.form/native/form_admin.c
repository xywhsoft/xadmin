#include "form_internal.h"

static const char* const DefinitionColumns[] = {"id", "contentId", "formKey", "title", "schemaJson", "status"};
static const char* const SubmissionColumns[] = {
	"id", "formId", "formKey", "formTitle", "contentId", "dataJson", "ip", "status", "processNote", "processedBy", "processTime"
};

static xvalue* Form_Rows(sqlite3_stmt* stmt, bool submissions)
{
	if (!stmt) return NULL;
	xvalue* rows = ValueArray();
	int rc = SQLITE_ERROR;
	bool ok = rows != NULL;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = row && (submissions ?
			Pack_ReadColumns(row, stmt, SubmissionColumns, 11, 0x36c) &&
			Pack_SetTime(row, "processTimeText", sqlite3_column_int64(stmt, 10)) &&
			Pack_SetTime(row, "createTimeText", sqlite3_column_int64(stmt, 11)) :
			Pack_ReadColumns(row, stmt, DefinitionColumns, 6, 0x1c) &&
			Pack_SetTime(row, "updateTimeText", sqlite3_column_int64(stmt, 6))) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	Pack_Reset(stmt);
	if (ok && rc == SQLITE_DONE) return rows;
	xrtValueRelease(rows);
	return NULL;
}

void Form_List(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int limit = Pack_Limit(Pack_Query(req, "limit", 0), FormOptions.listLimit, FormOptions.listLimit);
	sqlite3_stmt* stmt = FormSql[FORM_DEFINITION_ROWS];
	xvalue* rows = Pack_BindInt(stmt, 1, limit) ? Form_Rows(stmt, false) : NULL;
	Pack_Reset(stmt);
	xvalue* reply = ValueObject();
	bool ok = rows && reply && ValueSetInt(reply, "limit", limit) && ValueSetInt(reply, "maxListRows", FormOptions.listLimit) &&
		ValueSetRef(reply, "data", rows);
	xrtValueRelease(rows);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : "could not read form definitions");
}

static bool Form_ContentExists(int64 id)
{
	if (id <= 0) return true;
	sqlite3_stmt* stmt = FormSql[FORM_BIND_CONTENT];
	bool exists = Pack_BindInt(stmt, 1, id) && sqlite3_step(stmt) == SQLITE_ROW;
	Pack_Reset(stmt);
	return exists;
}

static const char* Form_WriteDefinition(const xvalue* input, const char* key, const char* title, const char* schema,
	XS_RequestObject req, xvalue* session)
{
	int64 id = ValueInt(input, "id"), content = ValueInt(input, "contentId");
	bool create = id <= 0;
	if (!Form_ContentExists(content)) return "form content not found";
	sqlite3_stmt* stmt = FormSql[create ? FORM_INSERT : FORM_UPDATE];
	bool saved = Pack_Done(stmt, Pack_BindInt(stmt, 1, content) && Pack_BindText(stmt, 2, key) &&
		Pack_BindText(stmt, 3, title) && Pack_BindText(stmt, 4, schema) &&
		Pack_BindInt(stmt, 5, ValueInt(input, "status") != 0) && Pack_BindInt(stmt, 6, xrtNow()) &&
		(create || Pack_BindInt(stmt, 7, id))) && sqlite3_changes(FormDb) == 1;
	if (!saved) return create ? "form save failed" : "form not found";
	if (create) id = sqlite3_last_insert_rowid(FormDb);
	return Form_Audit("form", id, create ? "form.create" : "form.update", title, schema, req, session) ?
		NULL : "form save failed";
}

void Form_Save(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = Form_ReadBody(req, resp);
	if (!input) return;
	const char* key = XP_Text(input, "formKey", FormOptions.requestBytes), *title = XP_Text(input, "title", FormOptions.requestBytes);
	const char* schema = XP_Text(input, "schemaJson", FormOptions.requestBytes);
	const char* failure = NULL;
	char* validation = NULL;
	if (Form_IsBlank(key) || Form_IsBlank(title)) failure = "formKey and title are required";
	else if (!schema && ValueHas(input, "schemaJson")) failure = "form schema json is invalid";
	else {
		if (Form_IsBlank(schema)) schema = "{}";
		FormSchema* compiled = Form_CompileSchema(schema, strlen(schema), true, &validation);
		if (!compiled) failure = validation ? validation : "form schema is invalid";
		else {
			Form_FreeSchema(compiled);
			if (!Pack_Exec(FormDb, "BEGIN IMMEDIATE")) failure = "form save failed";
			else {
				failure = Form_WriteDefinition(input, key, title, schema, req, session);
				if (!Pack_Commit(FormDb, !failure) && !failure) failure = "form save failed";
			}
		}
	}
	Pack_Reply(resp, 200, NULL, !failure, failure ? failure : "saved");
	xrtFree(validation);
	xrtValueRelease(input);
}

void Form_Delete(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = Form_ReadBody(req, resp);
	if (!input) return;
	int64 id = ValueInt(input, "id");
	xrtValueRelease(input);
	const char* failure = id > 0 ? NULL : "id is required";
	if (!failure && Pack_Exec(FormDb, "BEGIN IMMEDIATE")) {
		sqlite3_stmt* stmt = FormSql[FORM_DELETE];
		bool removed = Pack_Done(stmt, Pack_BindInt(stmt, 1, xrtNow()) && Pack_BindInt(stmt, 2, id)) &&
			sqlite3_changes(FormDb) == 1;
		if (!removed) failure = "form not found";
		bool audited = removed && Form_Audit("form", id, "form.delete", "delete form", NULL, req, session);
		if (!Pack_Commit(FormDb, audited) && !failure) failure = "form delete failed";
	} else if (!failure) failure = "form delete failed";
	Pack_Reply(resp, 200, NULL, !failure, failure ? failure : "deleted");
}

void Form_SubmissionList(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int limit = Pack_Limit(Pack_Query(req, "limit", 0), FormOptions.listLimit, FormOptions.listLimit);
	int64 status = Pack_Query(req, "status", INT64_MIN);
	if (status < 0 || status > 9) status = INT64_MIN;
	FormFilter filter = {.formId = Pack_Query(req, "formId", 0), .contentId = Pack_Query(req, "contentId", 0), .status = status};
	xvalue* rows = Form_Rows(Form_ListQuery(false, &filter, limit), true);
	xvalue* reply = ValueObject();
	bool ok = rows && reply && ValueSetInt(reply, "limit", limit) && ValueSetInt(reply, "maxListRows", FormOptions.listLimit) &&
		ValueSetInt(reply, "formId", filter.formId) && ValueSetInt(reply, "contentId", filter.contentId) &&
		ValueSetInt(reply, "statusFilter", status == INT64_MIN ? 999 : status) && ValueSetRef(reply, "data", rows);
	xrtValueRelease(rows);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : "could not read form submissions");
}

void Form_SubmissionExport(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int limit = FormOptions.exportLimit;
	xvalue* rows = Form_Rows(Form_ListQuery(false, NULL, limit), true);
	char* json = rows ? xrtJsonStringify(rows, false, NULL) : NULL;
	xvalue* reply = ValueObject();
	bool ok = json && reply && ValueSetInt(reply, "limit", limit) && ValueSetInt(reply, "count", ValueCount(rows)) &&
		ValueSetText(reply, "exportType", "json") && ValueSetText(reply, "json", json) && ValueSetRef(reply, "data", rows);
	xrtFree(json);
	xrtValueRelease(rows);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : "could not export form submissions");
}

static bool Form_Process(int64 id, int64 status, const char* note, int64 now, XS_RequestObject req, xvalue* session)
{
	const char* actor = ValueText(session, "userName");
	if (Form_IsBlank(actor)) actor = ValueText(session, "username");
	if (Form_IsBlank(actor)) actor = ValueText(session, "account");
	sqlite3_stmt* stmt = FormSql[FORM_PROCESS];
	bool ok = Pack_BindInt(stmt, 1, status) && Pack_BindText(stmt, 2, note) && Pack_BindText(stmt, 3, actor) &&
		Pack_BindInt(stmt, 4, now) && Pack_BindInt(stmt, 5, id) && sqlite3_step(stmt) == SQLITE_ROW;
	int64 form = 0, content = 0;
	if (ok) {
		form = sqlite3_column_int64(stmt, 0);
		content = sqlite3_column_int64(stmt, 1);
		ok = sqlite3_step(stmt) == SQLITE_DONE;
	}
	Pack_Reset(stmt);
	return ok && Form_Deliver(id, form, content, "form.submission.processed", "form submission processed", note, now) &&
		Form_Audit("form_submission", id, "form.submission.status", "update form submission status", NULL, req, session);
}

void Form_SubmissionStatus(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = Form_ReadBody(req, resp);
	if (!input) return;
	int64 id = ValueInt(input, "id"), status = ValueInt(input, "status");
	const char* failure = id <= 0 ? "id is required" : status < 0 || status > 2 ? "form submission status must be 0, 1 or 2" : NULL;
	xvalue* reply = NULL;
	if (!failure) {
		reply = ValueObject();
		bool ok = reply && ValueSetBool(reply, "notificationSaved", true) && Pack_Exec(FormDb, "BEGIN IMMEDIATE");
		if (ok) ok = Pack_Commit(FormDb, Form_Process(id, status, ValueText(input, "processNote"), xrtNow(), req, session));
		if (!ok) { xrtValueRelease(reply); reply = NULL; failure = "form submission update failed or submission not found"; }
	}
	xrtValueRelease(input);
	Pack_Reply(resp, 200, reply, !failure, failure ? failure : "updated");
}

void Form_SubmissionStats(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	const char* const totals[] = {"totalCount", "formCount", "processedCount", "unprocessedCount", "lastCreateTime"};
	const char* const states[] = {"status", "count", "lastCreateTime"};
	const char* const forms[] = {"formId", "formKey", "formTitle", "count", "processedCount", "lastCreateTime"};
	xvalue* data = ValueObject(), *statusRows = ValueArray(), *formRows = ValueArray(), *reply = ValueObject();
	bool ok = data && statusRows && formRows && reply && Pack_Exec(FormDb, "BEGIN");
	if (ok) {
		sqlite3_stmt* stmt = FormSql[FORM_SUBMISSION_TOTALS];
		ok = sqlite3_step(stmt) == SQLITE_ROW && Pack_ReadColumns(data, stmt, totals, 5, 0) &&
			Pack_SetTime(data, "lastCreateTimeText", sqlite3_column_int64(stmt, 4));
		Pack_Reset(stmt);
		stmt = FormSql[FORM_SUBMISSION_STATUS_STATS];
		ok = ok && Form_ReadTimeStats(stmt, statusRows, states, 3, 0);
		Pack_Reset(stmt);
		stmt = FormSql[FORM_SUBMISSION_FORM_STATS];
		ok = ok && Pack_BindInt(stmt, 1, FormOptions.listLimit) && Form_ReadTimeStats(stmt, formRows, forms, 6, 6);
		Pack_Reset(stmt);
		ok = Pack_Commit(FormDb, ok);
	}
	ok = ok && ValueSetInt(data, "formStatLimit", FormOptions.listLimit) && ValueSetRef(data, "statusStats", statusRows) &&
		ValueSetRef(data, "formStats", formRows) && ValueSetRef(reply, "data", data);
	xrtValueRelease(data);
	xrtValueRelease(statusRows);
	xrtValueRelease(formRows);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : "could not read form submission statistics");
}

void Form_Page(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (Pack_Method(req, resp, XHTTP_METHOD_GET))
		xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\n",
			FormWorkbench, strlen(FormWorkbench));
}
