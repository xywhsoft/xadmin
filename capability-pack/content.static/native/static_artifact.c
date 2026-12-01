#include "static_artifact.h"
#include "static_paths.h"
#include "pack_http.h"

static bool StaticArtifacts_Prepare(sqlite3* db, sqlite3_stmt** stmt, const char* sql)
{
	return sqlite3_prepare_v3(db, sql, -1, SQLITE_PREPARE_PERSISTENT, stmt, NULL) == SQLITE_OK;
}

bool StaticArtifacts_Start(StaticArtifacts* artifacts, sqlite3* db, const char* xid)
{
	artifacts->db = db;
	artifacts->root = StaticFiles_Open(Content_PluginDataPath());
	artifacts->urlPrefix = xrtFormat("/plugin-static/%s/", xid);
	return artifacts->root && artifacts->urlPrefix &&
		StaticArtifacts_Prepare(db, &artifacts->find,
			"SELECT a.target_id,coalesce(c.delete_time=0 AND c.is_draft=0 AND c.status>=?2,0),"
			"f.file_key,f.size,f.valid,f.restricted FROM static_artifact a "
			"LEFT JOIN content_item c ON c.id=a.target_id AND a.target_type='content' "
			"LEFT JOIN static_artifact_file f ON f.artifact_id=a.id "
			"WHERE a.path=?1 COLLATE NOCASE ORDER BY a.id DESC LIMIT 1") &&
		StaticArtifacts_Prepare(db, &artifacts->retired, "SELECT 1 FROM static_retired_url WHERE path=?1") &&
		StaticArtifacts_Prepare(db, &artifacts->exists,
			"SELECT 1 FROM static_artifact WHERE path=?1 COLLATE NOCASE "
			"AND (rule_id<>?2 OR target_type<>'content' OR target_id<>?3) LIMIT 1") &&
		StaticArtifacts_Prepare(db, &artifacts->reserve,
			"INSERT INTO static_artifact(rule_id,target_type,target_id,path,hash,create_time,update_time) "
			"VALUES(?1,'content',?2,?3,?4,?5,?5) ON CONFLICT(rule_id,target_type,target_id) DO UPDATE SET "
			"path=excluded.path,hash=excluded.hash,update_time=excluded.update_time RETURNING id") &&
		StaticArtifacts_Prepare(db, &artifacts->store,
			"INSERT INTO static_artifact_file(artifact_id,file_key,size,valid,restricted) VALUES(?1,?2,?3,1,?4) "
			"ON CONFLICT(artifact_id) DO UPDATE SET file_key=excluded.file_key,size=excluded.size,"
			"valid=1,restricted=excluded.restricted") &&
		StaticArtifacts_Prepare(db, &artifacts->invalidate,
			"UPDATE static_artifact_file SET valid=0 WHERE artifact_id IN "
			"(SELECT id FROM static_artifact WHERE target_type='content' AND target_id=?1)") &&
		StaticArtifacts_Prepare(db, &artifacts->removeTarget,
			"DELETE FROM static_artifact WHERE target_type='content' AND target_id=?1") &&
		StaticArtifacts_Prepare(db, &artifacts->retiredFiles,
			"SELECT file_key FROM static_retired_file r WHERE NOT EXISTS "
			"(SELECT 1 FROM static_artifact_file f WHERE f.file_key=r.file_key) ORDER BY r.file_key LIMIT ?1") &&
		StaticArtifacts_Prepare(db, &artifacts->forgetFile, "DELETE FROM static_retired_file WHERE file_key=?1");
}

void StaticArtifacts_Stop(StaticArtifacts* artifacts)
{
	sqlite3_finalize(artifacts->forgetFile);
	sqlite3_finalize(artifacts->retiredFiles);
	sqlite3_finalize(artifacts->removeTarget);
	sqlite3_finalize(artifacts->invalidate);
	sqlite3_finalize(artifacts->store);
	sqlite3_finalize(artifacts->reserve);
	sqlite3_finalize(artifacts->exists);
	sqlite3_finalize(artifacts->retired);
	sqlite3_finalize(artifacts->find);
	if (artifacts->root) xrtRootClose(artifacts->root);
	xrtFree(artifacts->urlPrefix);
	memset(artifacts, 0, sizeof(*artifacts));
}

