#include "transfer_internal.h"

typedef enum ImportMode { IMPORT_INSERT, IMPORT_UPDATE, IMPORT_SKIP } ImportMode;

typedef struct ImportRequest {
	const xvalue* items;
	const char* name;
	const char* modeName;
	ImportMode mode;
	int total, success, failures;
	bool commit;
	XS_RequestObject request;
	xvalue* session;
} ImportRequest;

static const char* Import_Read(ImportRequest* import, const xvalue* body)
{
	import->items = ValueGet(body, "items");
	import->name = ValueText(body, "sourceName");
	if (Transfer_Blank(import->name)) import->name = import->commit ? "json-import" : "json-preview";
	import->modeName = ValueText(body, "conflictMode");
	if (Transfer_Blank(import->modeName) || !strcmp(import->modeName, "insert")) {
		import->mode = IMPORT_INSERT;
		import->modeName = "insert";
	} else if (!strcmp(import->modeName, "update")) import->mode = IMPORT_UPDATE;
	else if (!strcmp(import->modeName, "skip")) import->mode = IMPORT_SKIP;
	else return "conflictMode must be insert, update, or skip";
	if (xrtValueType(import->items) != XVALUE_ARRAY || (import->commit && !ValueBool(body, "confirm")))
		return import->commit ? "confirm=true and items array are required" : "items array is required";
	import->total = (int)ValueCount(import->items);
	return NULL;
}

static bool Import_Find(int64 id, bool* exists)
{
	*exists = false;
	if (id <= 0) return true;
	sqlite3_stmt* stmt = TransferSql[TRANSFER_CONTENT_EXISTS];
	int rc = Pack_BindInt(stmt, 1, id) ? sqlite3_step(stmt) : SQLITE_ERROR;
	*exists = rc == SQLITE_ROW;
	Pack_Reset(stmt);
	return rc == SQLITE_ROW || rc == SQLITE_DONE;
}

static bool Import_Row(ImportRequest* import, ContentMutationBatch* batch, const TransferSelection* fields,
	xvalue* report, int index)
{
	const xvalue* input = xrtValueArrayGet(import->items, (size_t)index);
	bool object = xrtValueType(input) == XVALUE_OBJECT;
	xvalue* data = object ? Transfer_ImportFields(fields, input) : NULL;
	if (object && !data) return false;
	xvalue* normalized = NULL;
	int64 matched = ValueInt(input, "id");
	if (matched <= 0) matched = ValueInt(input, "contentId");
	bool exists = false;
	if (object && import->mode != IMPORT_INSERT && !Import_Find(matched, &exists)) {
		xrtValueRelease(data);
		return false;
	}
	bool skipped = exists && import->mode == IMPORT_SKIP;
	ContentMutation change = {.kind = CONTENT_SAVE_ITEM, .id = exists ? matched : 0, .data = data,
		.origin = CONTENT_MUTATION_IMPORT, .request = import->request, .session = import->session,
		.draft = ValueBool(input, "isDraft"), .status = Content_InputStatus(data), .categoryId = ValueInt(input, "categoryId")};
	const char* failure = object ? NULL : "row is not an object";
	if (!failure && !Content_MutationAllowed(&change)) failure = "content write denied by model policy";
	if (!failure && (!import->commit || skipped)) {
		normalized = Content_PreviewMutation(TransferPreviewSql, &change);
		if (!normalized) failure = "invalid content data";
	} else if (!failure && !Content_ApplyBatchMutation(batch, &change)) {
		failure = change.error ? change.error : "could not write content";
	}

	if (failure) import->failures++;
	else import->success++;
	xvalue* row = ValueObject();
	const xvalue* output = import->commit ? (failure && object ? input : NULL) : (normalized ? normalized : data);
	bool ok = row && ValueSetInt(row, "rowIndex", index + 1) && ValueSetBool(row, "ok", !failure) &&
		ValueSetText(row, "message", failure ? failure : skipped ? "skipped existing" : import->commit ? "imported" : "ok") &&
		(!import->commit || ValueSetInt(row, "contentId", failure ? 0 : change.id)) &&
		(!output || ValueSetRef(row, "data", output)) && ValueArrayRef(report, row);
	xrtValueRelease(row);
	xrtValueRelease(normalized);
	xrtValueRelease(data);
	return ok && !batch->failed;
}

