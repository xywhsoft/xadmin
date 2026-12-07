#include "redirect_internal.h"
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
#include "packs/content.audit-log/native/audit_log.h"
#endif

static bool Redirect_Audit(int64 id, const char* action, const char* source, XS_RequestObject req, xvalue* session)
{
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
	return AuditLog_Record("content_redirect", id, action, source, NULL, req, session);
#else
	(void)id; (void)action; (void)source; (void)req; (void)session;
	return true;
#endif
}

static bool Redirect_Finish(xvalue* reply, bool ok)
{
	int synced = 0;
	ok = ok && RouteRules_Sync(&synced) && ValueSetInt(reply, "syncedRouteRules", synced);
	return RouteRules_Commit(reply, ok, false);
}

void Redirect_Save(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = Pack_Body(req, resp, Redirect.maxBody, "redirect request body is too large");
	if (!input) return;
	RedirectInput rule;
	const char* error = Redirect_Parse(input, &rule);
	int64 id = ValueInt(input, "id");
	xvalue* reply = ValueObject();
	bool started = !error && reply && Pack_Exec(Redirect.db, "BEGIN IMMEDIATE");
	if (started) {
		sqlite3_stmt* stmt = Redirect.stmt[REDIRECT_SOURCE];
		int rc = Pack_BindText(stmt, 1, rule.source) && Pack_BindInt(stmt, 2, id) ? sqlite3_step(stmt) : SQLITE_ERROR;
		Pack_Reset(stmt);
		if (rc == SQLITE_ROW) error = "sourcePath already exists";
		else if (rc != SQLITE_DONE) error = "could not check redirect source";
		const char* warning = error ? NULL : Redirect_Warning(&rule, NULL);
		bool edit = id > 0;
		bool ok = !error && Redirect_Write(edit ? REDIRECT_EDIT : REDIRECT_INSERT, &rule, 0, &id) &&
			ValueSetInt(reply, "id", id) && (!warning || ValueSetText(reply, "warning", warning)) &&
			Redirect_Audit(id, edit ? "update" : "create", rule.source, req, session);
		if (!Redirect_Finish(reply, ok) && !error) error = "redirect rule save failed";
	} else if (!error) error = "redirect rule save failed";
	xrtValueRelease(input);
	Pack_Reply(resp, 200, reply, error == NULL, error ? error : "ok");
}

static bool Redirect_ImportRows(xvalue* reply, const xvalue* items, size_t total, bool confirm, XS_RequestObject req, xvalue* session)
{
	RedirectInput* rules = total ? xrtCalloc(total, sizeof(*rules)) : NULL;
	const char** errors = total ? xrtCalloc(total, sizeof(*errors)) : NULL;
	xvalue* rows = ValueArray(), *batch = ValueObject();
	bool ok = reply && rows && batch && (!total || (rules && errors));
	int valid = 0;
	for (size_t i = 0; ok && i < total; i++) {
		errors[i] = Redirect_Parse(xrtValueArrayGet(items, i), &rules[i]);
		if (!errors[i]) {
			valid++;
			ok = ValueSetText(batch, rules[i].source, rules[i].enabled ? rules[i].target : "");
		}
	}
	for (size_t i = 0; ok && i < total; i++) {
		const RedirectInput* rule = &rules[i];
		const char* error = errors[i];
		const char* warning = error ? NULL : Redirect_Warning(rule, batch);
		int64 id = 0;
		bool save = !error && confirm;
		xvalue* row = ValueObject();
		ok = row && (!save || (Redirect_Write(REDIRECT_UPSERT, rule, 0, &id) &&
			Redirect_Audit(id, "import", rule->source, req, session))) &&
			ValueSetInt(row, "rowIndex", i + 1) && ValueSetText(row, "sourcePath", rule->source) &&
			ValueSetText(row, "targetUrl", rule->target ? rule->target : "") &&
			ValueSetInt(row, "statusCode", rule->code) && ValueSetBool(row, "ok", !error) &&
			ValueSetBool(row, "saved", save) && ValueSetText(row, "message", error ? error : save ? "saved" : "preview ok") &&
			(!warning || ValueSetText(row, "warning", warning)) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	if (ok) ok = ValueSetInt(reply, "total", total) && ValueSetInt(reply, "valid", valid) &&
		ValueSetInt(reply, "failed", total - valid) && ValueSetInt(reply, "saved", confirm ? valid : 0) &&
		ValueSetBool(reply, "confirm", confirm) && ValueSetInt(reply, "syncedRouteRules", 0) &&
		ValueSetBool(reply, "runtimeRefreshed", false) && ValueSetInt(reply, "runtimeRouteCount", 0) &&
		ValueSetRef(reply, "data", rows);
	xrtValueRelease(batch);
	xrtValueRelease(rows);
	xrtFree(errors);
	xrtFree(rules);
	return ok;
}

void Redirect_Import(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = Pack_Body(req, resp, Redirect.maxBody, "redirect request body is too large");
	if (!input) return;
	const xvalue* items = ValueGet(input, "items");
	size_t total = ValueCount(items);
	const char* error = xrtValueType(items) != XVALUE_ARRAY ? "items array is required" :
		total > (size_t)Redirect.maxImport ? "redirect import rows exceeded configured limit" : NULL;
	bool confirm = ValueBool(input, "confirm");
	xvalue* reply = ValueObject();
	if (!error) {
		bool started = confirm && reply && Pack_Exec(Redirect.db, "BEGIN IMMEDIATE");
		bool ok = (!confirm || started) && Redirect_ImportRows(reply, items, total, confirm, req, session);
		if (started) ok = ok && ValueInt(reply, "saved") > 0 ? Redirect_Finish(reply, true) : Pack_Commit(Redirect.db, ok);
		if (!ok) {
			error = confirm ? "redirect import rolled back" : "redirect preview failed";
			/* A failed transaction did not save any of the reported rows. */
			xrtValueRelease(reply);
			reply = NULL;
		}
	}
	xrtValueRelease(input);
	Pack_Reply(resp, 200, reply, error == NULL, error ? error : confirm ? "import finished" : "preview finished");
}

void Redirect_Delete(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = Pack_Body(req, resp, Redirect.maxBody, "redirect request body is too large");
	if (!input) return;
	int64 id = ValueInt(input, "id");
	xrtValueRelease(input);
	const char* error = id <= 0 ? "invalid redirect id" : NULL;
	xvalue* reply = ValueObject();
	if (!error && reply && Pack_Exec(Redirect.db, "BEGIN IMMEDIATE")) {
		sqlite3_stmt* stmt = Redirect.stmt[REDIRECT_DELETE];
		bool ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindInt(stmt, 2, xrtNow()));
		bool found = ok && sqlite3_changes(Redirect.db) == 1;
		ok = found && Redirect_Audit(id, "delete", "", req, session);
		if (!Redirect_Finish(reply, ok)) error = found ? "redirect rule delete failed" : "redirect rule not found";
	} else if (!error) error = "redirect rule delete failed";
	Pack_Reply(resp, 200, reply, error == NULL, error ? error : "deleted");
}

void Redirect_Workbench(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (Pack_Method(req, resp, XHTTP_METHOD_GET))
		xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\n",
			RedirectWorkbench, strlen(RedirectWorkbench));
}