char* StaticArtifacts_Url(const StaticArtifacts* artifacts, const char* relativePath)
{
	return relativePath ? xrtFormat("%s%s", artifacts->urlPrefix, relativePath) : NULL;
}

enum StaticArtifactResult StaticArtifacts_Find(StaticArtifacts* artifacts, const char* relativePath, StaticArtifact* row)
{
	char path[320];
	int count = snprintf(path, sizeof(path), "%s%s", artifacts->urlPrefix, relativePath);
	if (count <= 0 || count >= sizeof(path)) return STATIC_ARTIFACT_MISSING;
	sqlite3_stmt* stmt = artifacts->find;
	int rc = Pack_BindText(stmt, 1, path) && Pack_BindInt(stmt, 2, Content_PublicStatus()) ?
		sqlite3_step(stmt) : SQLITE_ERROR;
	if (rc == SQLITE_ROW) {
		memset(row, 0, sizeof(*row));
		row->targetId = sqlite3_column_int64(stmt, 0);
		row->published = sqlite3_column_int(stmt, 1) != 0;
		const char* fileKey = (const char*)sqlite3_column_text(stmt, 2);
		if (fileKey && sqlite3_column_bytes(stmt, 2) == STATIC_FILE_KEY_SIZE - 1) {
			memcpy(row->fileKey, fileKey, STATIC_FILE_KEY_SIZE - 1);
			row->size = (size_t)sqlite3_column_int64(stmt, 3);
			row->valid = sqlite3_column_int(stmt, 4) != 0;
			row->restricted = sqlite3_column_int(stmt, 5) != 0;
		}
	}
	Pack_Reset(stmt);
	if (rc == SQLITE_ROW) return STATIC_ARTIFACT_FOUND;
	if (rc != SQLITE_DONE) return STATIC_ARTIFACT_ERROR;
	stmt = artifacts->retired;
	rc = Pack_BindText(stmt, 1, path) ? sqlite3_step(stmt) : SQLITE_ERROR;
	Pack_Reset(stmt);
	return rc == SQLITE_ROW ? STATIC_ARTIFACT_RETIRED : rc == SQLITE_DONE ? STATIC_ARTIFACT_MISSING : STATIC_ARTIFACT_ERROR;
}

static bool StaticArtifacts_WriteReference(StaticArtifacts* artifacts, int64 id, const char* fileKey, size_t size, bool restricted)
{
	sqlite3_stmt* stmt = artifacts->store;
	return Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindText(stmt, 2, fileKey) &&
		Pack_BindInt(stmt, 3, size) && Pack_BindInt(stmt, 4, restricted)) && sqlite3_changes(artifacts->db) == 1;
}

bool StaticArtifacts_Store(StaticArtifacts* artifacts, const StaticArtifactInput* input, int64* id)
{
	if (sqlite3_get_autocommit(artifacts->db) || input->targetId <= 0 ||
		!Static_IsHtmlPath(input->relativePath)) return false;
	char* path = StaticArtifacts_Url(artifacts, input->relativePath);
	sqlite3_stmt* stmt = artifacts->exists;
	bool ok = path && Pack_BindText(stmt, 1, path) && Pack_BindInt(stmt, 2, input->ruleId) &&
		Pack_BindInt(stmt, 3, input->targetId) && sqlite3_step(stmt) == SQLITE_DONE;
	Pack_Reset(stmt);
	char fileKey[STATIC_FILE_KEY_SIZE];
	ok = ok && StaticFiles_Store(artifacts->root, input->html, input->size, fileKey);
	stmt = artifacts->reserve;
	ok = ok && Pack_BindInt(stmt, 1, input->ruleId) && Pack_BindInt(stmt, 2, input->targetId) &&
		Pack_BindText(stmt, 3, path) && Pack_BindText(stmt, 4, fileKey) &&
		Pack_BindInt(stmt, 5, xrtNow()) && sqlite3_step(stmt) == SQLITE_ROW;
	int64 written = ok ? sqlite3_column_int64(stmt, 0) : 0;
	ok = ok && sqlite3_step(stmt) == SQLITE_DONE;
	Pack_Reset(stmt);
	xrtFree(path);
	ok = ok && StaticArtifacts_WriteReference(artifacts, written, fileKey, input->size, input->restricted);
	if (ok && id) *id = written;
	return ok;
}

