#include "sensitive_internal.h"

struct SensitiveState Sensitive;

#define SENSITIVE_WORD_FILTER " FROM sensitive_word WHERE (?1=999 OR status=?1) AND (?2='' OR group_key=?2)"

static const char* const SensitiveSql[] = {
	[SENSITIVE_RULES] = "SELECT id,word,level,replacement,scope FROM sensitive_word "
		"WHERE status=1 AND delete_time=0 ORDER BY level DESC,id",
	[SENSITIVE_ADD] = "INSERT INTO sensitive_word(word,level,scope,group_key,replacement,status,create_time,update_time) "
		"VALUES(?1,?2,?3,?4,?5,?6,?7,?7)",
	[SENSITIVE_UPDATE] = "UPDATE sensitive_word SET word=?1,level=?2,scope=?3,group_key=?4,replacement=?5,status=?6,update_time=?7 "
		"WHERE id=?8 AND delete_time=0",
	[SENSITIVE_REMOVE] = "UPDATE sensitive_word SET delete_time=?2,update_time=?2 WHERE id=?1 AND delete_time=0",
	[SENSITIVE_DUPLICATE] = "SELECT 1 FROM sensitive_word WHERE word=?1 AND scope=?2 AND delete_time=0",
	[SENSITIVE_WORD_COUNT] = "SELECT count(*)" SENSITIVE_WORD_FILTER,
	[SENSITIVE_WORD_LIST] = "SELECT id,word,level,scope,group_key,replacement,status,create_time,update_time,delete_time"
		SENSITIVE_WORD_FILTER " ORDER BY id DESC LIMIT ?3 OFFSET ?4",
	[SENSITIVE_HIT] = "INSERT INTO sensitive_hit_log(target_type,target_id,word_id,word,field_name,action,create_time) "
		"VALUES(?1,?2,?3,?4,?5,'hit',?6)",
	[SENSITIVE_LOG_LIST] = "SELECT id,target_type,target_id,word_id,word,field_name,action,create_time FROM sensitive_hit_log "
		"WHERE (?1='' OR target_type=?1) AND (?2<=0 OR target_id=?2) AND (?3='' OR word=?3) "
		"AND (?4='' OR field_name=?4) AND (?5='' OR action=?5) ORDER BY create_time DESC,id DESC LIMIT ?6",
	[SENSITIVE_WORD_STATS] = "SELECT count(*),coalesce(sum(status=1),0),coalesce(sum(status=0),0),"
		"count(DISTINCT group_key),count(DISTINCT scope) FROM sensitive_word WHERE delete_time=0",
	[SENSITIVE_LOG_STATS] = "SELECT count(*),coalesce(max(create_time),0) FROM sensitive_hit_log",
	[SENSITIVE_RECENT] = "SELECT count(*) FROM sensitive_hit_log WHERE create_time>=?1",
	[SENSITIVE_TOP_WORDS] = "SELECT word,count(*),max(create_time) FROM sensitive_hit_log WHERE create_time>=?1 "
		"GROUP BY word ORDER BY count(*) DESC,max(create_time) DESC,word LIMIT ?2",
	[SENSITIVE_TOP_GROUPS] = "SELECT coalesce(w.group_key,'unknown'),count(*),max(h.create_time) FROM sensitive_hit_log h "
		"LEFT JOIN sensitive_word w ON w.id=h.word_id WHERE h.create_time>=?1 "
		"GROUP BY coalesce(w.group_key,'unknown') ORDER BY count(*) DESC,max(h.create_time) DESC,1 LIMIT ?2",
	[SENSITIVE_CLEAN] = "DELETE FROM sensitive_hit_log WHERE id IN(SELECT id FROM sensitive_hit_log "
		"WHERE create_time<?1 ORDER BY create_time,id LIMIT ?2)"
};

unsigned Sensitive_Scope(const char* scope)
{
	if (!scope || !*scope || !strcmp(scope, "all")) return SENSITIVE_ALL;
	if (!strcmp(scope, "content")) return SENSITIVE_CONTENT;
	if (!strcmp(scope, "comment")) return SENSITIVE_COMMENT;
	if (!strcmp(scope, "check")) return SENSITIVE_CHECK;
	return 0;
}

bool Sensitive_Configure(const xvalue* options)
{
	Sensitive.maxWord = Pack_Limit(ValueInt(options, "maxWordLength"), 0, 1024);
	Sensitive.maxHits = Pack_Limit(ValueInt(options, "maxHitsPerScan"), 200, 10000);
	Sensitive.maxCheck = Pack_Limit(ValueInt(options, "maxCheckBytes"), 65536, 1048576);
	Sensitive.maxList = Pack_Limit(ValueInt(options, "maxLogListRows"), 200, 2000);
	Sensitive.maxCleanup = Pack_Limit(ValueInt(options, "maxCleanupRows"), 1000, 10000);
	Sensitive.maxBody = Pack_Limit(ValueInt(options, "maxRequestBytes"), 262144, 1048576);
	Sensitive.maxImport = Pack_Limit(ValueInt(options, "maxImportRows"), 1000, 10000);
	Sensitive.retentionDays = Pack_Limit(ValueInt(options, "logRetentionDays"), 90, 3650);
	Sensitive.recentDays = Pack_Limit(ValueInt(options, "statsRecentDays"), 7, 365);
	const char* mode = ValueText(options, "matchMode");
	Sensitive.mode = mode && !strcmp(mode, "asciiWord") ? SENSITIVE_ASCII_WORD :
		mode && !strcmp(mode, "cjkLoose") ? SENSITIVE_CJK_LOOSE : SENSITIVE_SUBSTRING;
	const char* strategy = ValueText(options, "strategy");
	if (!strategy || !*strategy) strategy = ValueText(options, "defaultStrategy");
	Sensitive.strategy = strategy && !strcmp(strategy, "replace") ? SENSITIVE_REPLACE :
		strategy && !strcmp(strategy, "mark") ? SENSITIVE_MARK : strategy && !strcmp(strategy, "log") ? SENSITIVE_LOG : SENSITIVE_BLOCK;
	const char* replacement = ValueText(options, "replacement");
	Sensitive.defaultReplacement = xrtStrDup(replacement && replacement[strspn(replacement, " \t\r\n")] ? replacement : "***");
	const xvalue* fields = ValueGet(options, "fields");
	if (xrtValueType(fields) == XVALUE_ARRAY) {
		Sensitive.configuredFields = xrtValueDeepClone(fields);
		if (!Sensitive.configuredFields) return false;
	}
	Sensitive.hits = xrtCalloc(Sensitive.maxHits, sizeof(*Sensitive.hits));
	return Sensitive.defaultReplacement && Sensitive.hits;
}

