#include "plugin_support.h"
#include <stdlib.h>

static const char* G_FWRootPath;
static const char* G_FWPrivateDbPath;
static bool G_FWAutoApply = true;
static const char* G_FWSchemaSql =
	"CREATE TABLE IF NOT EXISTS firewall_rules ("
	"id INTEGER PRIMARY KEY AUTOINCREMENT,"
	"protocol TEXT NOT NULL,"
	"port TEXT DEFAULT '',"
	"source_ip TEXT DEFAULT '',"
	"action TEXT NOT NULL,"
	"comment TEXT DEFAULT '',"
	"enabled INTEGER DEFAULT 1"
	");";

XADMIN_EXPORT void XAdmin_PluginSetGlobalData(int idx, void* ptr)
{
	if (idx == XADMIN_GLOBAL_PLUGIN_ROOT_PATH) G_FWRootPath = ptr;
	if (idx == XADMIN_GLOBAL_PLUGIN_PRIVATE_DB_PATH) G_FWPrivateDbPath = ptr;
}

static void FW_SendJson(XS_ResponseObject resp, xvalue* data)
{
	size_t size = 0;
	char* json = xrtJsonStringify(data, false, &size);
	if (json) xsHttpReplyAuto(resp, 200, "Content-Type: application/json\r\nCache-Control: no-store\r\n", json, size);
	xrtFree(json);
	xrtValueRelease(data);
}

static xvalue* FW_CreateResult(bool ok, const char* message)
{
	xvalue* result = ValueObject();
	ValueSetBool(result, "result", ok);
	ValueSetText(result, "message", message);
	return result;
}

static void FW_SendError(XS_ResponseObject resp, const char* message)
{
	FW_SendJson(resp, FW_CreateResult(false, message));
}

bool FW_OpenDb(sqlite3** ppDb)
{
	sqlite3* pDb = NULL;
	int iRet;
	if ( ppDb ) *ppDb = NULL;
	if ( (ppDb == NULL) || (G_FWPrivateDbPath == NULL) || (G_FWPrivateDbPath[0] == '\0') ) return false;
	iRet = sqlite3_open_v2(G_FWPrivateDbPath, &pDb, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, NULL);
	if ( iRet != SQLITE_OK ) {
		if ( pDb ) sqlite3_close(pDb);
		return false;
	}
	sqlite3_busy_timeout(pDb, 3000);
	*ppDb = pDb;
	return true;
}

void FW_CloseDb(sqlite3* pDb)
{
	if ( pDb ) sqlite3_close(pDb);
}

static bool FW_EnsureSchema(void)
{
	sqlite3* pDb = NULL;
	if ( !FW_OpenDb(&pDb) ) return false;
	bool ok = sqlite3_exec(pDb, G_FWSchemaSql, NULL, NULL, NULL) == SQLITE_OK;
	FW_CloseDb(pDb);
	return ok;
}

#ifdef _WIN32

static void FW_Req_ViewPage(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)req; (void)session;
	xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\n",
		"<div style=\"padding:40px;text-align:center;\">"
		"<h3>Firewall management is only available on Linux</h3>"
		"<p>This plugin requires iptables which is not available on Windows.</p>"
		"</div>", 0);
}

static void FW_Unavailable(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)req; (void)session;
	FW_SendError(resp, "Firewall management is only available on Linux");
}
#define FW_API(name) FW_Unavailable

#else
#define FW_API(name) FW_Req_Api##name

/* Fixed programs and arguments. Only validated rule fields enter the filter batch. */
static bool FW_Run(const char* program, const char* const* args, size_t count, xstrview input, xprocessresult* result)
{
	xprocessconfig config;
	xprocessrunoptions options;
	xrtProcessConfigInit(&config);
	config.Program = program;
	config.Args = args;
	config.ArgCount = count;
	xrtProcessRunOptionsInit(&options);
	options.Timeout = 5000;
	options.Input = (xbytesview){(cbytes)input.Data, input.Size};
	bool ok = xrtProcessRun(&config, &options, result) && xrtProcessResultSuccess(result) &&
		result->InputWritten == input.Size && !result->StdoutTruncated;
	if (!ok) printf("[firewall] %s failed (wait=%d, exit=%d, %lld ms)\n",
		program, result->Wait, result->Status.Code, (long long)result->Duration);
	return ok;
}

