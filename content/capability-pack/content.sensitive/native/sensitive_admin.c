#include "sensitive_internal.h"
#include "xadmin/content_retention.h"
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
#include "packs/content.audit-log/native/audit_log.h"
#endif

typedef struct SensitiveWordInput {
	const char* word;
	const char* scope;
	const char* group;
	const char* replacement;
	int64 level;
	bool enabled;
} SensitiveWordInput;

static const char* Sensitive_Option(const xvalue* owner, const char* key, const char* fallback)
{
	const char* text = ValueText(owner, key);
	return text && text[strspn(text, " \t\r\n")] ? text : fallback;
}

static const char* Sensitive_ReadWord(const xvalue* input, bool importing, SensitiveWordInput* word)
{
	bool object = xrtValueType(input) == XVALUE_OBJECT;
	xstrview text = {0};
	xrtValueGetString(object ? ValueGet(input, "word") : importing ? input : NULL, &text);
	const char* scope = Sensitive_Option(input, "scope", "content");
	const char* group = Sensitive_Option(input, "groupKey", Sensitive_Option(input, "group_key", "default"));
	const char* replacement = ValueText(input, "replacement");
	int64 level = ValueInt(input, "level");
	const xvalue* status = ValueGet(input, "status");
	*word = (SensitiveWordInput){.word = text.Data ? text.Data : "", .scope = scope, .group = group,
		.replacement = replacement ? replacement : importing ? "***" : "", .level = level > 0 ? level : 1,
		.enabled = object ? ValueIntOf(status) != 0 || ValueBoolOf(status) : importing};
	if (!text.Size || strlen(word->word) != text.Size || !word->word[strspn(word->word, " \t\r\n")]) return "word is required";
	if (Sensitive.maxWord && text.Size > (size_t)Sensitive.maxWord) {
		snprintf(Sensitive.error, sizeof(Sensitive.error), "word length must be <= %d", Sensitive.maxWord);
		return Sensitive.error;
	}
	return NULL;
}

static bool Sensitive_SaveRow(enum SensitiveStatement operation, const SensitiveWordInput* word, int64 id, int64 now)
{
	sqlite3_stmt* stmt = Sensitive.stmt[operation];
	return Pack_Done(stmt, Pack_BindText(stmt, 1, word->word) && Pack_BindInt(stmt, 2, word->level) &&
		Pack_BindText(stmt, 3, word->scope) && Pack_BindText(stmt, 4, word->group) && Pack_BindText(stmt, 5, word->replacement) &&
		Pack_BindInt(stmt, 6, word->enabled) && Pack_BindInt(stmt, 7, now) &&
		(operation != SENSITIVE_UPDATE || Pack_BindInt(stmt, 8, id))) && sqlite3_changes(Sensitive.db) == 1;
}

static bool Sensitive_Audit(const char* target, int64 id, const char* action, const char* summary, const char* details,
	XS_RequestObject req, xvalue* session)
{
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
	return AuditLog_Record(target, id, action, summary, details, req, session);
#else
	(void)target; (void)id; (void)action; (void)summary; (void)details; (void)req; (void)session;
	return true;
#endif
}

static bool Sensitive_DictionaryCommit(bool ok, bool changed)
{
	SensitiveDictionary* next = ok && changed ? Sensitive_BuildDictionary() : NULL;
	ok = Pack_Commit(Sensitive.db, ok && (!changed || next));
	if (ok && next) {
		SensitiveDictionary* previous = Sensitive.dictionary;
		Sensitive.dictionary = next;
		Sensitive.hitCount = 0;
		Sensitive_FreeDictionary(previous);
	} else Sensitive_FreeDictionary(next);
	return ok;
}

static xvalue* Sensitive_AdminBody(XS_RequestObject req, XS_ResponseObject resp)
{
	return Pack_Body(req, resp, Sensitive.maxBody, "sensitive request body is too large");
}

void Sensitive_SaveWord(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* body = Sensitive_AdminBody(req, resp);
	if (!body) return;
	int64 id = ValueInt(body, "id");
	bool update = id > 0;
	SensitiveWordInput word;
	const char* error = Sensitive_ReadWord(body, false, &word);
	xvalue* reply = ValueObject();
	if (!error && reply && Pack_Exec(Sensitive.db, "BEGIN IMMEDIATE")) {
		bool ok = Sensitive_SaveRow(update ? SENSITIVE_UPDATE : SENSITIVE_ADD, &word, id, xrtNow());
		if (ok && !update) id = sqlite3_last_insert_rowid(Sensitive.db);
		ok = ok && ValueSetInt(reply, "id", id) && Sensitive_Audit("sensitive_word", id,
			update ? "sensitive.update" : "sensitive.create", word.word, NULL, req, session);
		if (!Sensitive_DictionaryCommit(ok, true)) error = "sensitive word save failed";
	} else if (!error) error = "sensitive word save failed";
	xrtValueRelease(body);
	if (error) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, !error, error ? error : "saved");
}

