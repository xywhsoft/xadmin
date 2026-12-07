#include "static_internal.h"

#define STATIC_RULE_COLUMNS "id,name,path_pattern,template_name,status,create_time,update_time"

enum StaticRuleStatement {STATIC_RULE_LIST, STATIC_RULE_NEW, STATIC_RULE_EDIT, STATIC_RULE_DELETE,
	STATIC_RULE_SOURCE, STATIC_RULE_PRUNE, STATIC_RULE_SNAPSHOT, STATIC_RULE_STATEMENT_COUNT};

static sqlite3_stmt* RuleSQL[STATIC_RULE_STATEMENT_COUNT];

bool StaticRules_Start(sqlite3* db)
{
	static const char* const sql[] = {
		[STATIC_RULE_LIST] = "SELECT " STATIC_RULE_COLUMNS " FROM static_rule WHERE (?2=999 OR status=?2) "
			"AND (?3='' OR instr(lower(path_pattern),lower(?3))>0) ORDER BY status DESC,id DESC LIMIT ?1",
		[STATIC_RULE_NEW] = "INSERT INTO static_rule(name,path_pattern,template_name,status,create_time,update_time) "
			"VALUES(?1,?2,?3,?4,?5,?5)",
		[STATIC_RULE_EDIT] = "UPDATE static_rule SET name=?1,path_pattern=?2,template_name=?3,status=?4,update_time=?5 WHERE id=?6",
		[STATIC_RULE_DELETE] = "DELETE FROM static_rule WHERE id=?1",
		[STATIC_RULE_SOURCE] = "SELECT id,path_pattern,status,update_time FROM static_rule ORDER BY id"
	};
	for (size_t i = 0; i < sizeof(sql) / sizeof(*sql); i++)
		if (!(RuleSQL[i] = XP_SQL(db, sql[i]))) return false;
	return true;
}

void StaticRules_Stop(void)
{
	for (size_t i = 0; i < STATIC_RULE_STATEMENT_COUNT; i++) sqlite3_finalize(RuleSQL[i]);
	memset(RuleSQL, 0, sizeof(RuleSQL));
}

/* RouteRules creates the shared table after package startup. Prepare these
 * statements at the first shared snapshot, then retain them until unload. */
static bool StaticRules_OpenSnapshot(void)
{
	if (RuleSQL[STATIC_RULE_PRUNE] && RuleSQL[STATIC_RULE_SNAPSHOT]) return true;
	RuleSQL[STATIC_RULE_PRUNE] = XP_SQL(StaticPack.db, "DELETE FROM content_route_rule "
		"WHERE pack_id='content.static' AND rule_type='static-path' AND managed_flag=0 "
		"AND NOT EXISTS(SELECT 1 FROM static_rule WHERE id=content_route_rule.source_id)");
	RuleSQL[STATIC_RULE_SNAPSHOT] = XP_SQL(StaticPack.db, "INSERT INTO content_route_rule"
		"(pack_id,rule_type,rule_key,source_pack,pattern,match_pattern,target_path,source,source_id,status,warning,update_time) "
		"VALUES('content.static','static-path',?1,'content.static',?2,?2,?2,'content.static static_rule.pathPattern',?3,?4,?5,?6) "
		"ON CONFLICT(pack_id,rule_type,rule_key) DO UPDATE SET pattern=excluded.pattern,match_pattern=excluded.match_pattern,"
		"target_path=excluded.target_path,status=excluded.status,warning=excluded.warning,update_time=excluded.update_time "
		"WHERE managed_flag=0 AND (pattern<>excluded.pattern OR status<>excluded.status OR warning<>excluded.warning)");
	return RuleSQL[STATIC_RULE_PRUNE] && RuleSQL[STATIC_RULE_SNAPSHOT];
}

