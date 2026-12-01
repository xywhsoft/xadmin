#ifndef XADMIN_CONTENT_REVISION_INTERNAL_H
#define XADMIN_CONTENT_REVISION_INTERNAL_H

#include "revision.h"
#include "pack_http.h"

typedef enum RevisionQuery {
	REVISION_INSERT, REVISION_PRUNE, REVISION_DETAIL, REVISION_PREVIOUS, REVISION_TOTALS,
	REVISION_ACTIONS, REVISION_STATUSES, REVISION_CONTENT_LABEL, REVISION_CATEGORY_LABEL, REVISION_QUERY_COUNT
} RevisionQuery;

typedef struct RevisionState {
	sqlite3* db;
	sqlite3_stmt* sql[REVISION_QUERY_COUNT];
	sqlite3_stmt* lists[8];
	int keep, listMax, requestMax;
} RevisionState;

extern RevisionState Revision;

bool Revision_PrepareDiff(void);
void Revision_FreeDiff(void);
xvalue* Revision_Compare(const xvalue* before, const xvalue* after);
bool Revision_ReadSummary(xvalue* row, sqlite3_stmt* stmt);
xvalue* Revision_Load(int64 id);
int64 Revision_Previous(const xvalue* target);

#endif