bool StaticArtifacts_Backfill(StaticArtifacts* artifacts, int64 artifactId, const char* html, size_t size, bool restricted)
{
	char fileKey[STATIC_FILE_KEY_SIZE];
	return artifactId > 0 && !sqlite3_get_autocommit(artifacts->db) &&
		StaticFiles_Store(artifacts->root, html, size, fileKey) &&
		StaticArtifacts_WriteReference(artifacts, artifactId, fileKey, size, restricted);
}

bool StaticArtifacts_Invalidate(StaticArtifacts* artifacts, int64 targetId, bool remove)
{
	sqlite3_stmt* stmt = remove ? artifacts->removeTarget : artifacts->invalidate;
	return Pack_Done(stmt, Pack_BindInt(stmt, 1, targetId));
}

bool StaticArtifacts_Prune(StaticArtifacts* artifacts, int limit, int* removed)
{
	*removed = 0;
	if (limit <= 0 || limit > 5000) return false;
	char (*keys)[STATIC_FILE_KEY_SIZE] = xrtMalloc((size_t)limit * sizeof(*keys));
	if (!keys || !Pack_Exec(artifacts->db, "BEGIN IMMEDIATE")) {
		xrtFree(keys);
		return false;
	}
	sqlite3_stmt* stmt = artifacts->retiredFiles;
	int count = 0, rc = SQLITE_ERROR;
	bool ok = Pack_BindInt(stmt, 1, limit);
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		const char* key = (const char*)sqlite3_column_text(stmt, 0);
		ok = key && sqlite3_column_bytes(stmt, 0) == STATIC_FILE_KEY_SIZE - 1;
		if (ok) memcpy(keys[count++], key, STATIC_FILE_KEY_SIZE);
	}
	Pack_Reset(stmt);
	ok = ok && rc == SQLITE_DONE;
	for (int i = 0; ok && i < count; i++) {
		/* No public URL references the file. Removing it first lets a
		 * subsequent attempt finish if the database commit fails. */
		ok = StaticFiles_Remove(artifacts->root, keys[i]) &&
			Pack_Done(artifacts->forgetFile, Pack_BindText(artifacts->forgetFile, 1, keys[i]));
	}
	xrtFree(keys);
	ok = Pack_Commit(artifacts->db, ok);
	if (ok) *removed = count;
	return ok;
}

bool StaticArtifacts_Respond(StaticArtifacts* artifacts, const char* relativePath, XS_RequestObject req, XS_ResponseObject resp)
{
	if (!Static_IsHtmlPath(relativePath)) return false;
	StaticArtifact row;
	enum StaticArtifactResult result = StaticArtifacts_Find(artifacts, relativePath, &row);
	if (result == STATIC_ARTIFACT_MISSING) return false;
	/* Never choose a more privileged representation from a viewer session.
	 * The URL can be shared by caches and crawlers. */
	if (result == STATIC_ARTIFACT_ERROR) StaticFiles_ReplyError(resp);
	else if (result == STATIC_ARTIFACT_RETIRED || !row.published) StaticFiles_ReplyMissing(resp);
	else if (row.restricted || (Content_PublicCountsHidden() && !Content_CanReadPublic(row.targetId, NULL, NULL)))
		StaticFiles_ReplyRestricted(resp);
	else if (!row.valid) StaticFiles_ReplyMissing(resp);
	else StaticFiles_Reply(artifacts->root, row.fileKey, row.size, req, resp);
	return true;
}