void Sensitive_DeleteWord(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* body = Sensitive_AdminBody(req, resp);
	if (!body) return;
	int64 id = ValueInt(body, "id");
	xrtValueRelease(body);
	const char* error = id <= 0 ? "missing id" : NULL;
	if (!error && Pack_Exec(Sensitive.db, "BEGIN IMMEDIATE")) {
		sqlite3_stmt* stmt = Sensitive.stmt[SENSITIVE_REMOVE];
		bool removed = Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindInt(stmt, 2, xrtNow())) && sqlite3_changes(Sensitive.db) == 1;
		bool ok = removed && Sensitive_Audit("sensitive_word", id, "sensitive.delete", "delete sensitive word", NULL, req, session);
		if (!Sensitive_DictionaryCommit(ok, removed)) error = removed ? "sensitive word delete failed" : "sensitive word not found";
	} else if (!error) error = "sensitive word delete failed";
	Pack_Reply(resp, 200, NULL, !error, error ? error : "deleted");
}

static bool Sensitive_Duplicate(const SensitiveWordInput* word, bool* duplicate)
{
	sqlite3_stmt* stmt = Sensitive.stmt[SENSITIVE_DUPLICATE];
	int rc = Pack_BindText(stmt, 1, word->word) && Pack_BindText(stmt, 2, word->scope) ? sqlite3_step(stmt) : SQLITE_ERROR;
	*duplicate = rc == SQLITE_ROW;
	Pack_Reset(stmt);
	return rc == SQLITE_ROW || rc == SQLITE_DONE;
}

static bool Sensitive_ImportRows(const xvalue* items, xvalue* rows, bool confirm, int* inserted, int* skipped)
{
	xvalue* seen = ValueObject();
	bool ok = seen && rows;
	int64 now = xrtNow();
	for (size_t i = 0; ok && i < ValueCount(items); i++) {
		SensitiveWordInput word;
		const char* error = Sensitive_ReadWord(xrtValueArrayGet(items, i), true, &word);
		if (!error) {
			char* key = xrtFormat("%zu:%s%s", strlen(word.scope), word.scope, word.word);
			bool duplicate = false;
			ok = key && Sensitive_Duplicate(&word, &duplicate);
			if (ok && (duplicate || ValueHas(seen, key))) error = "word and scope already exist";
			else if (ok) ok = ValueSetBool(seen, key, true);
			xrtFree(key);
		}
		if (ok && error) ++*skipped;
		if (ok && !error && confirm) {
			ok = Sensitive_SaveRow(SENSITIVE_ADD, &word, 0, now);
			if (ok) ++*inserted;
		}
		xvalue* row = ValueObject();
		ok = ok && row && ValueSetText(row, "result", error ? "skipped" : confirm ? "inserted" : "preview") &&
			(!error || ValueSetText(row, "reason", error)) && ValueSetText(row, "word", word.word) &&
			ValueSetInt(row, "level", word.level) && ValueSetText(row, "scope", word.scope) && ValueSetText(row, "groupKey", word.group) &&
			ValueSetText(row, "replacement", word.replacement) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	xrtValueRelease(seen);
	return ok;
}

void Sensitive_ImportWords(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* body = Sensitive_AdminBody(req, resp);
	if (!body) return;
	const xvalue* items = ValueGet(body, "items");
	size_t count = ValueCount(items);
	bool confirm = ValueBool(body, "confirm");
	const char* error = xrtValueType(items) != XVALUE_ARRAY ? "items array is required" :
		count > (size_t)Sensitive.maxImport ? "sensitive import rows exceeded configured limit" : NULL;
	xvalue* reply = ValueObject(), *rows = ValueArray();
	int inserted = 0, skipped = 0;
	if (!error) {
		bool began = confirm && reply && rows && Pack_Exec(Sensitive.db, "BEGIN IMMEDIATE");
		bool ok = reply && rows && (!confirm || began) && Sensitive_ImportRows(items, rows, confirm, &inserted, &skipped) &&
			ValueSetBool(reply, "confirmed", confirm) && ValueSetInt(reply, "itemCount", count) &&
			ValueSetInt(reply, "insertedCount", inserted) && ValueSetInt(reply, "skippedCount", skipped) &&
			ValueSetInt(reply, "maxImportRows", Sensitive.maxImport) && ValueSetRef(reply, "data", rows);
		if (began) {
			char details[128];
			snprintf(details, sizeof(details), "{\"items\":%zu,\"inserted\":%d,\"skipped\":%d}", count, inserted, skipped);
			ok = Sensitive_DictionaryCommit(ok && Sensitive_Audit("sensitive_word", 0, "sensitive.import",
				"import sensitive words", details, req, session), inserted > 0);
		}
		if (!ok) error = confirm ? "sensitive import rolled back" : "sensitive import preview failed";
	}
	xrtValueRelease(rows);
	xrtValueRelease(body);
	if (error) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, !error, error ? error : confirm ? "imported" : "preview");
}

