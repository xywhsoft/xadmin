#include "static_legacy.h"
#include "static_paths.h"
#include "pack_http.h"

static struct {
	xroot publicRoot;
	xroot archive;
	char* publicPath;
	const char* prefix;
	sqlite3_stmt* next;
	sqlite3_stmt* record;
	sqlite3_stmt* finish;
} Legacy;

bool StaticLegacy_Start(sqlite3* db, XAdminPluginHandle handle, const char* prefix)
{
	char* resource = XAdmin_PluginResourcePath(handle, "static", "index.html");
	Legacy.publicPath = resource ? xrtPathParent(resource) : NULL;
	xrtFree(resource);
	Legacy.prefix = prefix;
	Legacy.next = XP_SQL(db, "SELECT path FROM static_legacy_public WHERE pending=1 AND path>?1 COLLATE NOCASE "
		"ORDER BY path COLLATE NOCASE LIMIT 1");
	Legacy.record = XP_SQL(db, "UPDATE static_legacy_public SET archive_key=?2 WHERE path=?1");
	Legacy.finish = XP_SQL(db, "UPDATE static_legacy_public SET pending=0 WHERE path=?1");
	return Legacy.publicPath && Legacy.next && Legacy.record && Legacy.finish;
}

void StaticLegacy_Stop(void)
{
	sqlite3_finalize(Legacy.finish);
	sqlite3_finalize(Legacy.record);
	sqlite3_finalize(Legacy.next);
	if (Legacy.archive) xrtRootClose(Legacy.archive);
	if (Legacy.publicRoot) xrtRootClose(Legacy.publicRoot);
	xrtFree(Legacy.publicPath);
	memset(&Legacy, 0, sizeof(Legacy));
}

static bool StaticLegacy_Copy(const char* url, const char* relative)
{
	xfileinfo info;
	if (!xrtRootStat(Legacy.publicRoot, relative, false, &info))
		return xrtErrorIs(xrtGetError(), XERR_NOT_FOUND) != NULL;
	if (info.Type != XFILE_TYPE_FILE || info.Size > STATIC_FILE_MAX) return false;
	if (!info.Size) return xrtRootRemove(Legacy.publicRoot, relative);
	if (!Legacy.archive) Legacy.archive = StaticFiles_OpenArchive(Content_PluginDataPath());
	if (!Legacy.archive) return false;
	const xfileoptions options = {.Flags = XFILE_READ | XFILE_NOFOLLOW, .Share = XFILE_SHARE_READ};
	xfile file = xrtRootFileOpen(Legacy.publicRoot, relative, &options);
	if (!file) return false;
	size_t size = (size_t)info.Size, read = 0;
	char* bytes = xrtMalloc(size);
	char key[STATIC_FILE_KEY_SIZE];
	bool ok = bytes && xrtReadFull(file, bytes, size, &read) && read == size &&
		StaticFiles_Store(Legacy.archive, bytes, size, key);
	ok = xrtClose(file) && ok;
	xrtFree(bytes);
	/* Commit the path-to-copy association before removing anything from the
	 * old public directory. A restart can safely repeat either operation. */
	return ok && Pack_Done(Legacy.record, Pack_BindText(Legacy.record, 1, url) && Pack_BindText(Legacy.record, 2, key)) &&
		xrtRootRemove(Legacy.publicRoot, relative);
}

void StaticLegacy_Retire(void)
{
	Legacy.publicRoot = xrtRootOpen(Legacy.publicPath);
	if (!Legacy.publicRoot) return;
	size_t prefix = strlen(Legacy.prefix);
	char* cursor = NULL;
	while (true) {
		int rc = Pack_BindText(Legacy.next, 1, cursor) ? sqlite3_step(Legacy.next) : SQLITE_ERROR;
		char* path = rc == SQLITE_ROW ? xrtStrDup((const char*)sqlite3_column_text(Legacy.next, 0)) : NULL;
		Pack_Reset(Legacy.next);
		xrtFree(cursor);
		cursor = path;
		if (!cursor) break;
		const char* relative = !strncmp(cursor, Legacy.prefix, prefix) ? cursor + prefix : NULL;
		if (Static_IsRelativePath(relative) && StaticLegacy_Copy(cursor, relative))
			Pack_Done(Legacy.finish, Pack_BindText(Legacy.finish, 1, cursor));
	}
	xrtRootClose(Legacy.publicRoot);
	Legacy.publicRoot = NULL;
}
