#include "route_rules_internal.h"
#include "pack_http.h"
#include <limits.h>

#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
#include "packs/content.audit-log/native/audit_log.h"
#endif

#define RULE_LIMIT 500
#define RULE_BODY_LIMIT 65536
#define RULE_SORT_LIMIT 200
#define RULE_ROW "SELECT id,pack_id,rule_type,rule_key,source_pack,pattern,match_pattern,target_path,source,source_id," \
	"priority,status,warning,compile_status,compile_message,managed_flag,update_time FROM content_route_rule "
#define RULE_GROUP(column) "SELECT " column ",count(*),sum(warning<>'' OR compile_status=0),max(update_time) " \
	"FROM content_route_rule GROUP BY " column " ORDER BY " column
#define RULE_EDIT "pack_id=?1,rule_type=?2,rule_key=?3,source_pack=?1,pattern=?4,match_pattern=?4,target_path=?5,source=?5," \
	"source_id=0,priority=?6,status=?7,warning=?8,compile_status=1,compile_message='',managed_flag=1,update_time=?9"

enum RuleSQL { RULE_LIST, RULE_WARNINGS, RULE_COUNTS, RULE_PACK_STATS, RULE_TYPE_STATS,
	RULE_SAVE, RULE_UPDATE, RULE_STATUS, RULE_SORT, RULE_SQL_COUNT };

static const char* const RuleQueries[RULE_SQL_COUNT] = {
	[RULE_LIST] = RULE_ROW "WHERE (?1='' OR pack_id=?1 OR source_pack=?1) AND (?2='' OR rule_type=?2) "
		"AND (?3=999 OR status=?3) AND (?4=0 OR warning<>'' OR compile_status=0) "
		"AND (?5='' OR rule_key LIKE '%'||?5||'%' OR pattern LIKE '%'||?5||'%' OR match_pattern LIKE '%'||?5||'%' "
		"OR target_path LIKE '%'||?5||'%' OR source LIKE '%'||?5||'%' OR warning LIKE '%'||?5||'%' OR compile_message LIKE '%'||?5||'%') "
		"ORDER BY rule_type,pack_id,priority,id LIMIT ?6",
	[RULE_WARNINGS] = "SELECT pack_id,rule_type,id,rule_key,coalesce(nullif(compile_message,''),warning) FROM content_route_rule "
		"WHERE warning<>'' OR compile_status=0 ORDER BY priority,id LIMIT ?1",
	[RULE_COUNTS] = "SELECT count(*),coalesce(sum(status=1),0),coalesce(sum(status<>1),0),"
		"coalesce(sum(warning<>'' OR compile_status=0),0),coalesce(max(update_time),0) FROM content_route_rule",
	[RULE_PACK_STATS] = RULE_GROUP("pack_id"),
	[RULE_TYPE_STATS] = RULE_GROUP("rule_type"),
	[RULE_SAVE] = "INSERT INTO content_route_rule(pack_id,rule_type,rule_key,source_pack,pattern,match_pattern,target_path,source,"
		"priority,status,warning,managed_flag,update_time) VALUES(?1,?2,?3,?1,?4,?4,?5,?5,?6,?7,?8,1,?9) "
		"ON CONFLICT(pack_id,rule_type,rule_key) DO UPDATE SET " RULE_EDIT " WHERE managed_flag=1 RETURNING id",
	[RULE_UPDATE] = "UPDATE content_route_rule SET " RULE_EDIT " WHERE id=?10 AND managed_flag=1 RETURNING id",
	[RULE_STATUS] = "UPDATE content_route_rule SET status=?2,update_time=?3,"
		"compile_status=CASE WHEN ?2=1 THEN 1 ELSE compile_status END,compile_message=CASE WHEN ?2=1 THEN '' ELSE compile_message END "
		"WHERE id=?1 AND managed_flag=1",
	[RULE_SORT] = "UPDATE content_route_rule SET priority=?2,update_time=?3 WHERE id=?1 AND managed_flag=1"
};

