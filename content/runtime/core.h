#ifndef XADMIN_CONTENT_CORE_H
#define XADMIN_CONTENT_CORE_H

#include <sqlite3.h>
#include <float.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include "xs_plugin.h"
#include "value_util.h"
#include "xadmin/content_time.h"

enum ContentProjection { CONTENT_PROJECT_ADMIN, CONTENT_PROJECT_DETAIL, CONTENT_PROJECT_LIST, CONTENT_PROJECT_MODEL };

typedef struct ContentColumnMigration {
	const char* column;
	const char* affinity;
	const char* addSql;
	const char* backfillSql;
	const char* priorColumn;
	const char* importPriorSql;
} ContentColumnMigration;

typedef struct ContentPackMigration {
	const char* package;
	int64 version;
	const char* digest;
	const char* sql;
} ContentPackMigration;

static bool Core_Exec(sqlite3* db, const char* sql)
{
	return sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK;
}

static bool Core_MigrateColumns(sqlite3* db, const ContentColumnMigration* columns, bool legacyWasActive)
{
	for (; columns->column; columns++) {
		const char* affinity = NULL;
		int rc = sqlite3_table_column_metadata(db, NULL, "content_item", columns->column,
			&affinity, NULL, NULL, NULL, NULL);
		if (rc == SQLITE_OK) {
			if (!affinity || !xrtStrCaseEqual(xrtStrView(affinity), xrtStrView(columns->affinity))) {
				printf("[content] column %s has type %s; expected %s\n", columns->column,
					affinity ? affinity : "(none)", columns->affinity);
				return false;
			}
		} else if (!Core_Exec(db, columns->addSql)) return false;
		if ((rc != SQLITE_OK || legacyWasActive) && columns->backfillSql &&
			!Core_Exec(db, columns->backfillSql)) return false;
		if ((rc != SQLITE_OK || legacyWasActive) && columns->priorColumn &&
			sqlite3_table_column_metadata(db, NULL, "content_item", columns->priorColumn, NULL, NULL, NULL, NULL, NULL) == SQLITE_OK &&
			!Core_Exec(db, columns->importPriorSql)) return false;
	}
	return true;
}

static int Core_MigrationAction(void* context, int action, const char* first,
	const char* second, const char* schema, const char* trigger)
{
	(void)context; (void)first; (void)second; (void)schema; (void)trigger;
	return action == SQLITE_TRANSACTION || action == SQLITE_SAVEPOINT ||
		action == SQLITE_ATTACH || action == SQLITE_DETACH ? SQLITE_DENY : SQLITE_OK;
}

static bool Core_MigratePacks(sqlite3* db, const ContentPackMigration* migration)
{
	if (!migration) return true;
	if (!Core_Exec(db, "CREATE TABLE IF NOT EXISTS content_pack_migration("
		"pack_id TEXT NOT NULL,version INTEGER NOT NULL,digest TEXT NOT NULL,PRIMARY KEY(pack_id,version))")) return false;
	sqlite3_stmt* find = NULL, *record = NULL;
	bool ok = sqlite3_prepare_v2(db, "SELECT digest FROM content_pack_migration WHERE pack_id=?1 AND version=?2", -1, &find, NULL) == SQLITE_OK &&
		sqlite3_prepare_v2(db, "INSERT INTO content_pack_migration(pack_id,version,digest) VALUES(?1,?2,?3)", -1, &record, NULL) == SQLITE_OK;
	for (; ok && migration->package; migration++) {
		int rc = SQLITE_ERROR;
		if (sqlite3_bind_text(find, 1, migration->package, -1, SQLITE_STATIC) == SQLITE_OK &&
			sqlite3_bind_int64(find, 2, migration->version) == SQLITE_OK) rc = sqlite3_step(find);
		const char* stored = rc == SQLITE_ROW ? (const char*)sqlite3_column_text(find, 0) : NULL;
		ok = rc == SQLITE_DONE || (stored && !strcmp(stored, migration->digest));
		sqlite3_reset(find);
		if (ok && rc == SQLITE_DONE) {
			ok = sqlite3_set_authorizer(db, Core_MigrationAction, NULL) == SQLITE_OK && Core_Exec(db, migration->sql);
			if (sqlite3_set_authorizer(db, NULL, NULL) != SQLITE_OK) ok = false;
			ok = ok && sqlite3_bind_text(record, 1, migration->package, -1, SQLITE_STATIC) == SQLITE_OK &&
				sqlite3_bind_int64(record, 2, migration->version) == SQLITE_OK &&
				sqlite3_bind_text(record, 3, migration->digest, -1, SQLITE_STATIC) == SQLITE_OK &&
				sqlite3_step(record) == SQLITE_DONE && sqlite3_changes(db) == 1;
			sqlite3_reset(record);
		}
		if (!ok) printf("[content] package migration failed: %s/%lld\n", migration->package, (long long)migration->version);
	}
	sqlite3_finalize(find);
	sqlite3_finalize(record);
	return ok;
}

