#ifndef XADMIN_NATIVE_VIEW_STAT_INTERNAL_H
#define XADMIN_NATIVE_VIEW_STAT_INTERNAL_H

#include "view.h"
#include "pack_http.h"

enum ViewStatement { VIEW_VISITOR, VIEW_LOG, VIEW_ADD, VIEW_ADD_DAY, VIEW_READ, VIEW_COUNTERS, VIEW_LOGS,
	VIEW_CONTENT_LOGS, VIEW_DAYS, VIEW_TOTALS, VIEW_LOG_TOTALS, VIEW_FOLD_DAYS, VIEW_REMOVE_OLD_DAYS,
	VIEW_CLEAN_LOGS, VIEW_STMT_COUNT };

typedef struct ViewState {
	sqlite3* db;
	sqlite3_stmt* stmt[VIEW_STMT_COUNT];
	ContentPublicQuery rank;
	char* api;
	char* visitorStorageKey;
	int maxRank, maxAdmin, maxBody, windowSeconds, rankLimitIndex;
	bool log, rankEnabled, trackGuest;
} ViewState;

extern ViewState Views;
extern const char ViewWorkbench[];

bool View_FoldDays(int* processed);

#endif
