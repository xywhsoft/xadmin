#ifndef XADMIN_NATIVE_CATEGORY_INTERNAL_H
#define XADMIN_NATIVE_CATEGORY_INTERNAL_H

#include "category.h"
#include "value_util.h"

enum CategoryStatement {
	CAT_ADMIN_LIST, CAT_ADMIN_GET, CAT_PUBLIC_LIST, CAT_PUBLIC_GET, CAT_PUBLIC_SLUG, CAT_NAV,
	CAT_NODE, CAT_DESCENDANT_LEVEL, CAT_DESCENDANT_MOVE,
	CAT_INSERT, CAT_UPDATE, CAT_SORT, CAT_MOVE, CAT_DELETE,
	CAT_BIND_RETIRE, CAT_BIND_INSERT, CAT_BIND_STATS, CAT_BIND_MISSING, CAT_BIND_MISMATCH,
	CAT_BIND_SYNC_MIRROR, CAT_BIND_BACKFILL, CAT_STATEMENT_COUNT
};

typedef struct CategoryState {
	sqlite3* db;
	sqlite3_stmt* stmt[CAT_STATEMENT_COUNT];
	int64 maxDepth;
	int64 maxPublicContents;
	int64 maxAdminRows;
	int64 maxPublicRows;
	int64 maxSortRows;
	int64 maxBody;
	int64 maxSamples;
} CategoryState;

extern CategoryState Category;

static inline bool Category_Text(sqlite3_stmt* stmt, int index, const char* value)
{
	return sqlite3_bind_text(stmt, index, value ? value : "", -1, SQLITE_STATIC) == SQLITE_OK;
}

static inline bool Category_Int(sqlite3_stmt* stmt, int index, int64 value)
{
	return sqlite3_bind_int64(stmt, index, value) == SQLITE_OK;
}

static inline void Category_Reset(sqlite3_stmt* stmt)
{
	sqlite3_reset(stmt);
	sqlite3_clear_bindings(stmt);
}

static inline bool Category_Exec(const char* sql)
{
	return sqlite3_exec(Category.db, sql, NULL, NULL, NULL) == SQLITE_OK;
}

bool Category_Method(XS_RequestObject req, XS_ResponseObject resp, int method);
int64 Category_QueryInt(XS_RequestObject req, const char* key);
xvalue* Category_Body(XS_RequestObject req, XS_ResponseObject resp);
void Category_Reply(XS_ResponseObject resp, int status, const char* error, xvalue* result);
xvalue* Category_GetAdminRow(int64 id);
bool Category_Audit(const char* action, int64 id, const char* summary, XS_RequestObject req, xvalue* session);

#endif