static bool Core_Migrate(sqlite3* db, const ContentColumnMigration* columns, const ContentPackMigration* packs, int publishStatus)
{
	bool ok = Core_Exec(db,
		"CREATE TABLE IF NOT EXISTS content_item("
		"id INTEGER PRIMARY KEY AUTOINCREMENT,title TEXT NOT NULL DEFAULT '',"
		"status INTEGER NOT NULL DEFAULT 0,payload_json TEXT NOT NULL DEFAULT '{}',"
		"category_id INTEGER NOT NULL DEFAULT 0,is_draft INTEGER NOT NULL DEFAULT 0,"
		"create_time INTEGER NOT NULL,update_time INTEGER NOT NULL DEFAULT 0,delete_time INTEGER NOT NULL DEFAULT 0,"
		"publish_time INTEGER NOT NULL DEFAULT 0);"
		"CREATE INDEX IF NOT EXISTS idx_cms_active_order ON content_item(update_time DESC,id DESC,is_draft,status) WHERE delete_time=0;"
		"DROP INDEX IF EXISTS idx_cms_active_update;"
		"CREATE INDEX IF NOT EXISTS idx_cms_public_update ON content_item(update_time DESC,id DESC) WHERE delete_time=0 AND is_draft=0;"
		"CREATE TABLE IF NOT EXISTS content_core_state(native_active INTEGER NOT NULL);"
		"INSERT INTO content_core_state SELECT 0 WHERE NOT EXISTS(SELECT 1 FROM content_core_state);");
	sqlite3_stmt* state = NULL;
	ok = ok && sqlite3_prepare_v2(db, "SELECT native_active FROM content_core_state", -1, &state, NULL) == SQLITE_OK &&
		sqlite3_step(state) == SQLITE_ROW;
	bool legacyWasActive = ok && sqlite3_column_int(state, 0) == 0;
	sqlite3_finalize(state);
	if (ok && sqlite3_table_column_metadata(db, NULL, "content_item", "publish_time", NULL, NULL, NULL, NULL, NULL) != SQLITE_OK)
		ok = Core_Exec(db, "ALTER TABLE content_item ADD COLUMN publish_time INTEGER NOT NULL DEFAULT 0");
	ok = ok && XAdmin_MigrateContentTimesToXrt(db);
	if (ok && legacyWasActive) ok = XAdmin_BackfillContentPublishTimes(db, publishStatus);
	return ok && Core_MigrateColumns(db, columns, legacyWasActive) && Core_MigratePacks(db, packs) &&
		(!legacyWasActive || Core_Exec(db, "UPDATE content_core_state SET native_active=1"));
}

static bool Core_Prepare(sqlite3* db, sqlite3_stmt** statement, const char* sql)
{
	return sqlite3_prepare_v3(db, sql, -1, SQLITE_PREPARE_PERSISTENT, statement, NULL) == SQLITE_OK;
}

static void Core_Reset(sqlite3_stmt* statement)
{
	sqlite3_reset(statement);
	sqlite3_clear_bindings(statement);
}

static bool Core_ParseInteger(const char* text, int64* out)
{
	return text && xrtIntParse(xrtStrView(text), 10, 0, out);
}

static bool Core_HasValue(const xvalue* value)
{
	if (!value || xrtValueType(value) == XVALUE_NULL) return false;
	if (xrtValueType(value) == XVALUE_ARRAY) return ValueCount(value) != 0;
	const char* text = ValueTextOf(value);
	if (!text) return true;
	while (*text && (unsigned char)*text <= ' ') text++;
	return *text != '\0';
}