static struct {
	sqlite3* db;
	sqlite3_stmt* sql[RULE_SQL_COUNT];
	char* prefix;
} Admin;

static const char* const RuleCountKeys[] = {"totalCount", "enabledCount", "disabledCount", "warningCount", "lastUpdateTime"};
static const char* const RuleKeys[] = {"id", "packId", "ruleType", "ruleKey", "sourcePack", "pattern", "matchPattern",
	"targetPath", "source", "sourceId", "priority", "status", "warning", "compileStatus", "compileMessage", "managedFlag", "updateTime"};

static bool Rule_Counts(xvalue* counts)
{
	sqlite3_stmt* stmt = Admin.sql[RULE_COUNTS];
	bool ok = counts && sqlite3_step(stmt) == SQLITE_ROW && Pack_ReadColumns(counts, stmt, RuleCountKeys, 5, 0) &&
		Pack_SetTime(counts, "lastUpdateTimeText", sqlite3_column_int64(stmt, 4));
	Pack_Reset(stmt);
	return ok;
}

static bool Rule_Mounted(xvalue* data)
{
	xvalue* packs = ValueObject();
	bool ok = packs && ValueSetBool(packs, "slug", RouteRules_Provider("slug") != NULL) &&
		ValueSetBool(packs, "redirect", RouteRules_Provider("redirect") != NULL) &&
		ValueSetBool(packs, "static", RouteRules_Provider("static") != NULL) && ValueSetRef(data, "packsMounted", packs);
	xrtValueRelease(packs);
	return ok;
}

static bool Rule_PlanProvider(xvalue* data, const char* field, const char* type)
{
	const ContentRouteRuleProvider* provider = RouteRules_Provider(type);
	xvalue* info = ValueObject();
	char* pattern = provider ? RouteRules_DefaultPattern(provider) : NULL;
	bool ok = info && (!provider || pattern) && ValueSetBool(info, "enabled", provider && provider->enabled) &&
		ValueSetText(info, "packId", provider ? provider->package : "") &&
		ValueSetText(info, "routePrefix", provider ? provider->prefix : "") && ValueSetText(info, "dynamicPattern", pattern) &&
		ValueSetText(info, "source", provider ? provider->description : "") && ValueSetRef(data, field, info);
	xrtFree(pattern);
	xrtValueRelease(info);
	return ok;
}

static void Rule_Plan(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	const ContentRouteRuleProvider* files = RouteRules_Provider("static");
	xvalue* reply = ValueObject(), *data = ValueObject(), *counts = ValueObject(), *staticRules = ValueObject();
	xvalue* artifacts = ValueArray();
	int limit = Pack_Limit(Pack_Query(req, "limit", RULE_LIMIT), RULE_LIMIT, RULE_LIMIT);
	bool ok = reply && data && Rule_Counts(counts) && staticRules && Rule_Mounted(data) &&
		Rule_PlanProvider(data, "slug", "slug") && Rule_PlanProvider(data, "redirect", "redirect") &&
		ValueSetBool(staticRules, "enabled", files != NULL) && ValueSetText(staticRules, "outputPrefix", files ? files->prefix : "") &&
		ValueSetText(staticRules, "packId", files ? files->package : "") &&
		artifacts && (!files || !files->list || files->list(artifacts, limit, 999, NULL)) &&
		ValueSetRef(staticRules, "rules", artifacts) && ValueSetInt(staticRules, "limit", limit) &&
		ValueSetInt(staticRules, "maxListRows", RULE_LIMIT) && ValueSetText(staticRules, "ruleSource", "content.static static_rule.pathPattern") &&
		ValueSetRef(data, "staticRule", staticRules) && ValueSetBool(data, "persistedStaticRules", files != NULL) &&
		ValueSetText(data, "routeMode", "static-first dynamic-second") &&
		ValueSetText(data, "hotPathPolicy", "static routes precede the precompiled dynamic matcher") &&
		ValueSetBool(data, "unifiedRulePlan", true) && ValueSetBool(data, "independentRouteRuleStore", true) &&
		ValueSetInt(data, "syncedRouteRules", 0) && ValueSetInt(data, "persistedRouteRules", ValueInt(counts, "totalCount")) &&
		ValueSetInt(data, "runtimeRouteCount", RouteRules_ActiveCount()) && ValueSetRef(reply, "data", data);
	xrtValueRelease(staticRules);
	xrtValueRelease(artifacts);
	xrtValueRelease(counts);
	xrtValueRelease(data);
	Pack_Reply(resp, 200, reply, ok, ok ? "ok" : "could not read route plan");
}

