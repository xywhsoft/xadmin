#ifndef XADMIN_NATIVE_CONTENT_PACK_H
#define XADMIN_NATIVE_CONTENT_PACK_H

#include "xs_plugin.h"
#include <sqlite3.h>
#include <string.h>

/* xsReqQueryValue returns bytes copied. Reserve a byte past the 31-byte
 * input range so a truncated prefix can never select a different row. */
static inline int64 Content_QueryInteger(XS_RequestObject req, const char* key, int64 fallback, unsigned flags)
{
	char text[33];
	int n = xsReqQueryValue(req, key, text, sizeof(text));
	int64 value;
	return n > 0 && n < (int)sizeof(text) - 1 &&
		xrtIntParse(xrtStrViewN(text, (size_t)n), 10, flags, &value) ? value : fallback;
}

/* A complete parameter or NULL on allocation failure. Free non-local results with xrtFree. */
char* Core_QueryText(XS_RequestObject req, const char* key, char* local, size_t size);

/* Borrowed until SQLite invalidates the column. */
xstrview Core_TextView(sqlite3_stmt* stmt, int column);
bool Core_ReadText(xvalue* object, const char* key, sqlite3_stmt* stmt, int column);

/* Keep the empty default for absent text. Never pass a partial string to a C-string field. */
static inline const char* Content_FormText(const xvalue* form, const char* key)
{
	xstrview text;
	if (!xrtValueGetString(xrtValueObjectGet(form, xrtStrView(key)), &text)) return "";
	return memchr(text.Data, 0, text.Size) || !xrtUtf8Valid(text, NULL) ? NULL : text.Data;
}

static inline int64 Core_QueryInteger(XS_RequestObject req, const char* key, int64 fallback)
{
	return Content_QueryInteger(req, key, fallback, 0);
}

static inline int64 Pack_Query(XS_RequestObject req, const char* key, int64 fallback)
{
	return Content_QueryInteger(req, key, fallback, XNUMBER_PARSE_SPACE);
}

typedef enum ContentMutationKind {
	CONTENT_SAVE_ITEM,
	CONTENT_REMOVE_ITEM
} ContentMutationKind;

typedef enum ContentMutationOrigin {
	CONTENT_MUTATION_INTERACTIVE,
	CONTENT_MUTATION_IMPORT,
	CONTENT_MUTATION_RESTORE,
	CONTENT_MUTATION_WORKFLOW
} ContentMutationOrigin;

typedef struct ContentStateWrite {
	sqlite3_stmt* statement;
	const char* field;
} ContentStateWrite;

typedef struct ContentFieldInfo {
	const char* name;
	const char* title;
	const char* type;
} ContentFieldInfo;

/* Input data, request and session are borrowed for the synchronous operation.
 * For a save, a zero id creates the row. On success id contains the stored id. */
typedef struct ContentMutation {
	ContentMutationKind kind;
	int64 id;
	const xvalue* data;
	bool draft;
	int64 status;
	int64 categoryId;
	XS_RequestObject request;
	xvalue* session;
	bool created;
	xtime time; /* Gregorian UTC milliseconds, in the same domain as xrtNow(). */
	const xvalue* before;
	const xvalue* after;
	const ContentFieldInfo* fields;
	size_t fieldCount;
	bool becamePublic;
	const char* error;
	xvalue* preparedData;
	ContentMutationOrigin origin;
	/* Internal to Content_ApplyStateMutation. Visible to callbacks so they
	 * can skip work on unchanged model fields. */
	const ContentStateWrite* stateWrite;
	int64 stateTimestamp;
} ContentMutation;

/* Call from a serialized plugin request or job, on an idle connection.
 * Mutation callbacks can write their own tables on the same connection. */
bool Content_ApplyMutation(ContentMutation* mutation);
bool Content_MutationAllowed(const ContentMutation* mutation);
int64 Content_InputStatus(const xvalue* data);

/* Successful rows are committed with the caller's own job writes. A failed
 * row leaves the batch usable unless an SQL error ended the outer transaction.
 * Request and session pointers stay borrowed until the batch finishes. */
typedef struct ContentMutationBatch {
	bool active, failed;
	size_t count, capacity;
	ContentMutation* events;
} ContentMutationBatch;

bool Content_BeginMutationBatch(ContentMutationBatch* batch, size_t capacity);
bool Content_ApplyBatchMutation(ContentMutationBatch* batch, ContentMutation* mutation);
bool Content_EndMutationBatch(ContentMutationBatch* batch, bool commit);
/* Prepare once on startup and finalize on stop. The optional field receives
 * a native timestamp; a zero value leaves it unchanged. Only the state
 * columns and this field are updated. Run within a caller-owned batch. */
bool Content_PrepareStateWrite(ContentStateWrite* update, const char* timestampField);
bool Content_ApplyStateMutation(ContentMutationBatch* batch, ContentMutation* mutation,
	const ContentStateWrite* update, int64 timestamp);
bool Content_PrepareMutationPreview(sqlite3_stmt** stmt);
/* Bind the same fields and defaults as a write and return the typed data. */
xvalue* Content_PreviewMutation(sqlite3_stmt* stmt, ContentMutation* mutation);
/* In a prepareWrite callback, clone the borrowed input only when it must be edited. */
xvalue* Content_EditMutationData(ContentMutation* mutation);
const char* const* Content_ModelFieldNames(void);
const char* Content_ModelMetadata(void);
const char* Content_ModelTitleField(void);
/* Available on plans that enable write snapshots. Returns an owned model
 * row with typed data, without package projections or formatted times. */