/* The SDK reports bytes copied, so retry a full buffer before comparing text.
 * Only long parameters need owned storage. */
char* Core_QueryText(XS_RequestObject req, const char* key, char* local, size_t size)
{
	if (xsReqQueryValue(req, key, local, size) < (int)size - 1) return local;
	while (size <= INT_MAX / 2) {
		size *= 2;
		char* text = xrtMalloc(size);
		if (!text) break;
		int n = xsReqQueryValue(req, key, text, size);
		if (n >= 0 && n < (int)size - 1) return text;
		xrtFree(text);
		if (n < 0) break;
	}
	return NULL;
}

static bool Core_BindFilter(sqlite3_stmt* stmt, int index, XS_RequestObject req, const char* key, bool boolean)
{
	char local[161];
	char* text = Core_QueryText(req, key, local, sizeof(local));
	if (!text) return false;
	const char* value = text;
	if (boolean && !strcmp(text, "true")) value = "1";
	if (boolean && !strcmp(text, "false")) value = "0";
	bool ok = sqlite3_bind_text(stmt, index, value, -1, SQLITE_TRANSIENT) == SQLITE_OK;
	if (text != local) xrtFree(text);
	return ok;
}

xstrview Core_TextView(sqlite3_stmt* stmt, int column)
{
	const char* text = (const char*)sqlite3_column_text(stmt, column);
	return text ? xrtStrViewN(text, (size_t)sqlite3_column_bytes(stmt, column)) : (xstrview){0};
}

bool Core_ReadText(xvalue* object, const char* key, sqlite3_stmt* stmt, int column)
{
	xstrview text = Core_TextView(stmt, column);
	if (text.Data) return ValueSetOwn(object, key, xrtValueString(text));
	return sqlite3_column_type(stmt, column) == SQLITE_NULL && ValueSetOwn(object, key, xrtValueNull());
}

static bool Core_ReadJson(xvalue* object, const char* key, sqlite3_stmt* stmt, int column)
{
	const char* text = (const char*)sqlite3_column_text(stmt, column);
	xvalue* value = text ? xrtJsonParse(xrtStrViewN(text, (size_t)sqlite3_column_bytes(stmt, column))) : xrtValueNull();
	return value && ValueSetOwn(object, key, value);
}

static bool Core_ReadObjectKeys(xvalue* item, sqlite3_stmt* stmt, int index, const char* const* keys, size_t count)
{
	const char* text = (const char*)sqlite3_column_text(stmt, index);
	xvalue* value = text ? xrtJsonParse(xrtStrViewN(text, (size_t)sqlite3_column_bytes(stmt, index))) : NULL;
	bool ok = xrtValueType(value) == XVALUE_OBJECT;
	for (size_t i = 0; ok && i < count; i++) {
		const xvalue* field = ValueGet(value, keys[i]);
		ok = field && ValueSetRef(item, keys[i], field);
	}
	xrtValueRelease(value);
	return ok;
}

static bool Core_ReadInteger(xvalue* object, const char* key, sqlite3_stmt* stmt, int column)
{
	return sqlite3_column_type(stmt, column) == SQLITE_NULL ? ValueSetOwn(object, key, xrtValueNull()) :
		ValueSetInt(object, key, sqlite3_column_int64(stmt, column));
}

static bool Core_ReadReal(xvalue* object, const char* key, sqlite3_stmt* stmt, int column)
{
	return sqlite3_column_type(stmt, column) == SQLITE_NULL ? ValueSetOwn(object, key, xrtValueNull()) :
		ValueSetFloat(object, key, sqlite3_column_double(stmt, column));
}

static bool Core_ReadBoolean(xvalue* object, const char* key, sqlite3_stmt* stmt, int column)
{
	return sqlite3_column_type(stmt, column) == SQLITE_NULL ? ValueSetOwn(object, key, xrtValueNull()) :
		ValueSetBool(object, key, sqlite3_column_int(stmt, column) != 0);
}

static bool Core_BindText(sqlite3_stmt* stmt, int index, const xvalue* value)
{
	xstrview text;
	if (!value || xrtValueType(value) == XVALUE_NULL) return sqlite3_bind_null(stmt, index) == SQLITE_OK;
	return xrtValueGetString(value, &text) && text.Size <= INT32_MAX &&
		sqlite3_bind_text(stmt, index, text.Data, (int)text.Size, SQLITE_TRANSIENT) == SQLITE_OK;
}