static bool FW_Number(const char** p, unsigned limit, unsigned* value)
{
	const char* text = *p;
	unsigned n = 0;
	if (*text < '0' || *text > '9') return false;
	if (*text == '0' && text[1] >= '0' && text[1] <= '9') return false;
	do {
		n = n * 10 + (*text++ - '0');
		if (n > limit) return false;
	} while (*text >= '0' && *text <= '9');
	*p = text;
	*value = n;
	return true;
}

/* Use the same validation for submitted and previously stored rows. */
static bool FW_Valid(const char* protocol, const char* port, const char* source, const char* action)
{
	unsigned lo, hi;
	if (!protocol || !action || !port || !source ||
		(strcmp(action, "ACCEPT") && strcmp(action, "DROP") && strcmp(action, "REJECT"))) return false;
	if (strcmp(protocol, "tcp") && strcmp(protocol, "udp")) {
		if (*port || (strcmp(protocol, "icmp") && strcmp(protocol, "all"))) return false;
	} else if (*port) {
		if (!FW_Number(&port, 65535, &lo) || !lo) return false;
		if (*port == ':') {
			port++;
			if (!FW_Number(&port, 65535, &hi) || hi < lo) return false;
		}
		if (*port) return false;
	}
	if (*source) {
		for (int i = 0; i < 4; i++) {
			if (i && *source++ != '.') return false;
			if (!FW_Number(&source, 255, &lo)) return false;
		}
		if (*source == '/') {
			source++;
			if (!FW_Number(&source, 32, &lo)) return false;
		}
	}
	return !*source;
}

static bool FW_Desired(sqlite3* db, int64_t only, xstrbuf* rules)
{
	sqlite3_stmt* stmt = XP_SQL(db, "SELECT id,protocol,coalesce(port,''),coalesce(source_ip,''),action "
		"FROM firewall_rules WHERE enabled=1 AND id BETWEEN ?1 AND ?2 ORDER BY id");
	if (!stmt) return false;
	sqlite3_bind_int64(stmt, 1, only ? only : INT64_MIN);
	sqlite3_bind_int64(stmt, 2, only ? only : INT64_MAX);
	int rc;
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		int64 id = sqlite3_column_int64(stmt, 0);
		const char* proto = (const char*)sqlite3_column_text(stmt, 1);
		const char* port = (const char*)sqlite3_column_text(stmt, 2);
		const char* ip = (const char*)sqlite3_column_text(stmt, 3);
		const char* action = (const char*)sqlite3_column_text(stmt, 4);
		if (id <= 0 || !FW_Valid(proto, port, ip, action) ||
			sqlite3_column_bytes(stmt, 1) != strlen(proto) || sqlite3_column_bytes(stmt, 2) != strlen(port) ||
			sqlite3_column_bytes(stmt, 3) != strlen(ip) || sqlite3_column_bytes(stmt, 4) != strlen(action)) break;
		bool all = !strcmp(proto, "all");
		if (!xrtStrBufAppendFormat(rules, "-A INPUT%s%s%s%s%s%s -m comment --comment xadmin_fw_%lld -j %s\n",
			all ? "" : " -p ", all ? "" : proto, *ip ? " -s " : "", ip, *port ? " --dport " : "", port,
			(long long)id, action)) break;
	}
	sqlite3_finalize(stmt);
	return rc == SQLITE_DONE;
}

/* iptables-save -c emits [packets:bytes] followed by one rule per line.
 * Only exact numeric ownership comments in INPUT belong to this plugin. */
static int64_t FW_Owner(const char* rule)
{
	const char* marker = " -m comment --comment ";
	const char* p = strstr(rule, marker);
	if (!p || memchr(rule, '"', p - rule)) return 0;
	p += strlen(marker);
	bool quoted = *p == '"';
	if (quoted) p++;
	if (strncmp(p, "xadmin_fw_", 10)) return 0;
	p += 10;
	size_t n = strspn(p, "0123456789");
	char id[21];
	if (!n || n >= sizeof(id) || *p == '0') return 0;
	memcpy(id, p, n);
	id[n] = 0;
	p += n;
	if (quoted && *p++ != '"') return 0;
	int64_t value;
	return (!*p || *p == ' ') && XP_Positive(id, &value) ? value : 0;
}

