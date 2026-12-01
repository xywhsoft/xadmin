#include "static_compat.h"
#include "static_files.h"
#include <sqlite3.h>
#include <stdio.h>
#include <string.h>

/* The legacy image supplies its own evaluator for existing private rules. */
bool Managed_AccessCheckRule(sqlite3* db, int64 target, XS_RequestObject req, xvalue* session,
	bool admin, xvalue* details);

static struct {
	sqlite3* db;
	sqlite3_stmt* byUrl;
	sqlite3_stmt* retired;
	sqlite3_stmt* byContent;
	xroot root;
	char* publicPath;
	const char* prefix;
	int publishStatus;
} StaticCompat;

static int StaticCompat_UrlStep(sqlite3_stmt* stmt, const char* url)
{
	return sqlite3_bind_text(stmt, 1, url, -1, SQLITE_STATIC) == SQLITE_OK ? sqlite3_step(stmt) : SQLITE_ERROR;
}

static void StaticCompat_Reset(sqlite3_stmt* stmt)
{
	sqlite3_reset(stmt);
	sqlite3_clear_bindings(stmt);
}

static bool StaticCompat_Respond(const char* path, XS_RequestObject req, XS_ResponseObject resp)
{
	char url[384];
	int length = snprintf(url, sizeof(url), "%s%s", StaticCompat.prefix, path);
	if (length <= 0 || length >= sizeof(url)) return false;
	sqlite3_stmt* stmt = StaticCompat.byUrl;
	int rc = StaticCompat_UrlStep(stmt, url);
	if (rc == SQLITE_ROW) {
		int64 target = sqlite3_column_int64(stmt, 0);
		bool published = sqlite3_column_type(stmt, 1) != SQLITE_NULL &&
			sqlite3_column_int(stmt, 1) >= StaticCompat.publishStatus;
		bool native = sqlite3_column_type(stmt, 2) != SQLITE_NULL;
		bool valid = sqlite3_column_int(stmt, 3) != 0;
		bool restricted = sqlite3_column_int(stmt, 4) != 0;
		int64 size = sqlite3_column_int64(stmt, 5);
		char key[STATIC_FILE_KEY_SIZE] = {0};
		const char* text = (const char*)sqlite3_column_text(stmt, 2);
		if (text && sqlite3_column_bytes(stmt, 2) == sizeof(key) - 1)
			memcpy(key, text, sizeof(key) - 1);
		StaticCompat_Reset(stmt);
		if (!published) StaticFiles_ReplyMissing(resp);
		else if (restricted || !Managed_AccessCheckRule(StaticCompat.db, target, NULL, NULL, false, NULL))
			StaticFiles_ReplyRestricted(resp);
		else if (!native) {
			const char* ext = strrchr(path, '.');
			if (!ext || (!xrtStrCaseEqual(xrtStrView(ext), XRT_STR_LITERAL(".html")) &&
				!xrtStrCaseEqual(xrtStrView(ext), XRT_STR_LITERAL(".htm")))) return false;
			StaticFiles_ReplyLegacy(StaticCompat.publicPath, path, req, resp);
		}
		else if (!valid || size <= 0 || size > STATIC_FILE_MAX) StaticFiles_ReplyMissing(resp);
		else StaticFiles_Reply(StaticCompat.root, key, (size_t)size, req, resp);
		return true;
	}
	StaticCompat_Reset(stmt);
	if (rc == SQLITE_DONE && StaticCompat.retired) {
		rc = StaticCompat_UrlStep(StaticCompat.retired, url);
		StaticCompat_Reset(StaticCompat.retired);
		if (rc == SQLITE_ROW) { StaticFiles_ReplyMissing(resp); return true; }
	}
	if (rc == SQLITE_DONE) return false;
	StaticFiles_ReplyError(resp);
	return true;
}

bool StaticCompat_CanPreview(int64 target)
{
	sqlite3_stmt* stmt = StaticCompat.byContent;
	bool visible = stmt && target > 0 && sqlite3_bind_int64(stmt, 1, target) == SQLITE_OK &&
		sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int(stmt, 0) >= StaticCompat.publishStatus;
	if (stmt) StaticCompat_Reset(stmt);
	return visible && Managed_AccessCheckRule(StaticCompat.db, target, NULL, NULL, false, NULL);
}

bool StaticCompat_Start(XAdminPluginHandle handle, const char* database, const char* dataPath,
	const char* urlPrefix, int publishStatus)
{
	if (sqlite3_open_v2(database, &StaticCompat.db, SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX, NULL) != SQLITE_OK ||
		sqlite3_busy_timeout(StaticCompat.db, 3000) != SQLITE_OK) return false;
	StaticCompat.prefix = urlPrefix;
	StaticCompat.publishStatus = publishStatus;
	char* resource = XAdmin_PluginResourcePath(handle, "static", "index.html");
	StaticCompat.publicPath = resource ? xrtPathParent(resource) : NULL;
	xrtFree(resource);
	if (!StaticCompat.publicPath) return false;
	bool native = sqlite3_table_column_metadata(StaticCompat.db, NULL, "static_artifact_file", "artifact_id",
		NULL, NULL, NULL, NULL, NULL) == SQLITE_OK;
	const char* sql = native ?
		"SELECT a.target_id,c.status,f.file_key,f.valid,f.restricted,f.size FROM static_artifact a "
		"LEFT JOIN content_item c ON c.id=a.target_id AND a.target_type='content' AND c.delete_time=0 AND c.is_draft=0 "
		"LEFT JOIN static_artifact_file f ON f.artifact_id=a.id WHERE a.path=?1 COLLATE NOCASE ORDER BY a.id DESC LIMIT 1" :
		"SELECT a.target_id,c.status,NULL,0,0,0 FROM static_artifact a LEFT JOIN content_item c "
		"ON c.id=a.target_id AND a.target_type='content' AND c.delete_time=0 AND c.is_draft=0 "
		"WHERE a.path=?1 COLLATE NOCASE ORDER BY a.id DESC LIMIT 1";
	if (native) {
		StaticCompat.root = StaticFiles_Open(dataPath);
		if (!StaticCompat.root || sqlite3_prepare_v3(StaticCompat.db,
			"SELECT 1 FROM static_retired_url WHERE path=?1", -1, SQLITE_PREPARE_PERSISTENT, &StaticCompat.retired, NULL) != SQLITE_OK) return false;
	}
	return sqlite3_prepare_v3(StaticCompat.db, sql, -1, SQLITE_PREPARE_PERSISTENT, &StaticCompat.byUrl, NULL) == SQLITE_OK &&
		sqlite3_prepare_v3(StaticCompat.db, "SELECT status FROM content_item WHERE id=?1 AND delete_time=0 AND is_draft=0",
			-1, SQLITE_PREPARE_PERSISTENT, &StaticCompat.byContent, NULL) == SQLITE_OK &&
		XAdmin_RegisterStaticResponder(handle, StaticCompat_Respond) == 0;
}

void StaticCompat_Stop(void)
{
	sqlite3_finalize(StaticCompat.byContent);
	sqlite3_finalize(StaticCompat.retired);
	sqlite3_finalize(StaticCompat.byUrl);
	if (StaticCompat.db) sqlite3_close(StaticCompat.db);
	if (StaticCompat.root) xrtRootClose(StaticCompat.root);
	xrtFree(StaticCompat.publicPath);
	memset(&StaticCompat, 0, sizeof(StaticCompat));
}