static bool Core_BindJson(sqlite3_stmt* stmt, int index, const xvalue* value)
{
	if (!value || xrtValueType(value) == XVALUE_NULL) return sqlite3_bind_null(stmt, index) == SQLITE_OK;
	size_t size = 0;
	char* text = xrtJsonStringify(value, false, &size);
	bool ok = text && size <= INT_MAX && sqlite3_bind_text(stmt, index, text, (int)size, SQLITE_TRANSIENT) == SQLITE_OK;
	xrtFree(text);
	return ok;
}

static bool Core_BindInteger(sqlite3_stmt* stmt, int index, const xvalue* value)
{
	int64 number;
	if (!value || xrtValueType(value) == XVALUE_NULL) return sqlite3_bind_null(stmt, index) == SQLITE_OK;
	return (xrtValueGetInt(value, &number) || Core_ParseInteger(ValueTextOf(value), &number)) &&
		sqlite3_bind_int64(stmt, index, number) == SQLITE_OK;
}

static bool Core_Real(const xvalue* value, double* out)
{
	double real;
	int64 integer;
	if (!xrtValueGetFloat(value, &real)) {
		const char* text;
		char* tail;
		if (xrtValueGetInt(value, &integer)) real = (double)integer;
		else if ((text = ValueTextOf(value)) && *text) {
			real = strtod(text, &tail);
			if (*tail) return false;
		} else return false;
	}
	*out = real;
	return real >= -DBL_MAX && real <= DBL_MAX;
}

static bool Core_BindReal(sqlite3_stmt* stmt, int index, const xvalue* value)
{
	if (!value || xrtValueType(value) == XVALUE_NULL) return sqlite3_bind_null(stmt, index) == SQLITE_OK;
	double real;
	return Core_Real(value, &real) && sqlite3_bind_double(stmt, index, real) == SQLITE_OK;
}

typedef struct CoreFieldValidation {
	const char* field;
	const char* error;
	const char* pattern;
	const char* defaultJson;
	bool arrayOnly, hasMin, hasMax;
	int64 minLength, maxLength, minItems, maxItems;
	double min, max;
	xregexmatcher* matcher;
	xvalue* defaultValue;
} CoreFieldValidation;

static bool Core_MatchesField(const CoreFieldValidation* rule, const xvalue* value)
{
	if (!value || xrtValueType(value) == XVALUE_NULL) return true;
	if (rule->arrayOnly || rule->minItems >= 0 || rule->maxItems >= 0) {
		if (xrtValueType(value) != XVALUE_ARRAY) return false;
		size_t count = ValueCount(value);
		if ((rule->minItems >= 0 && count < (size_t)rule->minItems) ||
			(rule->maxItems >= 0 && count > (size_t)rule->maxItems)) return false;
	}
	if (rule->minLength >= 0 || rule->maxLength >= 0 || rule->matcher) {
		xstrview text;
		if (!xrtValueGetString(value, &text)) return false;
		if (rule->minLength >= 0 || rule->maxLength >= 0) {
			size_t length = xrtUtf8Count(text);
			if ((rule->minLength >= 0 && length < (size_t)rule->minLength) ||
				(rule->maxLength >= 0 && length > (size_t)rule->maxLength)) return false;
		}
		if (rule->matcher) {
			xregexcapture match;
			if (xrtRegexMatcherFind(rule->matcher, text, 0) != XREGEX_MATCH ||
				!xrtRegexMatcherCapture(rule->matcher, 0, &match) || !match.Matched ||
				match.Span.Begin != 0 || match.Span.End != text.Size) return false;
		}
	}
	if (rule->hasMin || rule->hasMax) {
		double real;
		if (!Core_Real(value, &real) || (rule->hasMin && real < rule->min) || (rule->hasMax && real > rule->max)) return false;
	}
	return true;
}

static bool Core_InitFieldValidation(CoreFieldValidation* rule)
{
	for (; rule->field; rule++) {
		if (rule->pattern) {
			xregex* regex = xrtRegexCompile(xrtStrView(rule->pattern));
			rule->matcher = regex ? xrtRegexMatcherCreate(regex) : NULL;
			if (regex) xrtRegexRelease(regex);
			if (!rule->matcher) return false;
		}
		if (rule->defaultJson) {
			rule->defaultValue = xrtJsonParse(xrtStrView(rule->defaultJson));
			if (!rule->defaultValue || !Core_MatchesField(rule, rule->defaultValue)) return false;
		}
	}
	return true;
}