static bool Sensitive_AddField(const char* name)
{
	if (Sensitive.configuredFields) {
		bool selected = false;
		for (size_t i = 0; !selected && i < ValueCount(Sensitive.configuredFields); i++) {
			const char* value = ValueArrayText(Sensitive.configuredFields, i);
			selected = value && !strcmp(value, name);
		}
		if (!selected) return true;
	}
	for (size_t i = 0; i < Sensitive.fields.Count; i++)
		if (!strcmp(*(const char**)xrtArrayGet(&Sensitive.fields, i), name)) return true;
	return xrtArrayPush(&Sensitive.fields, &name);
}

bool Sensitive_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	Sensitive.db = db;
	if (sqlite3_table_column_metadata(db, NULL, "sensitive_word", "group_key", NULL, NULL, NULL, NULL, NULL) != SQLITE_OK &&
		!Pack_Exec(db, "ALTER TABLE sensitive_word ADD COLUMN group_key TEXT NOT NULL DEFAULT 'default'")) return false;
	if (!Pack_Exec(db, "CREATE INDEX IF NOT EXISTS idx_sensitive_word_group ON sensitive_word(group_key,scope,status,delete_time)") ||
		!xrtArrayInit(&Sensitive.fields, sizeof(const char*))) return false;
	for (size_t i = 0; i < SENSITIVE_STATEMENT_COUNT; i++)
		if (!(Sensitive.stmt[i] = XP_SQL(db, SensitiveSql[i]))) return false;
	const char* const* fields = Content_ModelFieldNames();
	for (size_t i = 0; fields[i]; i++) if (!Sensitive_AddField(fields[i])) return false;
	static const char* const fallback[] = {"title", "summary", "content", "body", "description"};
	for (size_t i = 0; i < sizeof(fallback) / sizeof(*fallback); i++) if (!Sensitive_AddField(fallback[i])) return false;
	xrtValueRelease(Sensitive.configuredFields);
	Sensitive.configuredFields = NULL;
	Sensitive.dictionary = Sensitive_BuildDictionary();
	char* href = xrtFormat("/admin/view/plugin/%s/pack/content_sensitive", xid);
	XAdminMenuDecl menu = {.key = "content.sensitive", .parent_id = Content_PackMenuParent(), .title = "敏感词管理",
		.type = 1, .open_type = "_component", .href = href, .sort = 400, .visible = true};
	bool ok = Sensitive.dictionary && href && XAdmin_RegisterMenu(handle, &menu, NULL, NULL) == 0;
	xrtFree(href);
	return ok;
}

void Sensitive_Stop(void)
{
	for (size_t i = 0; i < SENSITIVE_STATEMENT_COUNT; i++) sqlite3_finalize(Sensitive.stmt[i]);
	Sensitive_FreeDictionary(Sensitive.dictionary);
	xrtArrayUnit(&Sensitive.fields);
	xrtValueRelease(Sensitive.configuredFields);
	xrtFree(Sensitive.defaultReplacement);
	xrtFree(Sensitive.hits);
	memset(&Sensitive, 0, sizeof(Sensitive));
}

bool Sensitive_WriteHits(const char* target, int64 id)
{
	if (!Sensitive.hitCount) return true;
	int64 now = xrtNow();
	sqlite3_stmt* stmt = Sensitive.stmt[SENSITIVE_HIT];
	for (size_t i = 0; i < Sensitive.hitCount; i++) {
		SensitiveHit hit = Sensitive.hits[i];
		const SensitiveRule* rule = xrtArrayGet(&Sensitive.dictionary->rules, hit.rule);
		const char* field = *(const char**)xrtArrayGet(&Sensitive.fields, hit.field);
		bool ok = Pack_Done(stmt, Pack_BindText(stmt, 1, target) && Pack_BindInt(stmt, 2, id) &&
			Pack_BindInt(stmt, 3, rule->id) && Pack_BindText(stmt, 4, rule->word) && Pack_BindText(stmt, 5, field) &&
			Pack_BindInt(stmt, 6, now)) && sqlite3_changes(Sensitive.db) == 1;
		if (!ok) return false;
	}
	return true;
}

int64 Sensitive_DaysAgo(int days)
{
	int64 ms;
	xtime time;
	return xrtTimeToUnixMs(xrtNow(), &ms) && xrtTimeFromUnixMs(ms - (int64)days * 86400000, &time) ? time : 0;
}