static void FW_StatField(xvalue* row, const char* rule, const char* flag, const char* key, const char* fallback)
{
	const char* text = strstr(rule, flag);
	if (text) text += strlen(flag);
	else text = fallback;
	ValueSetOwn(row, key, xrtValueString(xrtStrViewN(text, strcspn(text, " "))));
}

static bool FW_Snapshot(int64_t only, xstrbuf* rules, xstrbuf* undo, xvalue* stats)
{
	const char* args[] = {"-c", "-t", "filter"};
	xprocessresult output = {0};
	bool ok = FW_Run("iptables-save", args, 3, (xstrview){0}, &output);
	bool filter = false, complete = false;
	unsigned position = 0;
	size_t pos = 0;
	while (ok && pos < output.StdoutSize) {
		char* line = (char*)output.Stdout + pos;
		char* end = memchr(line, '\n', output.StdoutSize - pos);
		if (!end || memchr(line, 0, end - line)) { ok = false; break; }
		pos += (size_t)(end - line) + 1;
		*end = 0;
		if (!strcmp(line, "*filter")) { filter = true; continue; }
		if (filter && !strcmp(line, "COMMIT")) { complete = true; break; }
		if (!filter || !*line || *line == ':' || *line == '#') continue;
		if (*line != '[') { ok = false; break; }
		char* colon = strchr(line, ':');
		char* close = strchr(line, ']');
		if (!colon || !close || colon <= line+1 || close <= colon+1 ||
			line+1+strspn(line+1, "0123456789") != colon || colon+1+strspn(colon+1, "0123456789") != close ||
			strncmp(close + 1, " -A ", 4)) { ok = false; break; }
		if (strncmp(close + 1, " -A INPUT ", 10)) continue;
		position++;
		char* rule = close + 2;
		int64_t id = FW_Owner(rule);
		if (!id || (only && only != id)) continue;
		/* Restore the original position even when external rules are interleaved. */
		if (rules) ok = xrtStrBufAppendFormat(rules, "%s\n", rule) &&
			xrtStrBufAppendFormat(undo, "-I INPUT %u %s\n", position, rule + sizeof("-A INPUT ") - 1);
		if (stats) {
			*colon = *close = 0;
			xvalue* row = ValueObject();
			ValueSetInt(row, "id", id);
			ValueSetText(row, "packets", line + 1);
			ValueSetText(row, "bytes", colon + 1);
			FW_StatField(row, rule, " -p ", "protocol", "all");
			FW_StatField(row, rule, " -s ", "source_ip", "");
			FW_StatField(row, rule, " --dport ", "port", "");
			FW_StatField(row, rule, " -j ", "action", "");
			ok = ValueArrayOwn(stats, row);
		}
	}
	xrtProcessResultUnit(&output);
	return ok && complete;
}

/* One filter commit, independent of the number of rows. Delete by saved rule
 * specification, never by the position of an unrelated or concurrently moved rule. */
static bool FW_Replace(const xstrbuf* before, const xstrbuf* after)
{
	xstrbuf batch = {0};
	bool ok = xrtStrBufAppend(&batch, XRT_STR_LITERAL("*filter\n"));
	size_t offset = batch.Size;
	if (ok && before->Size) ok = xrtStrBufAppend(&batch, xrtStrBufView(before));
	for (size_t i = offset; ok && i < batch.Size; i++)
		if (i == offset || batch.Data[i-1] == '\n') batch.Data[i+1] = 'D';
	const char* args[] = {"--noflush", "--wait", "3"};
	xprocessresult result = {0};
	ok = ok && (!after->Size || xrtStrBufAppend(&batch, xrtStrBufView(after))) &&
		xrtStrBufAppend(&batch, XRT_STR_LITERAL("COMMIT\n")) &&
		FW_Run("iptables-restore", args, 3, xrtStrBufView(&batch), &result);
	xrtProcessResultUnit(&result);
	xrtStrBufFree(&batch);
	return ok;
}