static void Core_FreeFieldValidation(CoreFieldValidation* rule)
{
	for (; rule->field; rule++) {
		if (rule->matcher) xrtRegexMatcherFree(rule->matcher);
		xrtValueRelease(rule->defaultValue);
		rule->matcher = NULL;
		rule->defaultValue = NULL;
	}
}

static const char* Core_CheckFields(CoreFieldValidation* rule, const xvalue* data)
{
	for (; rule->field; rule++) {
		const xvalue* value = ValueGet(data, rule->field);
		if (!Core_MatchesField(rule, value ? value : rule->defaultValue)) return rule->error;
	}
	return NULL;
}

static bool Core_BindBoolean(sqlite3_stmt* stmt, int index, const xvalue* value)
{
	bool enabled;
	int64 number;
	const char* text;
	if (!value || xrtValueType(value) == XVALUE_NULL) return sqlite3_bind_null(stmt, index) == SQLITE_OK;
	if (xrtValueGetBool(value, &enabled)) return sqlite3_bind_int(stmt, index, enabled) == SQLITE_OK;
	if (xrtValueGetInt(value, &number) || Core_ParseInteger(ValueTextOf(value), &number))
		return (number == 0 || number == 1) && sqlite3_bind_int(stmt, index, (int)number) == SQLITE_OK;
	text = ValueTextOf(value);
	return text && (!strcmp(text, "true") || !strcmp(text, "false")) &&
		sqlite3_bind_int(stmt, index, text[0] == 't') == SQLITE_OK;
}

static bool Core_SetDate(xvalue* object, const char* key, xtime time)
{
	char* text = time > 0 ? XrtTimeText(time, TIME_TEXT_DATETIME) : NULL;
	return ValueSetOwnedText(object, key, text);
}

static bool Core_SetRecordDates(xvalue* row, xtime created, xtime updated)
{
	return Core_SetDate(row, "createTimeText", created) &&
		(created == updated ? ValueSetRef(row, "updateTimeText", ValueGet(row, "createTimeText")) :
			Core_SetDate(row, "updateTimeText", updated));
}

static xvalue* Core_Result(const char* error)
{
	xvalue* value = ValueObject();
	if (value) {
		ValueSetBool(value, "result", !error);
		if (error) ValueSetText(value, "message", error);
	}
	return value;
}

static void Core_ReplyHeaders(XS_ResponseObject resp, int status, xvalue* result, const char* headers)
{
	size_t size = 0;
	char* text = result ? xrtJsonStringify(result, false, &size) : NULL;
	xsHttpReplyAuto(resp, text ? status : 500, headers,
		text ? text : "{\"result\":false}", text ? size : 0);
	xrtFree(text);
	xrtValueRelease(result);
}

static void Core_Reply(XS_ResponseObject resp, int status, xvalue* result)
{
	Core_ReplyHeaders(resp, status, result, "Content-Type: application/json; charset=utf-8\r\n");
}

static xvalue* Core_Body(XS_RequestObject req)
{
	size_t size = XAdmin_ReqBodyLen(req);
	const char* body = XAdmin_ReqBody(req);
	return body && size && size <= 1024 * 1024 ? xrtJsonParse(xrtStrViewN(body, size)) : NULL;
}

static const char* CORE_HTML = "Content-Type: text/html; charset=utf-8\r\n";

static void Core_RenderPage(XS_ResponseObject resp, xtemplate* page, const xvalue* data, const char* headers)
{
	xtemplaterenderconfig config;
	xstrbuf html;
	xrtTemplateRenderHtmlConfigInit(&config);
	config.Root = data;
	config.Current = data;
	xrtStrBufInit(&html);
	if (xrtTemplateRenderTo(page, &config, &html))
		xsHttpReplyAuto(resp, 200, headers, html.Data ? html.Data : "", html.Size);
	else xsHttpReplyAuto(resp, 500, headers, "Could not render content", 0);
	xrtStrBufFree(&html);
}

#endif