bool StaticRules_Snapshots(int* count)
{
	*count = 0;
	if (!StaticRules_OpenSnapshot() || !Pack_Done(RuleSQL[STATIC_RULE_PRUNE], true)) return false;
	sqlite3_stmt* scan = RuleSQL[STATIC_RULE_SOURCE], *save = RuleSQL[STATIC_RULE_SNAPSHOT];
	bool ok = true;
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(scan)) == SQLITE_ROW) {
		int64 id = sqlite3_column_int64(scan, 0);
		const char* pattern = (const char*)sqlite3_column_text(scan, 1);
		char key[40];
		snprintf(key, sizeof(key), "static:%lld", (long long)id);
		ok = Pack_Done(save, Pack_BindText(save, 1, key) && Pack_BindText(save, 2, pattern) &&
			Pack_BindInt(save, 3, id) && Pack_BindInt(save, 4, sqlite3_column_int64(scan, 2)) &&
			Pack_BindText(save, 5, Static_PathWarning(pattern)) && Pack_BindInt(save, 6, sqlite3_column_int64(scan, 3)));
		if (ok) (*count)++;
	}
	Pack_Reset(scan);
	return ok && rc == SQLITE_DONE;
}

bool StaticRules_Collect(xvalue* rows, int limit, int64 status, const char* pattern)
{
	static const char* const cols[] = {"id", "name", "pathPattern", "templateName", "status", "createTime", "updateTime"};
	sqlite3_stmt* stmt = RuleSQL[STATIC_RULE_LIST];
	bool ok = rows && Pack_BindInt(stmt, 1, limit) && Pack_BindInt(stmt, 2, status) && Pack_BindText(stmt, 3, pattern);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		const char* warning = Static_PathWarning((const char*)sqlite3_column_text(stmt, 2));
		xvalue* row = ValueObject();
		ok = row && Pack_ReadColumns(row, stmt, cols, 7, 14) &&
			Pack_SetTime(row, "createTimeText", sqlite3_column_int64(stmt, 5)) &&
			Pack_SetTime(row, "updateTimeText", sqlite3_column_int64(stmt, 6)) &&
			(!warning || ValueSetText(row, "warning", warning)) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	Pack_Reset(stmt);
	return ok && rc == SQLITE_DONE;
}

void StaticRules_List(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET) || !StaticPack_Authorized(resp, session, "static.view")) return;
	int maximum = StaticPack.options.listRows, limit = Pack_Limit(Pack_Query(req, "limit", 0), maximum, maximum);
	int64 status = Pack_Query(req, "status", 999);
	char pattern[256] = {0};
	xsReqQueryValue(req, "pathPattern", pattern, sizeof(pattern));
	xvalue* reply = ValueObject(), *rows = ValueArray();
	bool ok = reply && rows && StaticRules_Collect(rows, limit, status, pattern) && ValueSetRef(reply, "data", rows) &&
		ValueSetInt(reply, "limit", limit) && ValueSetInt(reply, "maxListRows", maximum) &&
		ValueSetText(reply, "pathPatternFilter", pattern) && (status == 999 || ValueSetInt(reply, "statusFilter", status));
	xrtValueRelease(rows);
	Pack_Reply(resp, 200, reply, ok, ok ? "ok" : "could not list static rules");
}

static xvalue* StaticRules_Input(XS_RequestObject req, XS_ResponseObject resp, xvalue* session, const char* grant)
{
	if (!StaticPack_Authorized(resp, session, grant)) return NULL;
	return Pack_Body(req, resp, StaticPack.options.requestBytes, "static request body is too large");
}

