#include <limits.h>
#include "../include/xadmin/content_time.h"

/* Generated packages have a candidate directory and a separately approved image.
 * The pending record protects the private DB across an OnStart commit and a
 * host failure (including a process exit) before the approval commit. */
static bool PluginContent_IsManaged(const xvalue* manifest)
{
	const char* managed = ValueText(ValueGet(manifest, "runtime"), "xadminManaged");
	return managed && !strcmp(managed, "content");
}

static char* PluginContent_Path(const char* xid, int generation, const char* suffix)
{
	return xrtFormat("%s/.live/%s/%d%s", AppPath, xid, generation, suffix);
}

static bool PluginContent_ReadState(const char* xid, int* approved, int* pending)
{
	sqlite3_stmt* stmt = NULL;
	*approved = *pending = 0;
	bool ok = sqlite3_prepare_v2(G_DB, "SELECT approved,pending FROM plugin_content_activation WHERE xid=?",
		-1, &stmt, NULL) == SQLITE_OK;
	if (ok) {
		Plugin_BindText(stmt, 1, xid);
		int rc = sqlite3_step(stmt);
		if (rc == SQLITE_ROW) {
			*approved = sqlite3_column_int(stmt, 0);
			*pending = sqlite3_column_int(stmt, 1);
		} else ok = rc == SQLITE_DONE;
	}
	sqlite3_finalize(stmt);
	return ok;
}

static bool PluginContent_WriteState(const char* xid, int approved, int pending)
{
	sqlite3_stmt* stmt = NULL;
	bool ok = sqlite3_prepare_v2(G_DB,
		"INSERT INTO plugin_content_activation(xid,approved,pending) VALUES(?,?,?) "
		"ON CONFLICT(xid) DO UPDATE SET approved=excluded.approved,pending=excluded.pending",
		-1, &stmt, NULL) == SQLITE_OK;
	if (ok) {
		Plugin_BindText(stmt, 1, xid);
		sqlite3_bind_int(stmt, 2, approved);
		sqlite3_bind_int(stmt, 3, pending);
		ok = DB_BeginWrite() && DB_EndWrite(DB_Write(stmt, true));
	}
	sqlite3_finalize(stmt);
	return ok;
}