static bool FW_Persist(void)
{
	xprocessresult out = {0};
	bool ok = FW_Run("iptables-save", NULL, 0, (xstrview){0}, &out);
	xstrview text = xrtStrViewN((const char*)out.Stdout, out.StdoutSize);
	size_t filter = ok ? xrtStrFind(text, XRT_STR_LITERAL("*filter\n"), 0) : XRT_NPOS;
	ok = filter != XRT_NPOS && (!filter || text.Data[filter-1] == '\n') &&
		xrtStrFind(text, XRT_STR_LITERAL("\nCOMMIT\n"), filter) != XRT_NPOS &&
		!memchr(out.Stdout, 0, out.StdoutSize) &&
		xrtFileWriteAtomic("/etc/iptables/rules.v4", (xbytesview){out.Stdout, out.StdoutSize});
	xrtProcessResultUnit(&out);
	return ok;
}

static bool FW_Flag(const xvalue* form, int* enabled)
{
	bool value;
	xvalue* field = ValueGet(form, "enabled");
	if (xrtValueGetBool(field, &value)) { *enabled = value; return true; }
	int64_t n;
	if (XP_Int(form, "enabled", 0, 1, &n)) { *enabled = (int)n; return true; }
	const char* text = XP_Text(form, "enabled", 1);
	if (!text || (strcmp(text, "0") && strcmp(text, "1"))) return false;
	*enabled = *text == '1';
	return true;
}

static bool FW_Insert(sqlite3* db, sqlite3_stmt* stmt, const xvalue* row, bool single)
{
	const char* protocol = XP_Text(row, "protocol", 4);
	const char* port = ValueHas(row, "port") ? XP_Text(row, "port", 11) : "";
	const char* source = ValueHas(row, "source_ip") ? XP_Text(row, "source_ip", 18) : "";
	const char* action = XP_Text(row, "action", 6);
	const char* comment = ValueHas(row, "comment") ? XP_Text(row, "comment", SIZE_MAX) : "";
	int enabled = single;
	if (!comment || !FW_Valid(protocol, port, source, action) ||
		(!single && ValueHas(row, "enabled") && !FW_Flag(row, &enabled))) return false;
	const char* fields[] = {protocol, port, source, action, comment};
	for (int i = 0; i < 5; i++)
		if (sqlite3_bind_text(stmt, i+1, fields[i], -1, SQLITE_STATIC) != SQLITE_OK) return false;
	return sqlite3_bind_int(stmt, 6, enabled) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_DONE &&
		sqlite3_changes(db) == 1 && sqlite3_reset(stmt) == SQLITE_OK;
}

static bool FW_Edit(sqlite3* db, const char* action, const xvalue* form, int64_t* only)
{
	bool single = !strcmp(action, "add");
	if (single || !strcmp(action, "save")) {
		xvalue* rules = ValueGet(form, "rules");
		if (!single && (xrtValueType(rules) != XVALUE_ARRAY ||
			sqlite3_exec(db, "DELETE FROM firewall_rules", NULL, NULL, NULL) != SQLITE_OK)) return false;
		sqlite3_stmt* stmt = XP_SQL(db, "INSERT INTO firewall_rules(protocol,port,source_ip,action,comment,enabled) "
			"VALUES(?,?,?,?,?,?)");
		bool ok = stmt != NULL;
		size_t count = single ? 1 : ValueCount(rules);
		for (size_t i = 0; ok && i < count; i++)
			ok = FW_Insert(db, stmt, single ? form : xrtValueArrayGet(rules, i), single);
		sqlite3_finalize(stmt);
		if (ok && single) *only = sqlite3_last_insert_rowid(db);
		if (ok && !single) {
			stmt = XP_SQL(db, "SELECT count(*) FROM firewall_rules");
			ok = stmt && sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int64(stmt, 0) == (int64)count;
			sqlite3_finalize(stmt);
		}
		return ok;
	}
	int64_t id;
	if (!XP_Int(form, "id", 1, INT64_MAX, &id) && !XP_Positive(XP_Text(form, "id", 19), &id)) return false;
	bool remove = !strcmp(action, "delete");
	int enabled = 0;
	if (!remove && (strcmp(action, "toggle") || !FW_Flag(form, &enabled))) return false;
	sqlite3_stmt* stmt = XP_SQL(db, remove ? "DELETE FROM firewall_rules WHERE id=?1" :
		"UPDATE firewall_rules SET enabled=?2 WHERE id=?1");
	if (!stmt) return false;
	sqlite3_bind_int64(stmt, 1, id);
	if (remove) *only = id;
	else sqlite3_bind_int(stmt, 2, enabled);
	return XP_Done(stmt) && sqlite3_changes(db) == 1;
}

