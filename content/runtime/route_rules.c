#include "route_rules_internal.h"
#include "pack_http.h"

static const char* const RulesSchema =
	"CREATE TABLE IF NOT EXISTS content_route_rule("
	"id INTEGER PRIMARY KEY AUTOINCREMENT,"
	"pack_id TEXT NOT NULL DEFAULT '',rule_type TEXT NOT NULL DEFAULT '',rule_key TEXT NOT NULL DEFAULT '',"
	"source_pack TEXT NOT NULL DEFAULT '',pattern TEXT NOT NULL DEFAULT '',match_pattern TEXT NOT NULL DEFAULT '',"
	"target_path TEXT NOT NULL DEFAULT '',source TEXT NOT NULL DEFAULT '',source_id INTEGER NOT NULL DEFAULT 0,"
	"priority INTEGER NOT NULL DEFAULT 0,status INTEGER NOT NULL DEFAULT 1,warning TEXT NOT NULL DEFAULT '',"
	"compile_status INTEGER NOT NULL DEFAULT 1,compile_message TEXT NOT NULL DEFAULT '',managed_flag INTEGER NOT NULL DEFAULT 0,"
	"update_time INTEGER NOT NULL DEFAULT 0);"
	"CREATE UNIQUE INDEX IF NOT EXISTS idx_content_route_rule_key ON content_route_rule(pack_id,rule_type,rule_key);"
	"CREATE INDEX IF NOT EXISTS idx_content_route_rule_type ON content_route_rule(rule_type,status,update_time DESC);";

static struct {
	sqlite3* db;
	XAdminPluginHandle handle;
	sqlite3_stmt* enabled;
	sqlite3_stmt* prune;
	sqlite3_stmt* snapshot;
	sqlite3_stmt* reject;
	ContentRouteRuleProvider providers[3];
	size_t count;
	int active;
} Rules;

bool RouteRules_AddProvider(const ContentRouteRuleProvider* provider)
{
	if (!provider || !provider->package || !provider->type || !provider->prefix || !provider->capture ||
		!provider->description || !provider->handler || (provider->enabled && !provider->defaultHandler) ||
		Rules.count == sizeof(Rules.providers) / sizeof(*Rules.providers)) return false;
	for (size_t i = 0; i < Rules.count; i++)
		if (!strcmp(provider->type, Rules.providers[i].type) || !strcmp(provider->package, Rules.providers[i].package)) return false;
	Rules.providers[Rules.count++] = *provider;
	return true;
}

const ContentRouteRuleProvider* RouteRules_Provider(const char* type)
{
	for (size_t i = 0; type && i < Rules.count; i++)
		if (!strcmp(type, Rules.providers[i].type)) return &Rules.providers[i];
	return NULL;
}

char* RouteRules_Prefix(const char* option, const char* xid, const char* suffix)
{
	char* prefix = xrtStrReplace(xrtStrView(option), XRT_STR_LITERAL("{pluginXid}"), xrtStrView(xid));
	if (!prefix) return NULL;
	size_t length = strlen(prefix);
	while (length > 1 && prefix[length - 1] == '/') prefix[--length] = '\0';
	const char* allowed = "/abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-~";
	if (length > 1 && length <= 160 && *prefix == '/' && strspn(prefix, allowed) == length &&
		!strstr(prefix, "//") && !strstr(prefix, "/..")) return prefix;
	xrtFree(prefix);
	return xrtFormat("/%s%s", xid, suffix);
}

char* RouteRules_DefaultPattern(const ContentRouteRuleProvider* provider)
{
	return xrtFormat("%s/{%s%s}", provider->prefix, provider->tail ? "*" : "", provider->capture);
}

static bool RouteRules_Defaults(XAdminPluginHandle handle)
{
	XAdminDynamicRouteDecl routes[sizeof(Rules.providers) / sizeof(*Rules.providers)];
	size_t count = 0;
	bool ok = true;
	for (size_t i = 0; ok && i < Rules.count; i++) {
		const ContentRouteRuleProvider* provider = &Rules.providers[i];
		if (!provider->enabled) continue;
		char* pattern = RouteRules_DefaultPattern(provider);
		ok = pattern != NULL;
		if (ok) routes[count++] = (XAdminDynamicRouteDecl){.path = provider->package, .pattern = pattern,
			.proc = provider->defaultHandler, .priority = provider->priority};
	}
	XAdminDynamicRoutePlan plan = ok ? XAdmin_PrepareDynamicRouteGroup(handle, "content.route-defaults", routes, count) : NULL;
	ok = plan && XAdmin_CommitDynamicRouteGroup(plan) == 0;
	XAdmin_ReleaseDynamicRouteGroup(plan);
	for (size_t i = 0; i < count; i++) xrtFree((void*)routes[i].pattern);
	return ok;
}