static bool PluginContent_CopyDb(const char* from, const char* to)
{
	sqlite3* source = NULL;
	sqlite3* target = NULL;
	bool ok = sqlite3_open_v2(from, &source, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK &&
		sqlite3_open_v2(to, &target, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) == SQLITE_OK;
	if (ok) {
		sqlite3_backup* backup = sqlite3_backup_init(target, "main", source, "main");
		ok = backup && sqlite3_backup_step(backup, -1) == SQLITE_DONE;
		if (backup) ok = sqlite3_backup_finish(backup) == SQLITE_OK && ok;
	}
	sqlite3_close(target);
	sqlite3_close(source);
	return ok;
}

static void PluginContent_Discard(const char* xid, int generation, bool image)
{
	if (generation <= 0) return;
	char* path = PluginContent_Path(xid, generation, image ? "" : ".db");
	if (path && xrtPathExists(path)) {
		if (image) xrtDirRemoveAll(path);
		else xrtFileDelete(path);
	}
	xrtFree(path);
}

static bool PluginContent_Recover(PluginInstance* inst)
{
	if (!sqlite3_get_autocommit(G_DB)) return false;
	int approved, pending;
	if (!PluginContent_ReadState(inst->xid, &approved, &pending)) return false;
	if (!pending) return true;
	char* backup = PluginContent_Path(inst->xid, pending, ".db");
	bool ok = backup && PluginContent_CopyDb(backup, inst->dbPath) &&
		PluginContent_WriteState(inst->xid, approved, 0);
	xrtFree(backup);
	if (ok) {
		PluginContent_Discard(inst->xid, pending, false);
		PluginContent_Discard(inst->xid, pending, true);
	}
	return ok;
}

/* Interrupted processes can leave scratch images before a pending marker
 * exists, or after approval is durable. Only the approved image survives. */
static int PluginContent_PruneEntry(const char* path, size_t size, bool directory, void* context)
{
	(void)size;
	const char* name = path + strlen(path);
	while (name > path && name[-1] != '/' && name[-1] != '\\') name--;
	if (*name < '1' || *name > '9') return 0;
	char* suffix;
	long generation = strtol(name, &suffix, 10);
	if (generation <= 0 || generation > INT_MAX) return 0;
	if (directory && !*suffix && generation != *(const int*)context) xrtDirRemoveAll(path);
	if (!directory && (!strcmp(suffix, ".db") || !strcmp(suffix, ".db-journal"))) xrtFileDelete(path);
	return 0;
}

static void PluginContent_RecoverAtBoot(PluginInstance* inst)
{
	if (!PluginContent_Recover(inst)) {
		printf("[plugin][error] private database recovery pending for %s\n", inst->xid);
		return;
	}
	char* directory = xrtFormat("%s/.live/%s", AppPath, inst->xid);
	if (directory && xrtDirExists(directory)) DirScan(directory, false, PluginContent_PruneEntry, &inst->contentImage);
	xrtFree(directory);
}

static bool PluginContent_Snapshot(PluginInstance* inst, bool releaseLock)
{
	int approved, pending;
	if (!PluginContent_ReadState(inst->xid, &approved, &pending) || pending || approved == INT_MAX) return false;
	int generation = Plugin_NextGeneration(inst->xid);
	if (generation <= approved) generation = approved + 1;
	char* path = PluginContent_Path(inst->xid, generation, "");
	/* Only an admin candidate has a reserved plugin slot and private destination.
	 * Generation selection above and all other database access stay locked. */
	if (releaseLock) xrtMutexUnlock(G_RequestLock);
	char* parent = path ? xrtPathParent(path) : NULL;
	bool ok = parent && strlen(path) < sizeof(inst->rootPath) && xrtDirCreateAll(parent) &&
		(!xrtPathExists(path) || xrtDirRemoveAll(path));
	/* The image is private until SQLite approves it. Copy directly to the
	 * clean destination so xrt doesn't add another staging path component. */
	if (ok && !xrtDirCopy(inst->rootPath, path, true)) {
		const xerror* error = xrtGetError();
		printf("[plugin] snapshot copy failed for %s (code=%d): %s\n", inst->xid,
			error ? (int)xrtErrorSystemCode(error) : 0, error ? xrtErrorMessage(error) : "no filesystem error");
		if (xrtPathExists(path)) xrtDirRemoveAll(path);
		ok = false;
	}
	if (ok) {
		strcpy(inst->rootPath, path);
		inst->contentImage = generation;
	} else printf("[plugin] could not snapshot content package %s\n", inst->xid);
	xrtFree(parent);
	xrtFree(path);
	if (releaseLock) xrtMutexLock(G_RequestLock);
	return ok;
}

static bool PluginContent_AllowsTimeFormat(const PluginInstance* inst)
{
	const char* format = ValueText(ValueGet(inst->manifest, "runtime"), "contentTimeFormat");
	if (format) return !strcmp(format, "xrt-ms");
	if (!xrtPathExists(inst->dbPath)) return true;
	sqlite3* db = NULL;
	bool converted;
	bool ok = sqlite3_open_v2(inst->dbPath, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK &&
		XAdmin_ContentUsesXrtTime(db, &converted) && !converted;
	sqlite3_close(db);
	if (!ok) printf("[plugin] %s needs a package generated for the current content time format\n", inst->xid);
	return ok;
}

static bool PluginContent_Begin(PluginInstance* inst)
{
	int approved, pending;
	if (!inst->contentImage) return true;
	if (!sqlite3_get_autocommit(G_DB) || !PluginContent_AllowsTimeFormat(inst)) return false;
	if (!PluginContent_ReadState(inst->xid, &approved, &pending) || pending) return false;
	if (inst->contentImage == approved) return true;
	char* backup = PluginContent_Path(inst->xid, inst->contentImage, ".db");
	sqlite3* empty = NULL;
	bool ok = backup && (!xrtPathExists(backup) || xrtFileDelete(backup));
	if (ok && !xrtPathExists(inst->dbPath))
		ok = sqlite3_open(inst->dbPath, &empty) == SQLITE_OK;
	sqlite3_close(empty);
	ok = ok && PluginContent_CopyDb(inst->dbPath, backup) &&
		PluginContent_WriteState(inst->xid, approved, inst->contentImage);
	xrtFree(backup);
	return ok;
}

static bool PluginContent_Approve(PluginInstance* inst)
{
	if (!inst->contentImage) return Content_ApplyPluginRevision(inst);
	int approved, pending;
	if (!PluginContent_ReadState(inst->xid, &approved, &pending)) return false;
	/* 重启或恢复已批准的镜像时，模型可能已经被删除或改绑。 */
	if (approved == inst->contentImage && !pending) return true;
	return pending == inst->contentImage && Content_ApplyPluginRevision(inst) &&
		PluginContent_WriteState(inst->xid, pending, 0);
}

/* Bootstrap deployments that already ran before the host stored the approved
 * image. A candidate with a different revision needs explicit activation. */
static bool PluginContent_CanBootstrap(PluginInstance* inst)
{
	const xvalue* runtime = ValueGet(inst->manifest, "runtime");
	int64 model = ValueInt(runtime, "contentModelId"), revision = ValueInt(runtime, "contentRevision");
	if (!model || !revision) return false;
	sqlite3_stmt* stmt = NULL;
	bool ok = sqlite3_prepare_v2(G_DB, "SELECT 1 FROM content_model WHERE id=? AND applied_revision=? AND status<>'deleted'",
		-1, &stmt, NULL) == SQLITE_OK;
	if (ok) {
		sqlite3_bind_int64(stmt, 1, model);
		sqlite3_bind_int64(stmt, 2, revision);
		ok = sqlite3_step(stmt) == SQLITE_ROW;
	}
	sqlite3_finalize(stmt);
	return ok;
}

/* Preserve the last applied candidate before generation replaces it on a
 * legacy installation that has not yet created an approved image. */
static bool PluginContent_PreserveApplied(const char* xid, const char* package)
{
	int approved, pending;
	if (!PluginContent_ReadState(xid, &approved, &pending) || pending) return false;
	if (approved) return true;
	char* file = xrtPathJoin(package, "plugin.json");
	xvalue* manifest = file ? Plugin_LoadFlatJson(file) : NULL;
	xrtFree(file);
	if (!manifest) return false;
	bool ok = true;
	const xvalue* runtime = ValueGet(manifest, "runtime");
	int64 model = ValueInt(runtime, "contentModelId");
	sqlite3_stmt* stmt = NULL;
	int64 applied = 0;
	if (model > 0) {
		ok = sqlite3_prepare_v2(G_DB, "SELECT applied_revision FROM content_model WHERE id=?", -1, &stmt, NULL) == SQLITE_OK;
		if (ok) {
			sqlite3_bind_int64(stmt, 1, model);
			int rc = sqlite3_step(stmt);
			if (rc == SQLITE_ROW) applied = sqlite3_column_int64(stmt, 0);
			else ok = rc == SQLITE_DONE;
		}
	}
	sqlite3_finalize(stmt);
	if (ok && applied > 0) {
		/* Never approve a different, unreviewed revision to fill a missing backup. */
		PluginInstance image = {0};
		ok = PluginContent_IsManaged(manifest) && ValueInt(runtime, "contentRevision") == applied &&
			strlen(package) < sizeof(image.rootPath) && strlen(xid) < sizeof(image.xid);
		if (ok) {
			strcpy(image.xid, xid);
			strcpy(image.rootPath, package);
			ok = PluginContent_Snapshot(&image, false) && PluginContent_WriteState(xid, image.contentImage, 0);
			if (!ok) PluginContent_Discard(xid, image.contentImage, true);
		}
		if (!ok) printf("[plugin][error] preserve the previously applied package for %s before regenerating\n", xid);
	}
	xrtValueRelease(manifest);
	return ok;
}

/* Preserve mutable files written by older generated code to the approved
 * image. Copy only known state, never replace a different operator payload. */
static bool PluginContent_CopyState(const char* source, const char* target, bool keepTarget)
{
	xfileinfo info;
	if (!xrtPathStat(source, false, &info)) return xrtErrorKind(xrtGetError()) == XERR_NOT_FOUND;
	if (info.Type != XFILE_TYPE_FILE || info.Size > 4194304) return false;
	size_t size = 0, existingSize = 0;
	bytes data = xrtFileReadAllLimit(source, 4194304, &size);
	if (!data) return false;
	bool exists = xrtPathStat(target, false, &info);
	bool ok = false;
	if (exists && info.Type == XFILE_TYPE_FILE) {
		bytes existing = keepTarget ? NULL : xrtFileReadAllLimit(target, 4194304, &existingSize);
		ok = keepTarget || (existing && existingSize == size && !memcmp(data, existing, size));
		xrtFree(existing);
	} else if (!exists && xrtErrorKind(xrtGetError()) == XERR_NOT_FOUND) {
		char* parent = xrtPathParent(target);
		ok = parent && xrtDirCreateAll(parent) && xrtFileWriteAtomic(target, (xbytesview){data, size});
		xrtFree(parent);
	}
	xrtFree(data);
	return ok;
}

static bool PluginContent_SaveLegacyState(PluginInstance* inst)
{
	if (!inst->contentImage) return true;
	char* from = xrtPathJoin(inst->rootPath, "custom/capability.mounts.json");
	char* to = xrtPathJoin(inst->dataPath, "custom/capability.mounts.json");
	bool ok = from && to && PluginContent_CopyState(from, to, true);
	xrtFree(from); xrtFree(to);
	if (!ok) return false;
	char* dir = xrtPathJoin(inst->rootPath, "static/import");
	xfileinfo info;
	if (!dir) return false;
	if (!xrtPathStat(dir, false, &info)) {
		ok = xrtErrorKind(xrtGetError()) == XERR_NOT_FOUND;
		xrtFree(dir);
		return ok;
	}
	xdir scan = info.Type == XFILE_TYPE_DIRECTORY ? xrtDirOpen(dir, XDIR_STAT) : NULL;
	xrtFree(dir);
	if (!scan) return false;
	xdirentry entry;
	int step = XDIR_NEXT_ITEM;
	while (ok && (step = xrtDirNext(scan, &entry)) == XDIR_NEXT_ITEM) {
		if (entry.Info.Type != XFILE_TYPE_FILE || strncmp(entry.Name.Data, "staged-", 7)) continue;
		const char* digits = entry.Name.Data + 7;
		size_t n = strspn(digits, "0123456789");
		if (!n || n > 23 || strcmp(digits + n, ".json")) continue;
		from = xrtDirEntryPath(scan, &entry);
		xstrview parts[] = {xrtStrView(inst->dataPath), XRT_STR_LITERAL("import"), entry.Name};
		to = xrtPathBuild(parts, 3, XPATH_NATIVE);
		ok = from && to && PluginContent_CopyState(from, to, false);
		xrtFree(from); xrtFree(to);
	}
	xrtDirClose(scan);
	return ok && step == XDIR_NEXT_END;
}

static xvalue* PluginContent_LoadApproved(const char* xid, int* image, char* root, size_t size)
{
	int pending;
	if (!PluginContent_ReadState(xid, image, &pending) || !*image) return NULL;
	char* path = PluginContent_Path(xid, *image, "");
	char* file = path ? xrtPathJoin(path, "plugin.json") : NULL;
	xvalue* manifest = file ? Plugin_LoadFlatJson(file) : NULL;
	const char* manifestXid = ValueText(manifest, "xid");
	if (!path || strlen(path) >= size || !manifestXid || strcmp(manifestXid, xid) || !PluginContent_IsManaged(manifest)) {
		xrtValueRelease(manifest);
		manifest = NULL;
	} else strcpy(root, path);
	xrtFree(file);
	xrtFree(path);
	return manifest;
}
