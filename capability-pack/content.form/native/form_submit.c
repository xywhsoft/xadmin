#include "form_internal.h"

static const char* Form_RequestIp(XS_RequestObject req, const xvalue* session)
{
	const char* ip = XAdmin_ReqRemote(req);
	const char* keys[] = {"ip", "clientIp", "remoteAddr"};
	for (size_t i = 0; Form_IsBlank(ip) && i < sizeof(keys) / sizeof(*keys); i++) ip = ValueText(session, keys[i]);
	return Form_IsBlank(ip) || strpbrk(ip, "\r\n") ? "" : ip;
}

static const char* Form_AntiSpam(const xvalue* body, int64 now)
{
	if (!Form_IsBlank(ValueText(body, "honeypot")) || !Form_IsBlank(ValueText(body, "_hp")) ||
		!Form_IsBlank(ValueText(body, "website"))) return "spam rejected";
	if (!FormOptions.minSeconds) return NULL;
	int64 started = ValueInt(body, "startedAt");
	if (started <= 0) started = ValueInt(body, "formStartedAt");
	if (started <= 0) return NULL;
	/* Existing callers can send native xrt time. Browser timestamps also work. */
	if (started < XRT_TIME_UNIX_EPOCH) {
		int64 milliseconds = started < INT64_C(10000000000) ? started * XRT_TIME_SECOND : started;
		if (!xrtTimeFromUnixMs(milliseconds, &started)) return "invalid form start time";
	}
	return started > now || now - started < (int64)FormOptions.minSeconds * XRT_TIME_SECOND ?
		"form submitted too quickly" : NULL;
}

static const char* Form_Lookup(int64* id, const char* key, int64* content, int64* version)
{
	bool byId = *id > 0;
	sqlite3_stmt* stmt = FormSql[byId ? FORM_LOOKUP_ID : FORM_LOOKUP_KEY];
	bool bound = byId ? Pack_BindInt(stmt, 1, *id) : Pack_BindText(stmt, 1, key);
	int rc = bound ? sqlite3_step(stmt) : SQLITE_ERROR;
	if (rc == SQLITE_ROW) {
		*id = sqlite3_column_int64(stmt, 0);
		*content = sqlite3_column_int64(stmt, 1);
		*version = sqlite3_column_int64(stmt, 2);
	}
	Pack_Reset(stmt);
	return rc == SQLITE_ROW ? NULL : rc == SQLITE_DONE ? "form not found" : "could not read form";
}

bool Form_RateAllowed(const char* ip, int64 now, bool* allowed)
{
	*allowed = true;
	if (!FormOptions.ipLimit || Form_IsBlank(ip)) return true;
	sqlite3_stmt* stmt = FormSql[FORM_RATE];
	bool bound = Pack_BindText(stmt, 1, ip) && Pack_BindInt(stmt, 2, now - (int64)FormOptions.ipWindow * XRT_TIME_SECOND) &&
		Pack_BindInt(stmt, 3, FormOptions.ipLimit - 1);
	int rc = bound ? sqlite3_step(stmt) : SQLITE_ERROR;
	Pack_Reset(stmt);
	*allowed = rc == SQLITE_DONE;
	return rc == SQLITE_DONE || rc == SQLITE_ROW;
}

int64 Form_InsertSubmission(int64 form, int64 content, const char* data, const char* ip, int64 now)
{
	sqlite3_stmt* stmt = FormSql[FORM_SUBMIT];
	bool ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, form) && Pack_BindInt(stmt, 2, content) &&
		Pack_BindText(stmt, 3, data) && Pack_BindText(stmt, 4, ip) && Pack_BindInt(stmt, 5, now));
	return ok && sqlite3_changes(FormDb) == 1 ? sqlite3_last_insert_rowid(FormDb) : 0;
}

static const char* Form_Accept(const xvalue* body, const xvalue* data, XS_RequestObject req,
	xvalue* session, int64 now, int64* submission, char** validationError)
{
	int64 form = ValueInt(body, "formId"), content = ValueInt(body, "contentId");
	int64 boundContent = 0, version = 0;
	const char* error = Form_Lookup(&form, ValueText(body, "formKey"), &boundContent, &version);
	if (error) return error;
	if (boundContent > 0) {
		if (content > 0 && content != boundContent) return "content item not found";
		content = boundContent;
	}
	if (content > 0 && !Content_CanReadPublic(content, req, session)) return "content item not found";
	const char* ip = Form_RequestIp(req, session);
	bool allowed;
	if (!Form_RateAllowed(ip, now, &allowed)) return "could not check form submission rate";
	if (!allowed) return "form submission rate limit exceeded";
	FormSchema* schema = Form_GetSchema(form, version);
	if (!schema) return "form schema is invalid";
	bool valid;
	*validationError = Form_CheckData(schema, data, &valid);
	if (!valid) return *validationError ? *validationError : "form data is invalid";
	size_t size;
	char* json = xrtJsonStringify(data, false, &size);
	if (!json) return "could not encode form submission";
	if (size > (size_t)Form_MaxBytes(schema)) error = "form submission is too large";
	else {
		*submission = Form_InsertSubmission(form, content, json, ip, now);
		if (!*submission || !Form_Deliver(*submission, form, content, "form.submitted", "new form submission", json, now))
			error = "form submission save failed";
	}
	xrtFree(json);
	return error;
}

void Form_Submit(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* body = Form_ReadBody(req, resp);
	if (!body) return;
	xvalue* data = ValueGet(body, "data");
	const char* error = xrtValueType(data) == XVALUE_OBJECT ? NULL : "invalid request body";
	int64 now = xrtNow(), submission = 0;
	char* validationError = NULL;
	xvalue* reply = NULL;
	if (!error) error = Form_AntiSpam(body, now);
	if (!error) {
		if (!Pack_Exec(FormDb, "BEGIN IMMEDIATE")) error = "form submission save failed";
		else {
			error = Form_Accept(body, data, req, session, now, &submission, &validationError);
			if (!error) {
				reply = ValueObject();
				if (!reply || !ValueSetInt(reply, "submissionId", submission) || !ValueSetBool(reply, "notificationSaved", true))
					error = "form submission save failed";
			}
			if (!Pack_Commit(FormDb, !error) && !error) error = "form submission save failed";
		}
	}
	if (error) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, !error, error ? error : "submitted");
	xrtFree(validationError);
	xrtValueRelease(body);
}
