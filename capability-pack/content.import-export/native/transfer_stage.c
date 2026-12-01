#include "transfer_internal.h"

static char* LegacyStageDirectory;

static bool Transfer_StageFilename(const char* name)
{
	if (!name || strncmp(name, "staged-", 7)) return false;
	const char* number = name + 7;
	size_t digits = strspn(number, "0123456789");
	return digits > 0 && digits <= 23 && !strcmp(number + digits, ".json");
}

bool Transfer_MigrateStages(XAdminPluginHandle handle)
{
	const char* root = Content_PluginDataPath();
	LegacyStageDirectory = root ? xrtPathJoin(root, "import") : NULL;
	char* source = XAdmin_PluginResourcePath(handle, "static", "import");
	bool ok = LegacyStageDirectory && source;
	if (ok && xrtPathExists(source)) {
		xdir dir = xrtDirOpen(source, XDIR_STAT);
		if (!dir) ok = false;
		else {
			xdirentry entry;
			int step;
			while (ok && (step = xrtDirNext(dir, &entry)) == XDIR_NEXT_ITEM) {
				if (entry.Info.Type == XFILE_TYPE_FILE && Transfer_StageFilename(entry.Name.Data)) {
					char* from = xrtDirEntryPath(dir, &entry);
					char* to = xrtPathJoin(LegacyStageDirectory, entry.Name.Data);
					ok = from && to && xrtDirCreateAll(LegacyStageDirectory) && xrtPathRename(from, to, false);
					xrtFree(to);
					xrtFree(from);
				}
			}
			ok = ok && step == XDIR_NEXT_END;
			xrtDirClose(dir);
		}
	}
	xrtFree(source);
	return ok;
}

void Transfer_StopStages(void)
{
	xrtFree(LegacyStageDirectory);
	LegacyStageDirectory = NULL;
}

static bool Transfer_WriteStage(XS_RequestObject req, const char* name, xvalue* reply, xvalue* session)
{
	int64 id = Transfer_SaveImport(name, "staged", 0, 0, 0, "{}", session);
	if (!id) return false;
	const char* raw = XAdmin_ReqBody(req);
	size_t size = XAdmin_ReqBodyLen(req);
	char relative[96];
	snprintf(relative, sizeof(relative), "import/staged-%lld.json", (long long)id);
	char report[176];
	snprintf(report, sizeof(report), "{\"stagedPath\":\"%s\",\"bytes\":%zu,\"written\":1}", relative, size);
	sqlite3_stmt* stmt = TransferSql[TRANSFER_STAGE_SAVE];
	bool ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, id) &&
		sqlite3_bind_blob(stmt, 2, raw, (int)size, SQLITE_STATIC) == SQLITE_OK) && sqlite3_changes(TransferDb) == 1;
	stmt = TransferSql[TRANSFER_STAGE_REPORT];
	ok = ok && Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindText(stmt, 2, report)) && sqlite3_changes(TransferDb) == 1;
	xvalue* payload = ok ? ValueObject() : NULL;
	ok = ok && payload && ValueSetText(payload, "sourceName", name) &&
		ValueSetText(payload, "stagedPath", relative) && ValueSetInt(payload, "bytes", (int64)size);
	char* json = ok ? xrtJsonStringify(payload, false, NULL) : NULL;
	int64 task = json ? Content_RecordCompletedTask("content.import.stage", "content_import_job", id, json, report) : 0;
	xrtFree(json);
	xrtValueRelease(payload);
	return task > 0 && Transfer_Audit("import_job", id, "import.stage", name, report, req, session) &&
		ValueSetInt(reply, "jobId", id) && ValueSetBool(reply, "jobSaved", true) && ValueSetText(reply, "jobStatus", "staged") &&
		ValueSetText(reply, "stagedPath", relative) && ValueSetInt(reply, "bytes", (int64)size) &&
		ValueSetInt(reply, "backgroundTaskId", task) && ValueSetBool(reply, "queued", true);
}

void Transfer_Stage(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* body = Transfer_Body(req, resp);
	if (!body) return;
	const char* name = ValueText(body, "sourceName");
	xvalue* reply = ValueObject();
	bool ok = reply && Pack_Exec(TransferDb, "BEGIN IMMEDIATE");
	if (ok) ok = Pack_Commit(TransferDb, Transfer_WriteStage(req, Transfer_Blank(name) ? "staged-upload" : name, reply, session));
	xrtValueRelease(body);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? "import payload staged" : "could not stage import payload");
}

static void* Transfer_ReadLegacyStage(sqlite3_stmt* stmt, size_t* size)
{
	const char* json = (const char*)sqlite3_column_text(stmt, 1);
	xvalue* report = json ? xrtJsonParse(xrtStrViewN(json, sqlite3_column_bytes(stmt, 1))) : NULL;
	const char* relative = ValueText(report, "stagedPath");
	void* data = NULL;
	if (relative && !strncmp(relative, "import/", 7) && Transfer_StageFilename(relative + 7)) {
		char* path = xrtPathJoin(LegacyStageDirectory, relative + 7);
		if (path) data = xrtFileReadAllLimit(path, 4194304, size);
		xrtFree(path);
	}
	xrtValueRelease(report);
	return data;
}

void Transfer_StageDownload(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 id = Pack_Query(req, "id", 0);
	if (id <= 0) { Pack_Reply(resp, 200, NULL, false, "import job id is required"); return; }
	sqlite3_stmt* stmt = TransferSql[TRANSFER_STAGE_RESULT];
	const void* data = NULL;
	void* old = NULL;
	size_t size = 0;
	if (Pack_BindInt(stmt, 1, id) && sqlite3_step(stmt) == SQLITE_ROW) {
		if (sqlite3_column_type(stmt, 0) == SQLITE_NULL) data = old = Transfer_ReadLegacyStage(stmt, &size);
		else {
			data = sqlite3_column_blob(stmt, 0);
			size = sqlite3_column_bytes(stmt, 0);
		}
	}
	if (data) Transfer_SendDownload(resp, "content-import", id, data, size);
	else Pack_Reply(resp, 200, NULL, false, "staged import payload not found");
	Pack_Reset(stmt);
	xrtFree(old);
}