/* A private write transaction serializes edits through the final publish.
 * Startup and toggles preserve database order. Add/delete keep other counters. */
static const char* FW_Apply(const char* action, const xvalue* form)
{
	sqlite3* db = NULL;
	xstrbuf before = {0}, after = {0}, undo = {0};
	int64_t only = 0;
	const char* error = "database unavailable";
	if (!FW_OpenDb(&db) || sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) goto done;
	error = "invalid rule or database write failed";
	if ((action && !FW_Edit(db, action, form, &only)) || !FW_Desired(db, only, &after)) goto done;
	error = "could not read live firewall rules";
	if (!FW_Snapshot(only, &before, &undo, NULL)) goto done;
	bool changed = before.Size || after.Size;
	error = "could not apply firewall rules";
	if (changed && !FW_Replace(&before, &after)) goto done;
	bool persisted = !changed || FW_Persist();
	if (persisted && sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) error = NULL;
	else {
		error = "could not persist firewall rules";
		if (changed && (!FW_Replace(&after, &undo) || (persisted && !FW_Persist())))
			error = "firewall rollback failed; check live and saved rules";
	}
done:
	if (db && !sqlite3_get_autocommit(db)) sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
	FW_CloseDb(db);
	xrtStrBufFree(&before);
	xrtStrBufFree(&after);
	xrtStrBufFree(&undo);
	return error;
}

static void FW_Req_ViewPage(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)req; (void)session;
	char* file = xrtPathJoin(G_FWRootPath, "page/firewall.html");
	size_t size = 0;
	bytes page = file ? xrtFileReadAll(file, &size) : NULL;
	if (page) xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\n", page, size);
	else xsHttpReplyAuto(resp, 500, "Content-Type: text/plain\r\n", "page not found", 0);
	xrtFree(file);
	xrtFree(page);
}

static void FW_Req_ApiList(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (xsReqMethodID(req) != XHTTP_METHOD_GET) {
		xsHttpReplyAuto(resp, 405, "Content-Type: text/plain\r\n", "method not allowed", 0);
		return;
	}
	const char* csrf = XAdmin_AdminCSRFToken(session);
	if (!csrf) { FW_SendError(resp, "CSRF unavailable"); return; }
	sqlite3* db = NULL;
	xvalue* rows = FW_OpenDb(&db) ? XP_Rows(XP_SQL(db,
		"SELECT id,protocol,port,source_ip,action,comment,enabled FROM firewall_rules ORDER BY id")) : NULL;
	FW_CloseDb(db);
	if (!rows) { FW_SendError(resp, "database error"); return; }
	xvalue* stats = ValueArray();
	bool available = FW_Snapshot(0, NULL, NULL, stats);
	if (!available) { xrtValueRelease(stats); stats = ValueArray(); }
	xvalue* result = FW_CreateResult(true, "success");
	ValueSetInt(result, "code", 0);
	ValueSetText(result, "csrf_token", csrf);
	ValueSetOwn(result, "rules", rows);
	ValueSetOwn(result, "liveStats", stats);
	ValueSetBool(result, "liveStatsAvailable", available);
	FW_SendJson(resp, result);
}

static void FW_Req_ApiWrite(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (xsReqMethodID(req) != XHTTP_METHOD_POST) {
		xsHttpReplyAuto(resp, 405, "Content-Type: text/plain\r\n", "method not allowed", 0);
		return;
	}
	if (!XAdmin_CheckAdminCSRF(req, session)) { XP_Reply(resp, 403, "CSRF verification failed", NULL); return; }
	const char* action = strrchr(XAdmin_ReqPath(req), '/') + 1;
	xvalue* body = XP_Body(req, 33562624);
	if (!XAdmin_ReqBodyLen(req) && !strcmp(action, "delete")) {
		char id[21] = {0};
		xsReqQueryValue(req, "id", id, sizeof(id));
		body = ValueObject();
		ValueSetText(body, "id", id);
	}
	const char* error = xrtValueType(body) == XVALUE_OBJECT ? FW_Apply(action, body) : "invalid request body";
	xrtValueRelease(body);
	FW_SendJson(resp, FW_CreateResult(!error, error ? error : "rules saved and applied"));
}