int RouteRules_ActiveCount(void)
{
	return Rules.active;
}

bool RouteRules_CommitPlan(XAdminDynamicRoutePlan plan, int count)
{
	if (!plan || XAdmin_CommitDynamicRouteGroupWithDB(plan, Rules.db) != 0) {
		if (!sqlite3_get_autocommit(Rules.db)) Pack_Exec(Rules.db, "ROLLBACK");
		return false;
	}
	Rules.active = count;
	return true;
}

bool RouteRules_Commit(xvalue* reply, bool ok, bool allowUnsupported)
{
	int count = 0;
	XAdminDynamicRoutePlan plan = ok ? RouteRules_Prepare(allowUnsupported, &count) : NULL;
	if (!plan && ok) ValueSetText(reply, "routeRefreshError", "dynamic routes conflict, are invalid, or exceed host capacity");
	ok = plan && ValueSetBool(reply, "runtimeRefreshed", true) && ValueSetInt(reply, "runtimeRouteCount", count);
	ok = RouteRules_CommitPlan(ok ? plan : NULL, count);
	XAdmin_ReleaseDynamicRouteGroup(plan);
	if (!ok) {
		ValueSetBool(reply, "runtimeRefreshed", false);
		ValueSetInt(reply, "runtimeRouteCount", RouteRules_ActiveCount());
	}
	return ok;
}

static bool RouteRules_EnsureSchema(sqlite3* db)
{
	if (!Pack_Exec(db, RulesSchema)) return false;
	static const struct {const char* name; const char* sql;} columns[] = {
		{"source_pack", "ALTER TABLE content_route_rule ADD COLUMN source_pack TEXT NOT NULL DEFAULT ''"},
		{"match_pattern", "ALTER TABLE content_route_rule ADD COLUMN match_pattern TEXT NOT NULL DEFAULT ''"},
		{"target_path", "ALTER TABLE content_route_rule ADD COLUMN target_path TEXT NOT NULL DEFAULT ''"},
		{"priority", "ALTER TABLE content_route_rule ADD COLUMN priority INTEGER NOT NULL DEFAULT 0"},
		{"compile_status", "ALTER TABLE content_route_rule ADD COLUMN compile_status INTEGER NOT NULL DEFAULT 1"},
		{"compile_message", "ALTER TABLE content_route_rule ADD COLUMN compile_message TEXT NOT NULL DEFAULT ''"},
		{"managed_flag", "ALTER TABLE content_route_rule ADD COLUMN managed_flag INTEGER NOT NULL DEFAULT 0"}
	};
	for (size_t i = 0; i < sizeof(columns) / sizeof(*columns); i++)
		if (sqlite3_table_column_metadata(db, NULL, "content_route_rule", columns[i].name, NULL, NULL, NULL, NULL, NULL) != SQLITE_OK &&
			!Pack_Exec(db, columns[i].sql)) return false;
	return Pack_Exec(db, "CREATE INDEX IF NOT EXISTS idx_content_route_rule_enabled ON content_route_rule(priority,id) "
		"WHERE managed_flag=1 AND status=1");
}

bool RouteRules_Sync(int* count)
{
	*count = 0;
	for (size_t i = 0; i < Rules.count; i++) {
		const ContentRouteRuleProvider* source = &Rules.providers[i];
		if (source->snapshot) {
			int snapshots = 0;
			if (!source->snapshot(&snapshots)) return false;
			*count += snapshots;
			continue;
		}
		sqlite3_stmt* prune = Rules.prune, *snapshot = Rules.snapshot;
		char* pattern = RouteRules_DefaultPattern(source);
		bool ok = pattern && Pack_Done(prune, Pack_BindText(prune, 1, source->package) && Pack_BindText(prune, 2, source->prefix)) &&
			Pack_Done(snapshot, Pack_BindText(snapshot, 1, source->package) && Pack_BindText(snapshot, 2, source->prefix) &&
				Pack_BindText(snapshot, 3, pattern) && Pack_BindText(snapshot, 4, source->description) &&
				Pack_BindInt(snapshot, 5, source->enabled) && Pack_BindInt(snapshot, 6, xrtNow()) &&
				Pack_BindText(snapshot, 7, source->warning)) && sqlite3_changes(Rules.db) == 1;
		xrtFree(pattern);
		if (!ok) return false;
		(*count)++;
	}
	return true;
}