void Sensitive_Words(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	static const char* const names[] = {"id", "word", "level", "scope", "group_key", "replacement", "status",
		"create_time", "update_time", "delete_time"};
	int64 status = Pack_Query(req, "status", 999);
	int page = Pack_Limit(Pack_Query(req, "page", 1), 1, INT32_MAX);
	int limit = Pack_Limit(Pack_Query(req, "limit", 20), 20, 200);
	char group[128];
	xsReqQueryValue(req, "groupKey", group, sizeof(group));
	xvalue* reply = ValueObject(), *data = ValueArray();
	sqlite3_stmt* count = Sensitive.stmt[SENSITIVE_WORD_COUNT], *list = Sensitive.stmt[SENSITIVE_WORD_LIST];
	bool ok = reply && data && Pack_BindInt(count, 1, status) && Pack_BindText(count, 2, group) && sqlite3_step(count) == SQLITE_ROW &&
		Pack_BindInt(list, 1, status) && Pack_BindText(list, 2, group) && Pack_BindInt(list, 3, limit) &&
		Pack_BindInt(list, 4, ((int64)page - 1) * limit) && Pack_ReadRows(list, data, names, sizeof(names) / sizeof(*names), 58u) &&
		ValueSetText(reply, "packId", "content.sensitive") && ValueSetText(reply, "table", "sensitive_word") &&
		(!*group || ValueSetText(reply, "groupKey", group)) && ValueSetInt(reply, "count", sqlite3_column_int64(count, 0)) &&
		ValueSetInt(reply, "page", page) && ValueSetInt(reply, "pageSize", limit) && ValueSetRef(reply, "data", data);
	Pack_Reset(list);
	Pack_Reset(count);
	xrtValueRelease(data);
	Pack_Reply(resp, ok ? 200 : 500, reply, ok, ok ? "ok" : "could not list sensitive words");
}

void Sensitive_Logs(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	static const char* const names[] = {"id", "targetType", "targetId", "wordId", "word", "fieldName", "action", "createTime"};
	char target[64], word[128], field[64], action[64];
	xsReqQueryValue(req, "targetType", target, sizeof(target));
	xsReqQueryValue(req, "word", word, sizeof(word));
	xsReqQueryValue(req, "fieldName", field, sizeof(field));
	xsReqQueryValue(req, "action", action, sizeof(action));
	int64 id = Pack_Query(req, "targetId", 0);
	int limit = Pack_Limit(Pack_Query(req, "limit", 0), Sensitive.maxList, Sensitive.maxList);
	xvalue* reply = ValueObject(), *data = ValueArray();
	sqlite3_stmt* stmt = Sensitive.stmt[SENSITIVE_LOG_LIST];
	bool ok = reply && data && Pack_BindText(stmt, 1, target) && Pack_BindInt(stmt, 2, id) && Pack_BindText(stmt, 3, word) &&
		Pack_BindText(stmt, 4, field) && Pack_BindText(stmt, 5, action) && Pack_BindInt(stmt, 6, limit) &&
		Pack_ReadRows(stmt, data, names, sizeof(names) / sizeof(*names), 114u) && ValueSetRef(reply, "data", data) &&
		ValueSetText(reply, "targetTypeFilter", target) && ValueSetText(reply, "wordFilter", word) &&
		ValueSetText(reply, "fieldNameFilter", field) && ValueSetText(reply, "actionFilter", action) &&
		ValueSetInt(reply, "targetId", id) && ValueSetInt(reply, "limit", limit) && ValueSetInt(reply, "maxLogListRows", Sensitive.maxList);
	Pack_Reset(stmt);
	xrtValueRelease(data);
	Pack_Reply(resp, ok ? 200 : 500, reply, ok, ok ? "ok" : "could not list sensitive hits");
}