static void Rule_Validate(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	const char* const keys[] = {"packId", "ruleType", "ruleId", "ruleKey", "warning"};
	int limit = Pack_Limit(Pack_Query(req, "limit", RULE_LIMIT), RULE_LIMIT, RULE_LIMIT);
	xvalue* reply = ValueObject(), *data = ValueObject(), *warnings = ValueArray(), *counts = ValueObject();
	sqlite3_stmt* stmt = Admin.sql[RULE_WARNINGS];
	bool ok = reply && data && warnings && Rule_Counts(counts) && Rule_Mounted(data) &&
		Pack_BindInt(stmt, 1, limit) && Pack_ReadRows(stmt, warnings, keys, 5, 27u);
	Pack_Reset(stmt);
	int routes = 0;
	XAdminDynamicRoutePlan plan = ok ? RouteRules_Prepare(false, &routes) : NULL;
	ok = ok && ValueSetBool(data, "runtimeValid", plan != NULL);
	if (ok && !plan) ok = ValueSetText(data, "routeRefreshError", "dynamic routes conflict, are invalid, or exceed host capacity");
	XAdmin_ReleaseDynamicRouteGroup(plan);
	const ContentRouteRuleProvider* files = RouteRules_Provider("static");
	xvalue* staticRows = files && files->list ? ValueArray() : NULL;
	ok = ok && (!files || !files->list || (staticRows && files->list(staticRows, limit, 999, NULL)));
	ok = ok && ValueSetInt(reply, "warningCount", ValueInt(counts, "warningCount")) &&
		ValueSetInt(data, "warningCount", ValueInt(counts, "warningCount")) &&
		ValueSetBool(data, "adminTimeOnly", true) && ValueSetText(data, "hotPathPolicy", "stored diagnostics are read by the admin API") &&
		ValueSetInt(data, "limit", limit) && ValueSetInt(data, "maxListRows", RULE_LIMIT) &&
		ValueSetInt(data, "checkedStaticRules", ValueCount(staticRows)) &&
		ValueSetInt(data, "syncedRouteRules", 0) && ValueSetInt(data, "persistedRouteRules", ValueInt(counts, "totalCount")) &&
		ValueSetBool(data, "independentRouteRuleStore", true) && ValueSetRef(data, "warnings", warnings) && ValueSetRef(reply, "data", data);
	xrtValueRelease(counts);
	xrtValueRelease(staticRows);
	xrtValueRelease(warnings);
	xrtValueRelease(data);
	Pack_Reply(resp, 200, reply, ok, ok ? "ok" : "could not read route diagnostics");
}