static int64 Import_RecordTask(const ImportRequest* import, int64 id, const char* status)
{
	xvalue* payload = ValueObject();
	bool ok = payload && ValueSetText(payload, "sourceName", import->name) && ValueSetInt(payload, "total", import->total) &&
		ValueSetBool(payload, "sync", true);
	char* json = ok ? xrtJsonStringify(payload, false, NULL) : NULL;
	char result[192];
	snprintf(result, sizeof(result), "{\"jobId\":%lld,\"success\":%d,\"fail\":%d,\"status\":\"%s\"}",
		(long long)id, import->success, import->failures, status);
	int64 task = json ? Content_RecordTaskResult("content.import.process", "content_import_job", id, json, result,
		import->failures > 0 ? "some import rows failed" : NULL) : 0;
	xrtFree(json);
	xrtValueRelease(payload);
	return task;
}

static bool Import_Process(ImportRequest* import, const TransferSelection* fields, xvalue* reply)
{
	ContentMutationBatch batch = {0};
	xvalue* report = ValueArray();
	bool ok = report && Content_BeginMutationBatch(&batch, import->commit ? (size_t)import->total : 0);
	for (int i = 0; ok && i < import->total; i++) ok = Import_Row(import, &batch, fields, report, i);
	char* json = ok ? xrtJsonStringify(report, false, NULL) : NULL;
	const char* status = !import->commit ? "preview" : !import->failures ? "imported" : import->success ? "partial_failed" : "failed";
	int64 id = json ? Transfer_SaveImport(import->name, status, import->total, import->success, import->failures, json, import->session) : 0;
	int64 task = id > 0 && import->commit ? Import_RecordTask(import, id, status) : 0;
	ok = id > 0 && (!import->commit || task > 0) &&
		Transfer_Audit("import_job", id, import->commit ? "import.commit" : "import.preview", import->name, json, import->request, import->session) &&
		ValueSetInt(reply, "jobId", id) && ValueSetBool(reply, "jobSaved", true) &&
		ValueSetInt(reply, "totalCount", import->total) && ValueSetInt(reply, "successCount", import->success) &&
		ValueSetInt(reply, "failCount", import->failures) && ValueSetRef(reply, "data", report) &&
		(!import->commit || (ValueSetInt(reply, "backgroundTaskId", task) && ValueSetBool(reply, "queued", true) &&
			ValueSetText(reply, "jobStatus", status)));
	xrtFree(json);
	xrtValueRelease(report);
	return Content_EndMutationBatch(&batch, ok);
}

static void Import_Reply(XS_RequestObject req, XS_ResponseObject resp, xvalue* session, bool commit)
{
	xvalue* body = Transfer_Body(req, resp);
	if (!body) return;
	ImportRequest import = {.commit = commit, .request = req, .session = session};
	const char* failure = Import_Read(&import, body);
	char limitError[96];
	if (!failure && import.total > TransferMaxBatch) {
		snprintf(limitError, sizeof(limitError), "import batch size must be <= %d rows", TransferMaxBatch);
		failure = limitError;
	}
	xvalue* reply = NULL;
	if (!failure) {
		TransferSelection selection = {0};
		reply = ValueObject();
		bool ok = reply && Transfer_SelectFields(&selection, ValueGet(body, "fields")) && Import_Process(&import, &selection, reply);
		Transfer_FreeSelection(&selection);
		if (!ok) { xrtValueRelease(reply); reply = NULL; failure = commit ? "import batch rolled back" : "could not save import preview"; }
	}
	xrtValueRelease(body);
	Pack_Reply(resp, 200, reply, !failure, failure ? failure : commit ? "import finished" : "preview finished");
}

void Transfer_Preview(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	Import_Reply(req, resp, session, false);
}

void Transfer_Import(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	Import_Reply(req, resp, session, true);
}
