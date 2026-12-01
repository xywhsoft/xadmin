#ifndef XADMIN_NATIVE_SLUG_INTERNAL_H
#define XADMIN_NATIVE_SLUG_INTERNAL_H

#include "slug.h"
#include "pack_http.h"

#define SLUG_BUFFER 512

enum SlugStatement {
	SLUG_ITEM_KEY, SLUG_CONFLICT, SLUG_RECORD_HISTORY, SLUG_HISTORY_ROWS, SLUG_REPAIR_ROWS, SLUG_REPAIR_KEY, SLUG_STATEMENT_COUNT
};

typedef struct SlugState {
	sqlite3* db;
	sqlite3_stmt* stmt[SLUG_STATEMENT_COUNT];
	ContentPublicQuery resolve;
	int lookupParameter;
	const char* xid;
	char* prefixOption;
	char* prefix;
	char* previous;
	bool pretty;
	int maxHistory;
	int maxRepair;
	int maxBody;
} SlugState;

extern SlugState Slug;
extern const char SlugWorkbench[];

bool Slug_Conflict(const char* key, int64 excludedId, int64* conflictId);
bool Slug_RecordHistory(int64 id, const char* previous, const char* current);
bool Slug_AddRouteProvider(void);
const char* Slug_Warning(const char* slug);
void Slug_ResolveAlias(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

#endif
