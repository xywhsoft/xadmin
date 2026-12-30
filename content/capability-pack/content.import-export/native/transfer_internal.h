#ifndef XADMIN_CONTENT_TRANSFER_INTERNAL_H
#define XADMIN_CONTENT_TRANSFER_INTERNAL_H

#include "transfer.h"
#include "pack_http.h"

typedef enum TransferQuery {
	TRANSFER_CONTENT_EXISTS, TRANSFER_CONTENT_COUNT, TRANSFER_IMPORT_SAVE, TRANSFER_EXPORT_SAVE,
	TRANSFER_IMPORT_LIST, TRANSFER_IMPORT_FILTER, TRANSFER_EXPORT_LIST, TRANSFER_EXPORT_FILTER,
	TRANSFER_IMPORT_REPORT, TRANSFER_EXPORT_RESULT, TRANSFER_IMPORT_TOTALS, TRANSFER_EXPORT_TOTALS,
	TRANSFER_IMPORT_STATUSES, TRANSFER_EXPORT_STATUSES, TRANSFER_IMPORT_FAILURES,
	TRANSFER_STAGE_REPORT, TRANSFER_STAGE_SAVE, TRANSFER_STAGE_RESULT, TRANSFER_QUERY_COUNT
} TransferQuery;

typedef struct TransferSelection {
	xvalue* plan;
	unsigned char* selected;
} TransferSelection;

typedef struct TransferPage {
	int limit;
	int64 offset, total;
	bool defaultCapped;
} TransferPage;

extern sqlite3* TransferDb;
extern sqlite3_stmt* TransferSql[TRANSFER_QUERY_COUNT];
extern sqlite3_stmt* TransferPreviewSql;
extern int TransferMaxBatch, TransferMaxExport, TransferMaxJobs, TransferMaxRequest;

bool Transfer_StartFields(void);
void Transfer_StopFields(void);
bool Transfer_SelectFields(TransferSelection* selection, const xvalue* fields);
void Transfer_FreeSelection(TransferSelection* selection);
xvalue* Transfer_ImportFields(const TransferSelection* selection, const xvalue* row);
xvalue* Transfer_ExportFields(const TransferSelection* selection, TransferPage* page);

bool Transfer_Blank(const char* text);

static inline const char* Transfer_Option(const xvalue* body, const char* key, const char* fallback)
{
	const xvalue* field = ValueGet(body, key);
	xstrview value;
	if (!field) return fallback;
	if (!xrtValueGetString(field, &value) || memchr(value.Data, 0, value.Size)) return NULL;
	return Transfer_Blank(value.Data) ? fallback : value.Data;
}

xvalue* Transfer_Body(XS_RequestObject req, XS_ResponseObject resp);
int64 Transfer_SaveImport(const char* name, const char* status, int total, int good, int failed,
	const char* report, const xvalue* session);
bool Transfer_Audit(const char* target, int64 id, const char* action, const char* subject, const char* details,
	XS_RequestObject req, xvalue* session);
bool Transfer_MigrateStages(XAdminPluginHandle handle);
void Transfer_StopStages(void);
void Transfer_SendDownload(XS_ResponseObject resp, const char* prefix, int64 id, const void* bytes, size_t size);

#endif