static void Rule_List(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	char pack[128], type[64], keyword[512];
	if (xsReqQueryValue(req, "packId", pack, sizeof(pack)) <= 0) xsReqQueryValue(req, "sourcePack", pack, sizeof(pack));
	xsReqQueryValue(req, "ruleType", type, sizeof(type));
	xsReqQueryValue(req, "keyword", keyword, sizeof(keyword));
	int64 status = Pack_Query(req, "status", 999);
	bool warn = Pack_Query(req, "warningOnly", 0) != 0;
	int limit = Pack_Limit(Pack_Query(req, "limit", RULE_LIMIT), RULE_LIMIT, RULE_LIMIT);
	sqlite3_stmt* stmt = Admin.sql[RULE_LIST];
	xvalue* reply = ValueObject(), *rows = ValueArray();
	bool ok = reply && rows && Pack_BindText(stmt, 1, pack) && Pack_BindText(stmt, 2, type) &&
		Pack_BindInt(stmt, 3, status) && Pack_BindInt(stmt, 4, warn) && Pack_BindText(stmt, 5, keyword) && Pack_BindInt(stmt, 6, limit);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		const unsigned text = 0x1feu | (1u << 12) | (1u << 14);
		ok = row && Pack_ReadColumns(row, stmt, RuleKeys, sizeof(RuleKeys) / sizeof(*RuleKeys), text) &&
			Pack_SetTime(row, "updateTimeText", sqlite3_column_int64(stmt, 16)) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	Pack_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetRef(reply, "data", rows) && ValueSetInt(reply, "limit", limit) &&
		ValueSetInt(reply, "maxListRows", RULE_LIMIT) && ValueSetInt(reply, "syncedRouteRules", 0) &&
		ValueSetBool(reply, "warningOnly", warn) && ValueSetBool(reply, "adminTimeOnly", true) &&
		ValueSetText(reply, "sourcePack", pack) && ValueSetText(reply, "keyword", keyword);
	xrtValueRelease(rows);
	Pack_Reply(resp, 200, reply, ok, ok ? "ok" : "could not list route rules");
}

static bool Rule_Group(sqlite3_stmt* stmt, xvalue* rows, const char* key)
{
	const char* const keys[] = {key, "count", "warningCount", "lastUpdateTime"};
	int rc;
	bool ok = rows != NULL;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = row && Pack_ReadColumns(row, stmt, keys, 4, 1) &&
			Pack_SetTime(row, "lastUpdateTimeText", sqlite3_column_int64(stmt, 3)) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	Pack_Reset(stmt);
	return ok && rc == SQLITE_DONE;
}

static void Rule_Stats(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	xvalue* reply = ValueObject(), *data = ValueObject(), *packs = ValueArray(), *types = ValueArray();
	bool ok = reply && Rule_Counts(data) && Rule_Group(Admin.sql[RULE_PACK_STATS], packs, "packId") &&
		Rule_Group(Admin.sql[RULE_TYPE_STATS], types, "ruleType") &&
		ValueSetInt(data, "syncedRouteRules", 0) && ValueSetInt(data, "syncLimit", RULE_LIMIT) &&
		ValueSetBool(data, "adminTimeOnly", true) && ValueSetRef(data, "packStats", packs) &&
		ValueSetRef(data, "ruleTypeStats", types) && ValueSetRef(reply, "data", data);
	xrtValueRelease(types);
	xrtValueRelease(packs);
	xrtValueRelease(data);
	Pack_Reply(resp, 200, reply, ok, ok ? "ok" : "could not read route rule stats");
}

static bool Rule_Audit(int64 id, const char* action, const char* detail, XS_RequestObject req, xvalue* session)
{
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
	return AuditLog_Record("content_route_rule", id, action, detail, NULL, req, session);
#else
	(void)id; (void)action; (void)detail; (void)req; (void)session;
	return true;
#endif
}

static const char* Rule_Text(const xvalue* input, const char* key, const char* alias)
{
	const char* text = ValueText(input, key);
	if ((!text || !text[strspn(text, " \t\r\n")]) && alias) text = ValueText(input, alias);
	return text ? text : "";
}

static const char* Rule_Warning(const char* pattern, const char* target)
{
	const char* path = pattern + (*pattern == '^');
	if (!strncmp(path, "/admin", 6) || !strncmp(path, "/api", 4) ||
		!strncmp(target, "/admin", 6) || !strncmp(target, "/api", 4)) return "rule may overlap backend/API prefix";
	if (!strcmp(path, "/(.*)$") || !strcmp(path, "/([^/]+)$") || !strncmp(path, "/{*", 3))
		return "rule pattern matches a broad range of paths";
	if (strstr(path, "/static") || strstr(path, "/uploads") || strstr(target, "/static") || strstr(target, "/uploads"))
		return "rule may overlap static resources";
	return "";
}