#endif

int FW_OnInstall(XAdminPluginHandle handle)
{
	(void)handle;
	return FW_EnsureSchema() ? 0 : -1;
}

int FW_OnStart(XAdminPluginHandle handle)
{
	XAdminMenuDecl menu;
	int iAuthGroupId = 0, iAuthId = 0;
	XAdminAuthGroupDecl authGroup;
	XAdminAuthDecl auth;

	if (!FW_EnsureSchema()) return -1;
	memset(&authGroup, 0, sizeof(authGroup));
	authGroup.scope = XADMIN_AUTH_SCOPE_ADMIN;
	authGroup.name = "Firewall";
	authGroup.description = "Firewall management permissions";
	authGroup.sort = 200000;
	if ( XAdmin_RegisterAuthGroup(handle, &authGroup, &iAuthGroupId, NULL) != 0 ) return -1;

	memset(&auth, 0, sizeof(auth));
	auth.scope = XADMIN_AUTH_SCOPE_ADMIN;
	auth.group_id = iAuthGroupId;
	auth.name = "firewall.manage";
	auth.description = "Manage firewall rules";
	auth.sort = 200001;
	if ( XAdmin_RegisterAuth(handle, &auth, &iAuthId, NULL) != 0 ) return -1;

	const XAdminRouteDecl routes[] = {
		{"/admin/view/plugin/firewall", FW_Req_ViewPage, true, true, iAuthId},
		{"/admin/api/plugin/firewall/list", FW_API(List), true, true, iAuthId},
		{"/admin/api/plugin/firewall/add", FW_API(Write), true, true, iAuthId},
		{"/admin/api/plugin/firewall/delete", FW_API(Write), true, true, iAuthId},
		{"/admin/api/plugin/firewall/toggle", FW_API(Write), true, true, iAuthId},
		{"/admin/api/plugin/firewall/save", FW_API(Write), true, true, iAuthId}
	};
	for (size_t i = 0; i < sizeof(routes)/sizeof(routes[0]); i++) {
#ifndef _WIN32
		if (routes[i].proc == FW_Req_ApiWrite) {
			if (XAdmin_RegisterIsolatedWriteRoute(handle, &routes[i]) != 0) return -1;
			continue;
		}
#endif
		if (XAdmin_RegisterRoute(handle, &routes[i], NULL) != 0) return -1;
	}
	memset(&menu, 0, sizeof(menu));
	menu.title = "Firewall";
	menu.icon = "layui-icon layui-icon-auz";
	menu.type = 1;
	menu.open_type = "_iframe";
	menu.href = "/admin/view/plugin/firewall";
	menu.sort = 200;
	menu.visible = true;
	menu.remark = "Firewall rule management";
	if ( XAdmin_RegisterMenu(handle, &menu, NULL, NULL) != 0 ) return -1;
#ifndef _WIN32
	if (G_FWAutoApply) {
		const char* error = FW_Apply(NULL, NULL);
		if (error) { printf("[firewall] %s\n", error); return -1; }
	}
#endif
	printf("[firewall] started\n");
	return 0;
}

int FW_OnConfigChanged(XAdminPluginHandle handle, xvalue* config)
{
	(void)handle;
	xvalue* apply = ValueGet(config, "autoApplyOnStart");
	G_FWAutoApply = !apply || ValueBool(config, "autoApplyOnStart") || ValueInt(config, "autoApplyOnStart") != 0;
	return 0;
}

int FW_OnHealthCheck(XAdminPluginHandle handle, XAdminHealthReport* out_report)
{
	(void)handle;
	if ( out_report ) {
		out_report->status_code = 0;
		out_report->message = "ok";
	}
	return 0;
}

static const XAdminPluginDescriptor G_FWPlugin = {
	XADMIN_ABI_VERSION, sizeof(XAdminPluginDescriptor),
	"firewall", "1.0.0", "Firewall Manager",
	NULL, FW_OnInstall, FW_OnStart, FW_OnConfigChanged, FW_OnHealthCheck, NULL, NULL
};

XADMIN_DECLARE_PLUGIN(G_FWPlugin)
