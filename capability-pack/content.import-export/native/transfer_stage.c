#include "transfer_internal.h"

static char* LegacyStageDirectory;
static char* LegacyStageSource;

#define TRANSFER_LEGACY_STAGE_MAX 4194304

static bool Transfer_StageFilename(const char* name)
{
	if (!name || strncmp(name, "staged-", 7)) return false;
	const char* number = name + 7;
	size_t digits = strspn(number, "0123456789");
	return digits > 0 && digits <= 23 && !strcmp(number + digits, ".json");
}

static bool Transfer_CopyStage(const char* source, const char* target)
{
	size_t size = 0;
	xfileinfo info;
	if (xrtPathStat(target, false, &info)) return false; /* Never replace a conflicting private copy. */
	if (xrtErrorKind(xrtGetError()) != XERR_NOT_FOUND) return false;
	void* data = xrtFileReadAllLimit(source, TRANSFER_LEGACY_STAGE_MAX, &size);
	bool ok = data && size && xrtFileWriteAtomic(target, (xbytesview){data, size});
	xrtFree(data);
	return ok;
}

static bool Transfer_SameStage(const char* source, const char* target)
{
	xfileinfo info;
	if (!xrtPathStat(target, false, &info) || info.Type != XFILE_TYPE_FILE) return false;
	size_t sourceSize = 0, targetSize = 0;
	void* original = xrtFileReadAllLimit(source, TRANSFER_LEGACY_STAGE_MAX, &sourceSize);
	void* privateCopy = original ? xrtFileReadAllLimit(target, TRANSFER_LEGACY_STAGE_MAX, &targetSize) : NULL;
	bool same = privateCopy && sourceSize == targetSize && !memcmp(original, privateCopy, sourceSize);
	xrtFree(privateCopy);
	xrtFree(original);
	return same;
}

static bool Transfer_MoveStages(const char* source, bool retire)
{
	xfileinfo info;
	if (!xrtPathStat(source, false, &info)) return xrtErrorKind(xrtGetError()) == XERR_NOT_FOUND;
	if (info.Type != XFILE_TYPE_DIRECTORY) return false;
	xdir dir = xrtDirOpen(source, XDIR_STAT);
	if (!dir) return false;
	xdirentry entry;
	int step = XDIR_NEXT_ITEM;
	bool ok = true;
	while (ok && (step = xrtDirNext(dir, &entry)) == XDIR_NEXT_ITEM) {
		if (entry.Info.Type != XFILE_TYPE_FILE || !Transfer_StageFilename(entry.Name.Data)) continue;
		char* from = xrtDirEntryPath(dir, &entry);
		char* to = xrtPathJoin(LegacyStageDirectory, entry.Name.Data);
		if (retire) {
			if (from && to && Transfer_SameStage(from, to)) xrtFileDelete(from);
		} else {
			ok = from && to && xrtDirCreateAll(LegacyStageDirectory) &&
				(Transfer_SameStage(from, to) || (Transfer_CopyStage(from, to) && Transfer_SameStage(from, to))) &&
				xrtFileDelete(from);
		}
		xrtFree(to);
		xrtFree(from);
	}
	xrtDirClose(dir);
	return ok && step == XDIR_NEXT_END;
}

/* Each recorded successful legacy stage must survive the image swap. An
 * older package may have written only to its approved image; if the host
 * did not supply/copy those files, reject activation rather than orphan it. */
static bool Transfer_VerifyStages(void)
{
	sqlite3_stmt* stmt = NULL;
	int rc = sqlite3_prepare_v2(TransferDb, "SELECT j.id,j.report_json FROM content_import_job j "
		"WHERE j.status='staged' AND NOT EXISTS(SELECT 1 FROM content_import_payload p WHERE p.job_id=j.id)",
		-1, &stmt, NULL);
	bool ok = rc == SQLITE_OK;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		const char* json = (const char*)sqlite3_column_text(stmt, 1);
		xvalue* report = json ? xrtJsonParse(xrtStrViewN(json, sqlite3_column_bytes(stmt, 1))) : NULL;
		const char* relative = ValueText(report, "stagedPath");
		if (ValueInt(report, "written") == 1) {
			char* path = relative && !strncmp(relative, "import/", 7) && Transfer_StageFilename(relative + 7) ?
				xrtPathJoin(LegacyStageDirectory, relative + 7) : NULL;
			xfileinfo info;
			size_t size = 0;
			void* bytes = path && xrtPathStat(path, false, &info) && info.Type == XFILE_TYPE_FILE ?
				xrtFileReadAllLimit(path, TRANSFER_LEGACY_STAGE_MAX, &size) : NULL;
			ok = bytes && size && (int64)size == ValueInt(report, "bytes");
			if (!ok) printf("[content.import-export] missing or invalid staged import #%lld; preserve the approved image and restore the payload before activation\n",
				(long long)sqlite3_column_int64(stmt, 0));
			xrtFree(bytes);
			xrtFree(path);
		}
		xrtValueRelease(report);
	}
	sqlite3_finalize(stmt);
	return ok && rc == SQLITE_DONE;
}

bool Transfer_MigrateStages(XAdminPluginHandle handle)
{
	const char* root = Content_PluginDataPath();
	LegacyStageDirectory = root ? xrtPathJoin(root, "import") : NULL;
	LegacyStageSource = XAdmin_ContentLegacyStaticPath(handle, "import");
	char* source = XAdmin_PluginResourcePath(handle, "static", "import");
	/* Remove only the candidate copy during startup, after a verified copy.
	 * A rejected activation can still serve the original. */
	bool ok = LegacyStageDirectory && LegacyStageSource && source && Transfer_MoveStages(source, false) && Transfer_VerifyStages();
	xrtFree(source);
	return ok;
}

void Transfer_Ready(void)
{
	Transfer_MoveStages(LegacyStageSource, true);
}

void Transfer_StopStages(void)
{
	xrtFree(LegacyStageSource);
	xrtFree(LegacyStageDirectory);
	LegacyStageSource = NULL;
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
		if (path) data = xrtFileReadAllLimit(path, TRANSFER_LEGACY_STAGE_MAX, size);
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