static bool Rule_Reserved(const char* path)
{
	return !strcmp(path, "/admin") || !strcmp(path, "/api") || !strncmp(path, Admin.prefix, strlen(Admin.prefix));
}

static void Rule_Save(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = Pack_Body(req, resp, RULE_BODY_LIMIT, "route rule request body is too large");
	if (!input) return;
	const char* type = Rule_Text(input, "ruleType", NULL), *pack = Rule_Text(input, "sourcePack", "packId");
	const char* key = Rule_Text(input, "ruleKey", NULL), *pattern = Rule_Text(input, "matchPattern", "pattern");
	const char* target = Rule_Text(input, "targetPath", "source"), *error = NULL;
	const ContentRouteRuleProvider* provider = RouteRules_Provider(type);
	int64 id = ValueInt(input, "id"), priority = ValueInt(input, "priority"), status = ValueInt(input, "status") != 0;
	if (!provider || strcmp(provider->package, pack)) error = "ruleType and sourcePack must name a mounted provider";
	else if (!key[strspn(key, " \t\r\n")] || strlen(key) > 512) error = "ruleKey is required and must fit 512 bytes";
	else if (strlen(pattern) > 1024 || strlen(target) > 1024) error = "route rule path is too long";
	else if (priority < INT_MIN || priority > INT_MAX) error = "priority out of range";
	else if (Rule_Reserved(*target ? target : key)) error = "route rule conflicts with an existing static route";
	else error = RouteRules_ValidatePattern(type, pattern);
	xvalue* reply = ValueObject();
	if (!reply || error || !Pack_Exec(Admin.db, "BEGIN IMMEDIATE")) {
		xrtValueRelease(input);
		if (reply && error) {
			ValueSetInt(reply, "compileStatus", 0);
			ValueSetText(reply, "compileMessage", error);
		}
		Pack_Reply(resp, 200, reply, false, error ? error : "could not start route rule transaction");
		return;
	}
	bool editing = id > 0;
	sqlite3_stmt* stmt = Admin.sql[editing ? RULE_UPDATE : RULE_SAVE];
	const char* warning = Rule_Warning(pattern, target);
	bool ok = Pack_BindText(stmt, 1, pack) && Pack_BindText(stmt, 2, type) && Pack_BindText(stmt, 3, key) &&
		Pack_BindText(stmt, 4, pattern) && Pack_BindText(stmt, 5, target) && Pack_BindInt(stmt, 6, priority) &&
		Pack_BindInt(stmt, 7, status) && Pack_BindText(stmt, 8, warning) && Pack_BindInt(stmt, 9, xrtNow()) &&
		(!editing || Pack_BindInt(stmt, 10, id)) && sqlite3_step(stmt) == SQLITE_ROW;
	if (ok) { id = sqlite3_column_int64(stmt, 0); ok = sqlite3_step(stmt) == SQLITE_DONE; }
	Pack_Reset(stmt);
	xvalue* rows = ValueArray(), *row = ValueObject();
	ok = ok && rows && row && ValueSetInt(row, "id", id) && ValueSetText(row, "packId", pack) &&
		ValueSetText(row, "sourcePack", pack) && ValueSetText(row, "ruleType", type) && ValueSetText(row, "ruleKey", key) &&
		ValueSetText(row, "matchPattern", pattern) && ValueSetText(row, "targetPath", target) && ValueSetInt(row, "priority", priority) &&
		ValueSetInt(row, "status", status) && ValueSetText(row, "warning", warning) && ValueSetInt(row, "managedFlag", 1) &&
		ValueSetInt(row, "compileStatus", 1) && ValueSetText(row, "compileMessage", "") && ValueArrayRef(rows, row) &&
		ValueSetRef(reply, "rows", rows) && ValueSetInt(reply, "id", id) && ValueSetInt(reply, "compileStatus", 1) &&
		ValueSetText(reply, "warning", warning) && Rule_Audit(id, editing ? "route-rule.update" : "route-rule.create", key, req, session);
	ok = RouteRules_Commit(reply, ok, false);
	if (!ok) {
		xrtValueObjectRemove(reply, XRT_STR_LITERAL("rows"));
		xrtValueObjectRemove(reply, XRT_STR_LITERAL("id"));
		ValueSetInt(reply, "compileStatus", 0);
		const char* refresh = ValueText(reply, "routeRefreshError");
		ValueSetText(reply, "compileMessage", refresh ? refresh : "could not save route rule");
	}
	xrtValueRelease(row);
	xrtValueRelease(rows);
	xrtValueRelease(input);
	Pack_Reply(resp, 200, reply, ok, ok ? "saved" : "route rule save rejected");
}