/* Legacy rules commonly used an anchored literal prefix and one capture. */
static char* RouteRules_Pattern(const char* stored, const char* capture, bool* supported)
{
	*supported = true;
	if (*stored == '/') return xrtStrDup(stored);
	const char* path = stored + (*stored == '^');
	size_t length = strspn(path, "/abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-~");
	if (*stored == '^' && length && path[0] == '/' && path[length - 1] == '/') {
		const char* tail = path + length;
		if (!strcmp(tail, "([^/]+)$")) return xrtFormat("%.*s{%s}", (int)length, path, capture);
		if (!strcmp(tail, "(.*)$") || !strcmp(tail, "[^?#]+$")) return xrtFormat("%.*s{*%s}", (int)length, path, capture);
	}
	*supported = false;
	return NULL;
}

const char* RouteRules_ValidatePattern(const char* type, const char* pattern)
{
	const ContentRouteRuleProvider* provider = RouteRules_Provider(type);
	if (!provider) return "route rule provider is not mounted";
	if (!pattern || !*pattern) return "matchPattern is required";
	bool supported;
	char* translated = RouteRules_Pattern(pattern, provider->capture, &supported);
	xpattern* matcher = translated ? xrtPatternCompile(xrtStrView(translated)) : NULL;
	const char* error = matcher ? NULL :
		supported ? "invalid dynamic route pattern" : "unsupported legacy route pattern";
	xrtPatternRelease(matcher);
	xrtFree(translated);
	return error;
}

typedef struct RejectedRouteRule {
	int64 id;
	const char* message;
} RejectedRouteRule;

static void RouteRules_FreeDecl(const XAdminDynamicRouteDecl* decl)
{
	xrtFree((void*)decl->path);
	xrtFree((void*)decl->pattern);
}

static bool RouteRules_Reject(xarray* rejected, int64 id, const char* message)
{
	RejectedRouteRule rule = {id, message};
	return xrtArrayPush(rejected, &rule);
}

static bool RouteRules_SaveRejections(const xarray* rejected)
{
	sqlite3_stmt* stmt = Rules.reject;
	for (size_t i = 0; i < rejected->Count; i++) {
		const RejectedRouteRule* rule = xrtArrayConstGet(rejected, i);
		if (!Pack_Done(stmt, Pack_BindInt(stmt, 1, rule->id) && Pack_BindText(stmt, 2, rule->message)) ||
			sqlite3_changes(Rules.db) != 1) return false;
	}
	return true;
}

static XAdminDynamicRoutePlan RouteRules_RecoverGroup(const XAdminDynamicRouteDecl* routes, const int64* ids,
	size_t size, xarray* rejected, size_t* accepted)
{
	const char* group = "content.route-rules";
	XAdminDynamicRouteDecl valid[XADMIN_PLUGIN_DYNAMIC_ROUTE_LIMIT];
	XAdminDynamicRoutePlan plan = XAdmin_PrepareDynamicRouteGroup(Rules.handle, group, NULL, 0);
	*accepted = 0;
	for (size_t i = 0; plan && i < size; i++) {
		valid[*accepted] = routes[i];
		XAdminDynamicRoutePlan next = XAdmin_PrepareDynamicRouteGroup(Rules.handle, group, valid, *accepted + 1);
		if (next) {
			(*accepted)++;
			XAdmin_ReleaseDynamicRouteGroup(plan);
			plan = next;
		} else if (!RouteRules_Reject(rejected, ids[i], "dynamic route conflicts or exceeds host capacity")) {
			XAdmin_ReleaseDynamicRouteGroup(plan);
			return NULL;
		}
	}
	return plan;
}