xvalue* Content_ReadModelItem(int64 id, int* status);

/* Register under the model group without narrowing its row ID. */
int Content_RegisterPackMenu(XAdminPluginHandle handle, const XAdminMenuDecl* menu);
/* Legacy packs receive -1 if the group is outside the int range. */
int Content_PackMenuParent(void);
bool Content_PackHasPermission(xvalue* session, const char* permission);

/* Jobs are registered during start and queued inside the producer transaction.
 * The owned type/handlers must live for the image's lifetime. The payload
 * is borrowed during the call, which returns NULL or a stable error string. */
typedef const char* (*ContentJobProc)(int64 target, const char* payload);
typedef bool (*ContentJobAuthorize)(xvalue* session);
bool Content_RegisterJob(const char* type, ContentJobProc run, ContentJobAuthorize authorize);
int64 Content_EnqueueJob(const char* type, const char* target, int64 targetId, const char* dedupe, const char* payload);

int Content_PublicStatus(void);
bool Content_HasDetailPage(void);
bool Content_ReviewerAvailable(int64 id);
const char* Content_SiteTitle(void);
const char* Content_PluginDataPath(void);
bool Content_HasCategory(void);
typedef enum ContentModelStorage {
	CONTENT_VALUE_TEXT, CONTENT_VALUE_INTEGER, CONTENT_VALUE_BOOLEAN, CONTENT_VALUE_REAL, CONTENT_VALUE_JSON
} ContentModelStorage;

typedef struct ContentModelColumn {
	const char* name;
	const char* column;
	const char* role;
	bool publicField;
	bool searchable;
	bool text;
	const char* searchExpression;
	ContentModelStorage storage;
} ContentModelColumn;

const ContentModelColumn* Content_ModelColumns(void);
/* Model-to-column lookup for package statements prepared at startup. */
const char* Content_PublicTextColumn(const char* field);

/* Public reads borrow the request and session. NULL gives an anonymous reader. */
bool Content_CanReadPublic(int64 id, XS_RequestObject request, xvalue* session);
bool Content_PublicCountsHidden(void);
xvalue* Content_ReadPublicDetail(int64 id, XS_RequestObject request, xvalue* session, int* status);
xvalue* Content_ReadPublicDetailKey(const char* key, XS_RequestObject request, xvalue* session, int* status);
const char* Content_DetailKeyColumn(void);
void Content_RenderDetailKey(const char* key, XS_RequestObject request, XS_ResponseObject response, xvalue* session);
xvalue* Content_ReadPublicCategory(int64 category, int64 limit, XS_RequestObject request, xvalue* session);

/* The generated SQL binds a reader with this SQLite pointer type. */
#define CONTENT_PUBLIC_READER_TYPE "xadmin.content.public_reader"

typedef struct ContentPublicQuery {
	sqlite3_stmt* statement;
	int readerIndex;
} ContentPublicQuery;

/* Prepare during startup. The prefix ends before the public WHERE clause on
 * unaliased content_item. This can be a SELECT nested in a package statement.
 * Use named bind parameters. Apply limits after visibility in the suffix. */
bool Content_PreparePublicQuery(ContentPublicQuery* query, const char* prefix, const char* suffix);
/* Compose a public predicate in package-owned nested queries at startup. */
const char* Content_PublicWhere(void);
bool Content_PrepareReaderQuery(ContentPublicQuery* query, const char* sql);
/* Use the model's public list projection with a package-owned join and filter. */
bool Content_PreparePublicContentQuery(ContentPublicQuery* query, const char* join, const char* suffix);
bool Content_CollectPublicItems(sqlite3_stmt* stmt, void* rows);
/* Select the public list fields plus package-owned columns. The FROM clause
 * may drive the query from a ranked relation. Only restricted callers can
 * use a statement prepared with enforceAccess=false. */
bool Content_PreparePublishedProjection(ContentPublicQuery* query, const char* columns, const char* from,
	const char* suffix, bool enforceAccess);
xvalue* Content_ReadPublicItem(sqlite3_stmt* stmt);
bool Content_PrepareAdminPublishedItems(sqlite3_stmt** stmt, const char* suffix);
xvalue* Content_ReadAdminItem(sqlite3_stmt* stmt);
/* The ranked query selects id, score and updated. The core applies visibility
 * before pagination and projects the complete rows for the selected page. */
bool Content_PrepareRankedItems(ContentPublicQuery* query, const char* ranked, const char* filter,
	const char* columns, const char* joins, bool admin);
void Content_ReplyStandardList(XS_RequestObject req, XS_ResponseObject resp, xvalue* session, bool admin);
/* Calls read once while the reader is alive. Always resets the statement. */
bool Content_RunPublicQuery(ContentPublicQuery* query, XS_RequestObject request, xvalue* session,
	bool (*read)(sqlite3_stmt*, void*), void* data);

/* Available for plans with completedTasks enabled. Returns zero on failure.
 * The task insert joins the current transaction on the plugin connection. */
int64 Content_RecordCompletedTask(const char* type, const char* target, int64 targetId,
	const char* payload, const char* result);
int64 Content_RecordTaskResult(const char* type, const char* target, int64 targetId,
	const char* payload, const char* result, const char* error);

#endif
