#include "sensitive_internal.h"

static const char* Sensitive_BlockMessage(void)
{
	const SensitiveRule* first = xrtArrayGet(&Sensitive.dictionary->rules, Sensitive.hits[0].rule);
	snprintf(Sensitive.error, sizeof(Sensitive.error), "sensitive word hit: %s", first->word);
	/* Keep a complete UTF-8 prefix when a very long dictionary word is shown. */
	size_t size = strlen(Sensitive.error);
	while (size && !xrtUtf8Valid(xrtStrViewN(Sensitive.error, size), NULL)) Sensitive.error[--size] = '\0';
	return Sensitive.error;
}

static bool Sensitive_LogAttempt(const char* target, int64 id)
{
	if (!Sensitive.hitCount) return true;
	if (!sqlite3_get_autocommit(Sensitive.db)) {
		if (!Pack_Exec(Sensitive.db, "SAVEPOINT sensitive_attempt")) return false;
		bool ok = Sensitive_WriteHits(target, id);
		if (!ok && !Pack_Exec(Sensitive.db, "ROLLBACK TO sensitive_attempt")) return false;
		return Pack_Exec(Sensitive.db, "RELEASE sensitive_attempt") && ok;
	}
	return Pack_Exec(Sensitive.db, "BEGIN IMMEDIATE") && Pack_Commit(Sensitive.db, Sensitive_WriteHits(target, id));
}

const char* Sensitive_PrepareWrite(sqlite3* db, ContentMutation* mutation)
{
	Sensitive.hitCount = 0;
	if (mutation->kind != CONTENT_SAVE_ITEM) return NULL;
	if (db != Sensitive.db || !Sensitive_Scan(mutation->data, SENSITIVE_CONTENT)) return "could not scan content";
	if (!Sensitive.hitCount) return NULL;
	if (Sensitive.strategy == SENSITIVE_BLOCK)
		return Sensitive_LogAttempt("content", mutation->id > 0 ? mutation->id : 0) ? Sensitive_BlockMessage() : "could not record sensitive hits";
	if (Sensitive.strategy == SENSITIVE_REPLACE) {
		xvalue* editable = Content_EditMutationData(mutation);
		if (!editable || !Sensitive_ReplaceFields(editable, SENSITIVE_CONTENT)) return "could not replace sensitive words";
	}
	if (Sensitive.strategy == SENSITIVE_MARK && !mutation->draft && mutation->status >= Content_PublicStatus()) {
		int published = Content_PublicStatus();
		mutation->draft = published <= 1;
		mutation->status = mutation->draft ? 0 : published - 1;
	}
	return NULL;
}

const char* Sensitive_AfterWrite(sqlite3* db, const ContentMutation* mutation)
{
	if (mutation->kind != CONTENT_SAVE_ITEM) return NULL;
	return db == Sensitive.db && Sensitive_WriteHits("content", mutation->id) ? NULL : "could not record sensitive hits";
}

const char* Sensitive_PrepareComment(sqlite3* db, xvalue* body, SensitiveCommentEffect* effect)
{
	*effect = SENSITIVE_COMMENT_UNCHANGED;
	if (db != Sensitive.db || !Sensitive_Scan(body, SENSITIVE_COMMENT)) return "could not scan comment";
	if (!Sensitive.hitCount) return NULL;
	if (Sensitive.strategy == SENSITIVE_BLOCK) {
		*effect = SENSITIVE_COMMENT_BLOCKED;
		return Sensitive_BlockMessage();
	}
	if (Sensitive.strategy == SENSITIVE_MARK) *effect = SENSITIVE_COMMENT_REVIEW;
	if (Sensitive.strategy == SENSITIVE_REPLACE) {
		if (!Sensitive_ReplaceFields(body, SENSITIVE_COMMENT)) return "could not replace sensitive words";
		*effect = SENSITIVE_COMMENT_EDITED;
	}
	return NULL;
}

bool Sensitive_RecordComment(sqlite3* db, int64 id)
{
	return db == Sensitive.db && Sensitive_WriteHits("comment", id);
}

static bool Sensitive_CheckRows(xvalue* rows)
{
	for (size_t i = 0; i < Sensitive.hitCount; i++) {
		SensitiveHit hit = Sensitive.hits[i];
		const SensitiveRule* rule = xrtArrayGet(&Sensitive.dictionary->rules, hit.rule);
		const char* field = *(const char**)xrtArrayGet(&Sensitive.fields, hit.field);
		xvalue* row = ValueObject();
		bool ok = row && ValueSetInt(row, "wordId", rule->id) && ValueSetText(row, "word", rule->word) &&
			ValueSetInt(row, "level", rule->level) && ValueSetText(row, "field", field) &&
			ValueSetText(row, "replacement", rule->replacement) && ValueSetText(row, "matchMode", SensitiveModeNames[Sensitive.mode]) &&
			ValueArrayRef(rows, row);
		xrtValueRelease(row);
		if (!ok) return false;
	}
	return true;
}

void Sensitive_Check(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	xvalue* body = Pack_Body(req, resp, Sensitive.maxCheck, "sensitive check request body is too large");
	if (!body) return;
	const xvalue* input = ValueGet(body, "data");
	if (!input) input = body;
	xvalue* reply = ValueObject(), *hits = ValueArray();
	bool ok = reply && hits && Sensitive_Scan(input, SENSITIVE_CHECK) && Sensitive_CheckRows(hits) &&
		ValueSetRef(reply, "hits", hits) && ValueSetInt(reply, "hitCount", Sensitive.hitCount) &&
		ValueSetBool(reply, "passed", !Sensitive.hitCount) && ValueSetInt(reply, "maxCheckBytes", Sensitive.maxCheck) &&
		Sensitive_LogAttempt("check", 0);
	xrtValueRelease(hits);
	xrtValueRelease(body);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? "ok" : "could not check sensitive words");
}