static bool Sensitive_ReadSummary(enum SensitiveStatement query, xvalue* data, const char* const* names, size_t count, int64 since)
{
	sqlite3_stmt* stmt = Sensitive.stmt[query];
	bool ok = (query != SENSITIVE_RECENT || Pack_BindInt(stmt, 1, since)) &&
		sqlite3_step(stmt) == SQLITE_ROW && Pack_ReadColumns(data, stmt, names, count, 0);
	Pack_Reset(stmt);
	return ok;
}

static bool Sensitive_ReadTop(enum SensitiveStatement query, xvalue* data, const char* property, const char* label, int64 since, int limit)
{
	const char* const names[] = {label, "count", "lastHitTime"};
	sqlite3_stmt* stmt = Sensitive.stmt[query];
	xvalue* rows = ValueArray();
	bool ok = rows && Pack_BindInt(stmt, 1, since) && Pack_BindInt(stmt, 2, limit);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = row && Pack_ReadColumns(row, stmt, names, 3, 1u) && Pack_SetTime(row, "lastHitTimeText", sqlite3_column_int64(stmt, 2)) &&
			ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	Pack_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetRef(data, property, rows);
	xrtValueRelease(rows);
	return ok;
}

void Sensitive_Stats(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	static const char* const words[] = {"wordCount", "enabledWordCount", "disabledWordCount", "groupCount", "scopeCount"};
	static const char* const logs[] = {"hitLogCount", "lastHitTime"};
	static const char* const recent[] = {"recentHitCount"};
	int limit = Sensitive.maxList < 20 ? Sensitive.maxList : 20;
	int64 since = Sensitive_DaysAgo(Sensitive.recentDays);
	xvalue* reply = ValueObject(), *data = ValueObject();
	bool ok = reply && data && Sensitive_ReadSummary(SENSITIVE_WORD_STATS, data, words, 5, since) &&
		Sensitive_ReadSummary(SENSITIVE_LOG_STATS, data, logs, 2, since) && Sensitive_ReadSummary(SENSITIVE_RECENT, data, recent, 1, since) &&
		Sensitive_ReadTop(SENSITIVE_TOP_WORDS, data, "topWords", "word", since, limit) &&
		Sensitive_ReadTop(SENSITIVE_TOP_GROUPS, data, "topGroups", "groupKey", since, limit) &&
		ValueSetInt(data, "recentDays", Sensitive.recentDays) && ValueSetInt(data, "recentSince", since) &&
		ValueSetInt(data, "topLimit", limit) && Pack_SetTime(data, "recentSinceText", since) &&
		Pack_SetTime(data, "lastHitTimeText", ValueInt(data, "lastHitTime")) && ValueSetRef(reply, "data", data);
	xrtValueRelease(data);
	Pack_Reply(resp, ok ? 200 : 500, reply, ok, ok ? "ok" : "could not read sensitive statistics");
}

void Sensitive_Cleanup(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* body = Sensitive_AdminBody(req, resp);
	if (!body) return;
	XAdminLogCleanup cleanup;
	bool valid = XAdmin_ReadLogCleanup(body, Sensitive.retentionDays, Sensitive.maxCleanup, &cleanup);
	xrtValueRelease(body);
	if (!valid) { Pack_Reply(resp, 200, NULL, false, "invalid log cleanup parameters"); return; }
	int64 before = cleanup.before, keep = cleanup.days ? cleanup.days : Sensitive.retentionDays;
	int limit = (int)cleanup.limit;
	xvalue* reply = ValueObject();
	bool ok = before > 0 && reply && Pack_Exec(Sensitive.db, "BEGIN IMMEDIATE");
	if (ok) {
		sqlite3_stmt* stmt = Sensitive.stmt[SENSITIVE_CLEAN];
		ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, before) && Pack_BindInt(stmt, 2, limit));
		int deleted = ok ? sqlite3_changes(Sensitive.db) : 0;
		char details[128];
		snprintf(details, sizeof(details), "{\"deleted\":%d,\"beforeTime\":%lld,\"limit\":%d}", deleted, (long long)before, limit);
		ok = ok && ValueSetInt(reply, "deleted", deleted) && ValueSetInt(reply, "beforeTime", before) &&
			ValueSetInt(reply, "keepDays", keep) && ValueSetInt(reply, "limit", limit) &&
			ValueSetInt(reply, "maxCleanupRows", Sensitive.maxCleanup) &&
			Sensitive_Audit("sensitive_log", 0, "sensitive.cleanup", "cleanup sensitive hit logs", details, req, session);
		ok = Pack_Commit(Sensitive.db, ok);
	}
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? "cleanup finished" : "sensitive cleanup failed");
}

void Sensitive_Page(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (Pack_Method(req, resp, XHTTP_METHOD_GET))
		xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\n",
			SensitiveWorkbench, strlen(SensitiveWorkbench));
}
