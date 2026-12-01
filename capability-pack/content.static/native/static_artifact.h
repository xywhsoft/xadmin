#ifndef XADMIN_CONTENT_STATIC_ARTIFACT_H
#define XADMIN_CONTENT_STATIC_ARTIFACT_H

#include "static_files.h"
#include "content_pack.h"

typedef struct StaticArtifacts {
	sqlite3* db;
	xroot root;
	char* urlPrefix;
	sqlite3_stmt* find;
	sqlite3_stmt* retired;
	sqlite3_stmt* exists;
	sqlite3_stmt* reserve;
	sqlite3_stmt* store;
	sqlite3_stmt* invalidate;
	sqlite3_stmt* removeTarget;
	sqlite3_stmt* retiredFiles;
	sqlite3_stmt* forgetFile;
} StaticArtifacts;

typedef struct StaticArtifactInput {
	int64 ruleId, targetId;
	const char* relativePath;
	const char* html;
	size_t size;
	bool restricted;
} StaticArtifactInput;

typedef struct StaticArtifact {
	int64 targetId;
	size_t size;
	char fileKey[STATIC_FILE_KEY_SIZE];
	bool published, valid, restricted;
} StaticArtifact;

enum StaticArtifactResult {
	STATIC_ARTIFACT_ERROR = -1,
	STATIC_ARTIFACT_MISSING,
	STATIC_ARTIFACT_RETIRED,
	STATIC_ARTIFACT_FOUND,
};

bool StaticArtifacts_Start(StaticArtifacts* artifacts, sqlite3* db, const char* xid);
void StaticArtifacts_Stop(StaticArtifacts* artifacts);
char* StaticArtifacts_Url(const StaticArtifacts* artifacts, const char* relativePath);
enum StaticArtifactResult StaticArtifacts_Find(StaticArtifacts* artifacts, const char* relativePath, StaticArtifact* row);
/* Store is called inside the caller's private DB write transaction. */
bool StaticArtifacts_Store(StaticArtifacts* artifacts, const StaticArtifactInput* input, int64* id);
/* Backfill a file for an existing artifact without editing its URL, identifier
 * or history. Joins the caller's transaction. */
bool StaticArtifacts_Backfill(StaticArtifacts* artifacts, int64 artifactId, const char* html, size_t size, bool restricted);
bool StaticArtifacts_Invalidate(StaticArtifacts* artifacts, int64 targetId, bool remove);
bool StaticArtifacts_Respond(StaticArtifacts* artifacts, const char* relativePath, XS_RequestObject req, XS_ResponseObject resp);
bool StaticArtifacts_Prune(StaticArtifacts* artifacts, int limit, int* removed);

#endif