XAdminDynamicRoutePlan RouteRules_Prepare(bool allowUnsupported, int* count)
{
	*count = 0;
	XAdminDynamicRouteDecl routes[XADMIN_PLUGIN_DYNAMIC_ROUTE_LIMIT];
	int64 ids[XADMIN_PLUGIN_DYNAMIC_ROUTE_LIMIT];
	size_t size = 0;
	xarray rejected = {0};
	if (allowUnsupported && !xrtArrayInit(&rejected, sizeof(RejectedRouteRule))) return NULL;
	bool ok = true;
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(Rules.enabled)) == SQLITE_ROW) {
		const char* kind = (const char*)sqlite3_column_text(Rules.enabled, 1);
		const ContentRouteRuleProvider* provider = RouteRules_Provider(kind);
		if (!provider) continue;
		const char* stored = (const char*)sqlite3_column_text(Rules.enabled, 2);
		int64 id = sqlite3_column_int64(Rules.enabled, 0);
		if (size == XADMIN_PLUGIN_DYNAMIC_ROUTE_LIMIT) {
			ok = allowUnsupported && RouteRules_Reject(&rejected, id, "dynamic route exceeds host capacity");
			continue;
		}
		bool supported = false;
		char* pattern = stored ? RouteRules_Pattern(stored, provider->capture, &supported) : NULL;
		if (!pattern && !supported && allowUnsupported) {
			ok = RouteRules_Reject(&rejected, id, "unsupported legacy route pattern");
			continue;
		}
		char* key = xrtFormat("content_route_rule/%lld", (long long)id);
		XAdminDynamicRouteDecl decl = {.path = key, .pattern = pattern, .proc = provider->handler,
			.priority = sqlite3_column_int(Rules.enabled, 3)};
		ok = pattern && key;
		if (ok) {
			ids[size] = id;
			routes[size++] = decl;
		}
		if (!ok) { xrtFree(pattern); xrtFree(key); }
	}
	Pack_Reset(Rules.enabled);
	size_t accepted = size;
	XAdminDynamicRoutePlan plan = ok && rc == SQLITE_DONE ?
		XAdmin_PrepareDynamicRouteGroup(Rules.handle, "content.route-rules", routes, size) : NULL;
	if (!plan && ok && rc == SQLITE_DONE && allowUnsupported) plan = RouteRules_RecoverGroup(routes, ids, size, &rejected, &accepted);
	if (plan && !RouteRules_SaveRejections(&rejected)) {
		XAdmin_ReleaseDynamicRouteGroup(plan);
		plan = NULL;
	}
	if (plan) *count = (int)accepted;
	for (size_t i = 0; i < size; i++) RouteRules_FreeDecl(&routes[i]);
	xrtArrayUnit(&rejected);
	return plan;
}

bool RouteRules_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	if (!Rules.count || !RouteRules_EnsureSchema(db) || !RouteRules_Defaults(handle)) return false;
	Rules.db = db;
	Rules.handle = handle;
	Rules.enabled = XP_SQL(db, "SELECT id,rule_type,coalesce(nullif(match_pattern,''),pattern),priority FROM content_route_rule "
		"WHERE managed_flag=1 AND status=1 AND compile_status=1 ORDER BY priority,id");
	Rules.reject = XP_SQL(db, "UPDATE content_route_rule SET compile_status=0,compile_message=?2 WHERE id=?1");
	Rules.prune = XP_SQL(db, "DELETE FROM content_route_rule WHERE managed_flag=0 AND pack_id=?1 "
		"AND rule_type='dynamic-prefix' AND rule_key<>?2");
	Rules.snapshot = XP_SQL(db, "INSERT INTO content_route_rule(pack_id,rule_type,rule_key,source_pack,pattern,match_pattern,"
		"target_path,source,status,update_time,warning) VALUES(?1,'dynamic-prefix',?2,?1,?3,?3,?2,?4,?5,?6,?7) "
		"ON CONFLICT(pack_id,rule_type,rule_key) DO UPDATE SET source_pack=excluded.source_pack,pattern=excluded.pattern,"
		"match_pattern=excluded.match_pattern,target_path=excluded.target_path,source=excluded.source,status=excluded.status,"
		"update_time=excluded.update_time,warning=excluded.warning WHERE managed_flag=0");
	int count;
	if (!Rules.enabled || !Rules.prune || !Rules.snapshot || !Rules.reject || !RouteRules_Sync(&count) ||
		!RouteRules_AdminStart(db, handle, xid)) return false;
	XAdminDynamicRoutePlan plan = RouteRules_Prepare(true, &count);
	bool ok = plan && XAdmin_CommitDynamicRouteGroup(plan) == 0;
	if (ok) Rules.active = count;
	XAdmin_ReleaseDynamicRouteGroup(plan);
	return ok;
}

void RouteRules_Stop(void)
{
	sqlite3_finalize(Rules.enabled);
	sqlite3_finalize(Rules.prune);
	sqlite3_finalize(Rules.snapshot);
	sqlite3_finalize(Rules.reject);
	RouteRules_AdminStop();
	memset(&Rules, 0, sizeof(Rules));
}