void StaticRules_Save(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = StaticRules_Input(req, resp, session, "static.manage");
	if (!input) return;
	const char* name = ValueText(input, "name"), *pattern = ValueText(input, "pathPattern"), *templateName = ValueText(input, "templateName");
	int64 id = ValueInt(input, "id"), status = ValueHas(input, "status") ? ValueInt(input, "status") != 0 : 1;
	bool add = id <= 0;
	char* validTemplate = Static_TemplatePath(templateName);
	const char* error = !name || !*name || strlen(name) > 240 ? "valid name is required" :
		(pattern && strlen(pattern) > 240) || !validTemplate ? "invalid static rule path or template" : NULL;
	xrtFree(validTemplate);
	xvalue* reply = ValueObject();
	if (!error && (!reply || !Pack_Exec(StaticPack.db, "BEGIN IMMEDIATE"))) error = "could not start static rule save";
	if (!error) {
		sqlite3_stmt* stmt = RuleSQL[add ? STATIC_RULE_NEW : STATIC_RULE_EDIT];
		bool ok = Pack_Done(stmt, Pack_BindText(stmt, 1, name) && Pack_BindText(stmt, 2, pattern) &&
			Pack_BindText(stmt, 3, templateName) && Pack_BindInt(stmt, 4, status) && Pack_BindInt(stmt, 5, xrtNow()) &&
			(add || Pack_BindInt(stmt, 6, id))) && sqlite3_changes(StaticPack.db) == 1;
		if (ok && add) id = sqlite3_last_insert_rowid(StaticPack.db);
		const char* warning = Static_PathWarning(pattern);
		int synced;
		ok = ok && ValueSetInt(reply, "id", id) && (!warning || ValueSetText(reply, "warning", warning)) &&
			StaticRules_Snapshots(&synced) && StaticPack_Audit("static_rule", id, add ? "static.rule.create" : "static.rule.update", name, req, session);
		if (!Pack_Commit(StaticPack.db, ok)) error = "static rule save rolled back";
	}
	xrtValueRelease(input);
	if (error) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, !error, error ? error : "saved");
}

void StaticRules_Delete(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = StaticRules_Input(req, resp, session, "static.manage");
	if (!input) return;
	int64 id = ValueInt(input, "id");
	xrtValueRelease(input);
	bool ok = id > 0 && Pack_Exec(StaticPack.db, "BEGIN IMMEDIATE");
	if (ok) {
		sqlite3_stmt* stmt = RuleSQL[STATIC_RULE_DELETE];
		int synced;
		ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, id)) && sqlite3_changes(StaticPack.db) == 1 &&
			StaticRules_Snapshots(&synced) && StaticPack_Audit("static_rule", id, "static.rule.delete", "delete static rule", req, session);
		ok = Pack_Commit(StaticPack.db, ok);
	}
	Pack_Reply(resp, 200, NULL, ok, ok ? "deleted" : "static rule not found or could not be deleted");
}

void StaticRules_Preview(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = StaticRules_Input(req, resp, session, "static.view");
	if (!input) return;
	const char* pattern = ValueText(input, "pathPattern"), *path = ValueText(input, "path"), *templateName = ValueText(input, "templateName");
	int64 target = ValueInt(input, "targetId");
	int status;
	xvalue* item = Content_ReadPublicDetail(target, NULL, NULL, &status);
	char* relative = ((path && *path) || (pattern && *pattern)) ? Static_OutputPath(path, pattern, StaticPack.options.outputDir,
		StaticPack.artifacts.urlPrefix, target > 0 ? target : 1, item) : NULL;
	char* url = StaticArtifacts_Url(&StaticPack.artifacts, relative);
	const char* warning = Static_PathWarning(pattern);
	xvalue* reply = ValueObject(), *data = ValueObject();
	bool ok = url && reply && data && ValueSetBool(data, "adminTimeOnly", true) &&
		ValueSetText(data, "hotPathPolicy", "rule preview is read-only") && ValueSetText(data, "pathPattern", pattern ? pattern : "") &&
		ValueSetText(data, "templateName", templateName ? templateName : "") && ValueSetInt(data, "targetId", target) &&
		ValueSetBool(data, "targetLoaded", item != NULL) && ValueSetText(data, "relativePath", relative) &&
		ValueSetText(data, "artifactUrl", url) && (!warning || ValueSetText(data, "warning", warning)) && ValueSetRef(reply, "data", data);
	xrtFree(url);
	xrtFree(relative);
	xrtValueRelease(item);
	xrtValueRelease(data);
	xrtValueRelease(input);
	Pack_Reply(resp, 200, reply, ok, ok ? "ok" : "invalid static output path");
}