static bool Rule_Change(sqlite3_stmt* stmt, int64 id, int64 value)
{
	return Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindInt(stmt, 2, value) && Pack_BindInt(stmt, 3, xrtNow()));
}

static bool Rule_AddChange(xvalue* rows, int64 id, const char* field, int64 value, bool changed)
{
	xvalue* row = ValueObject();
	bool ok = row && ValueSetInt(row, "id", id) && ValueSetInt(row, field, value) &&
		ValueSetText(row, "result", changed ? "updated" : "skipped") && ValueArrayRef(rows, row);
	xrtValueRelease(row);
	return ok;
}

static void Rule_Status(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = Pack_Body(req, resp, RULE_BODY_LIMIT, "route rule request body is too large");
	if (!input) return;
	int64 id = ValueInt(input, "id"), status = ValueInt(input, "status") != 0;
	xrtValueRelease(input);
	if (id <= 0 || !Pack_Exec(Admin.db, "BEGIN IMMEDIATE")) {
		Pack_Reply(resp, 200, NULL, false, "editable rule id is required or transaction could not start");
		return;
	}
	xvalue* reply = ValueObject(), *rows = ValueArray();
	bool ok = reply && rows && Rule_Change(Admin.sql[RULE_STATUS], id, status) && sqlite3_changes(Admin.db) == 1 &&
		Rule_AddChange(rows, id, "status", status, true) && ValueSetRef(reply, "rows", rows) &&
		Rule_Audit(id, "route-rule.status", status ? "enabled" : "disabled", req, session);
	ok = RouteRules_Commit(reply, ok, false);
	if (!ok) xrtValueObjectRemove(reply, XRT_STR_LITERAL("rows"));
	xrtValueRelease(rows);
	Pack_Reply(resp, 200, reply, ok, ok ? "updated" : "route rule status change rejected");
}

static void Rule_Sort(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = Pack_Body(req, resp, RULE_BODY_LIMIT, "route rule request body is too large");
	if (!input) return;
	xvalue* items = ValueGet(input, "items");
	if (xrtValueType(items) != XVALUE_ARRAY || !Pack_Exec(Admin.db, "BEGIN IMMEDIATE")) {
		xrtValueRelease(input);
		Pack_Reply(resp, 200, NULL, false, "items array is required or transaction could not start");
		return;
	}
	xvalue* reply = ValueObject(), *rows = ValueArray();
	size_t count = ValueCount(items);
	if (count > RULE_SORT_LIMIT) count = RULE_SORT_LIMIT;
	int updated = 0;
	bool ok = reply && rows;
	for (size_t i = 0; ok && i < count; i++) {
		const xvalue* row = xrtValueArrayGet(items, i);
		int64 id = ValueInt(row, "id"), priority = ValueInt(row, "priority");
		if (id > 0) ok = priority >= INT_MIN && priority <= INT_MAX && Rule_Change(Admin.sql[RULE_SORT], id, priority);
		bool changed = ok && id > 0 && sqlite3_changes(Admin.db) == 1;
		if (changed) updated++;
		ok = ok && Rule_AddChange(rows, id, "priority", priority, changed);
	}
	ok = ok && ValueSetInt(reply, "updatedCount", updated) && ValueSetInt(reply, "limit", RULE_SORT_LIMIT) &&
		ValueSetRef(reply, "rows", rows) && (!updated || Rule_Audit(0, "route-rule.sort", "batch priority update", req, session));
	ok = RouteRules_Commit(reply, ok, false);
	if (!ok) {
		xrtValueObjectRemove(reply, XRT_STR_LITERAL("rows"));
		ValueSetInt(reply, "updatedCount", 0);
	}
	xrtValueRelease(rows);
	xrtValueRelease(input);
	Pack_Reply(resp, 200, reply, ok, ok ? "updated" : "route rule sorting rejected");
}

