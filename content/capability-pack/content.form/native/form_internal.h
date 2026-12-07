#ifndef XADMIN_CONTENT_FORM_INTERNAL_H
#define XADMIN_CONTENT_FORM_INTERNAL_H

#include "form.h"
#include "pack_http.h"

typedef enum FormStatement {
	FORM_LOOKUP_ID, FORM_LOOKUP_KEY, FORM_SCHEMA, FORM_RATE, FORM_SUBMIT,
	FORM_DEFINITION_ROWS, FORM_INSERT, FORM_UPDATE, FORM_DELETE, FORM_BIND_CONTENT,
	FORM_PROCESS, FORM_SUBMISSION_TOTALS, FORM_SUBMISSION_STATUS_STATS, FORM_SUBMISSION_FORM_STATS,
	FORM_NOTIFY, FORM_NOTIFICATION_STATUS, FORM_NOTIFICATION_SOURCE, FORM_NOTIFICATION_REPLAY,
	FORM_NOTIFICATION_TOTALS, FORM_NOTIFICATION_EVENT_STATS, FORM_STATEMENT_COUNT
} FormStatement;

typedef struct FormConfig {
	int ipWindow, ipLimit, minSeconds, requestBytes, submissionBytes;
	int maxFields, listLimit, exportLimit, eventLimit;
} FormConfig;

typedef struct FormFilter {
	int64 formId, contentId, status;
	char event[96];
} FormFilter;

typedef struct FormSchema FormSchema;

extern sqlite3* FormDb;
extern FormConfig FormOptions;
extern sqlite3_stmt* FormSql[FORM_STATEMENT_COUNT];

bool Form_IsBlank(const char* text);
xvalue* Form_ReadBody(XS_RequestObject req, XS_ResponseObject resp);
bool Form_Audit(const char* target, int64 id, const char* action, const char* summary,
	const char* detail, XS_RequestObject req, xvalue* session);
sqlite3_stmt* Form_ListQuery(bool notifications, const FormFilter* filter, int limit);
bool Form_ReadTimeStats(sqlite3_stmt* stmt, xvalue* rows, const char* const* names, size_t count, unsigned textColumns);

FormSchema* Form_CompileSchema(const char* json, size_t bytes, bool strict, char** error);
void Form_FreeSchema(FormSchema* schema);
FormSchema* Form_GetSchema(int64 id, int64 version);
void Form_ClearSchemas(void);
int Form_MaxBytes(const FormSchema* schema);
char* Form_CheckData(FormSchema* schema, const xvalue* data, bool* ok);

/* The caller owns the transaction and any string supplied to these functions. */
bool Form_RateAllowed(const char* ip, int64 now, bool* allowed);
int64 Form_InsertSubmission(int64 form, int64 content, const char* data, const char* ip, int64 now);
bool Form_Deliver(int64 submission, int64 form, int64 content, const char* event,
	const char* title, const char* body, int64 now);

#endif