static void Rule_Refresh(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	xvalue* input = Pack_Body(req, resp, RULE_BODY_LIMIT, "route rule request body is too large");
	if (!input) return;
	int limit = Pack_Limit(ValueInt(input, "limit"), RULE_LIMIT, RULE_LIMIT);
	xrtValueRelease(input);
	if (!Pack_Exec(Admin.db, "BEGIN IMMEDIATE")) {
		Pack_Reply(resp, 200, NULL, false, "could not start route rule refresh");
		return;
	}
	int synced = 0;
	xvalue* reply = ValueObject(), *counts = ValueObject();
	bool ok = reply && Rule_Counts(counts);
	int64 before = ValueInt(counts, "totalCount");
	ok = ok && RouteRules_Sync(&synced) && Rule_Counts(counts) && ValueSetInt(reply, "beforeCount", before) &&
		ValueSetInt(reply, "afterCount", ValueInt(counts, "totalCount")) && ValueSetInt(reply, "syncedRouteRules", synced) &&
		ValueSetInt(reply, "limit", limit) && ValueSetInt(reply, "maxListRows", RULE_LIMIT) &&
		ValueSetBool(reply, "adminTimeOnly", true) && ValueSetText(reply, "hotPathPolicy", "the host uses the precompiled dynamic matcher");
	ok = RouteRules_Commit(reply, ok, false);
	if (!ok) {
		ValueSetInt(reply, "syncedRouteRules", 0);
		ValueSetInt(reply, "afterCount", before);
	}
	xrtValueRelease(counts);
	Pack_Reply(resp, 200, reply, ok, ok ? "route rule snapshot refreshed" : "route rule refresh rejected");
}

bool RouteRules_AdminStart(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	Admin.db = db;
	Admin.prefix = xrtFormat("/admin/api/plugin/%s/route-rule/", xid);
	if (!Admin.prefix) return false;
	for (size_t i = 0; i < RULE_SQL_COUNT; i++) {
		Admin.sql[i] = XP_SQL(db, RuleQueries[i]);
		if (!Admin.sql[i]) return false;
	}
	const struct { const char* endpoint; void* handler; } handlers[] = {
		{"plan", Rule_Plan}, {"validate", Rule_Validate}, {"list", Rule_List}, {"stats", Rule_Stats},
		{"save", Rule_Save}, {"status", Rule_Status}, {"sort", Rule_Sort}, {"refresh", Rule_Refresh}
	};
	for (size_t i = 0; i < sizeof(handlers) / sizeof(*handlers); i++) {
		char* path = xrtFormat("%s%s", Admin.prefix, handlers[i].endpoint);
		XAdminRouteDecl route = {.path = path, .proc = handlers[i].handler, .need_auth = true, .admin_only = true};
		bool ok = path && XAdmin_RegisterRoute(handle, &route, NULL) == 0;
		xrtFree(path);
		if (!ok) return false;
	}
	return true;
}

void RouteRules_AdminStop(void)
{
	for (size_t i = 0; i < RULE_SQL_COUNT; i++) sqlite3_finalize(Admin.sql[i]);
	xrtFree(Admin.prefix);
	memset(&Admin, 0, sizeof(Admin));
}
