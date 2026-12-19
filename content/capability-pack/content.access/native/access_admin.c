#include "access_internal.h"
#include "plugin_support.h"
#include "billing_service.h"
#include <string.h>

#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
#include "packs/content.audit-log/native/audit_log.h"
#endif
#ifdef XADMIN_CAP_CONTENT_SITEMAP
#include "packs/content.sitemap/native/sitemap.h"
#endif

#ifdef XADMIN_CAP_CONTENT_STATIC
#include "packs/content.static/native/static_pack.h"
#endif

enum AccessStatement { RULE_LIST, RULE_TOTALS, RULE_MODES, RULE_INSERT, RULE_UPDATE, RULE_DELETE, RULE_TARGET,
#ifdef XADMIN_CAP_CONTENT_STATIC
	RULE_OLD_TARGET,
#endif
	RULE_STATEMENT_COUNT };

#ifdef XADMIN_CAP_CONTENT_CATEGORY
#define RULE_TITLE "CASE WHEN r.content_id<0 THEN c.title ELSE i.title END"
#define RULE_CATEGORY_JOIN " LEFT JOIN content_category c ON c.id=-r.content_id"
#define RULE_CATEGORY_TARGET " UNION ALL SELECT 1 FROM content_category WHERE ?1<0 AND id=-?1 AND delete_time=0"
#else
#define RULE_TITLE "i.title"
#define RULE_CATEGORY_JOIN ""
#define RULE_CATEGORY_TARGET ""
#endif

static const char* const RuleSql[RULE_STATEMENT_COUNT] = {
	[RULE_LIST] = "SELECT r.id,r.content_id," RULE_TITLE ",r.access_mode,r.required_read_level,r.member_group_ids,r.price,r.status,r.update_time "
		"FROM content_access_rule r LEFT JOIN content_item i ON i.id=r.content_id" RULE_CATEGORY_JOIN
		" WHERE r.delete_time=0 AND (?1='' OR (?1='category' AND r.content_id<0) OR (?1='content' AND r.content_id>0)) "
		"AND (?2<=0 OR r.content_id IN (?2,-?2)) AND (?3='' OR r.access_mode=?3) AND (?4 IS NULL OR r.status=?4) "
		"ORDER BY r.update_time DESC,r.id DESC LIMIT ?5",
	[RULE_TOTALS] = "SELECT count(*),coalesce(sum(status=1),0),coalesce(sum(status<>1),0),coalesce(sum(content_id>0),0),"
		"coalesce(sum(content_id<0),0),coalesce(max(update_time),0) FROM content_access_rule WHERE delete_time=0",
	[RULE_MODES] = "SELECT access_mode,count(*),sum(status=1),sum(status<>1),max(update_time) FROM content_access_rule "
		"WHERE delete_time=0 GROUP BY access_mode ORDER BY count(*) DESC,access_mode",
	[RULE_INSERT] = "INSERT OR REPLACE INTO content_access_rule(content_id,access_mode,required_read_level,member_group_ids,"
		"password_hash,price,status,create_time,update_time,delete_time) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?8,0)",
	[RULE_UPDATE] = "UPDATE content_access_rule SET content_id=?1,access_mode=?2,required_read_level=?3,member_group_ids=?4,"
		"password_hash=coalesce(?5,password_hash),price=?6,status=?7,update_time=?8 WHERE id=?9 AND delete_time=0 "
		"AND (?5 IS NOT NULL OR (content_id=?1 AND password_hash<>''))",
	[RULE_DELETE] = "UPDATE content_access_rule SET delete_time=?1,update_time=?1 WHERE id=?2 AND delete_time=0",
#ifdef XADMIN_CAP_CONTENT_STATIC
	[RULE_OLD_TARGET] = "SELECT content_id FROM content_access_rule WHERE id=?1 AND delete_time=0",
#endif
	[RULE_TARGET] = "SELECT 1 FROM content_item WHERE ?1>0 AND id=?1 AND delete_time=0" RULE_CATEGORY_TARGET
};

AccessOptions Access;
static sqlite3* AccessDb;
static char AccessStore[33];
static sqlite3_stmt* RuleStatements[RULE_STATEMENT_COUNT];
extern const char AccessPage[];

static int64 Access_Bound(int64 value, int64 fallback, int64 max)
{
	return value <= 0 ? fallback : value > max ? max : value;
}

bool Access_Configure(const xvalue* options)
{
	const char* key = ValueText(options, "paidSessionKey");
	Access.paidKey = xrtStrDup(key && *key ? key : "paidContentIds");
	Access.rounds = (int)Access_Bound(ValueInt(options, "passwordHashIterations"), 1, 2000);
	Access.maxPassword = (int)Access_Bound(ValueInt(options, "maxPasswordInputBytes"), 128, 512);
	Access.maxBody = (int)Access_Bound(ValueInt(options, "maxRequestBytes"), 65536, 262144);
	Access.maxRows = (int)Access_Bound(ValueInt(options, "maxListRows"), 500, 1000);
	Access.maxLevel = Access_Bound(ValueInt(options, "maxReadLevel"), 100, 1000000);
	Access.allowQueryLevel = ValueBool(options, "allowQueryReadLevel");
	return Access.paidKey != NULL;
}

bool Access_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	AccessDb = db;
	/* A recreated database must not inherit orders from an older site with the same xid. */
	if (sqlite3_exec(db, "CREATE TABLE IF NOT EXISTS content_access_store(id INTEGER PRIMARY KEY,store TEXT NOT NULL);"
		"INSERT OR IGNORE INTO content_access_store VALUES(1,lower(hex(randomblob(16))));", NULL, NULL, NULL) != SQLITE_OK) return false;
	sqlite3_stmt* store = XP_SQL(db, "SELECT store FROM content_access_store WHERE id=1");
	bool valid = store && sqlite3_step(store) == SQLITE_ROW && sqlite3_column_bytes(store, 0) == 32;
	if (valid) memcpy(AccessStore, sqlite3_column_text(store, 0), 33);
	sqlite3_finalize(store);
	if (!valid) return false;
	if (!Access_OpenPolicy(db)) return false;
	for (size_t i = 0; i < RULE_STATEMENT_COUNT; i++) {
		RuleStatements[i] = XP_SQL(db, RuleSql[i]);
		if (!RuleStatements[i]) return false;
	}
	char* path = xrtFormat("/admin/view/plugin/%s/pack/content_access", xid);
	XAdminMenuDecl menu = {.key = "content.access", .parent_id = Content_PackMenuParent(), .title = "阅读权限",
		.type = 1, .open_type = "_component", .href = path, .sort = 310, .visible = true};
	bool ok = path && XAdmin_RegisterMenu(handle, &menu, NULL, NULL) == 0;
	xrtFree(path);
	return ok;
}

void Access_Stop(void)
{
	Access_ClosePolicy();
	for (size_t i = 0; i < RULE_STATEMENT_COUNT; i++) {
		sqlite3_finalize(RuleStatements[i]);
		RuleStatements[i] = NULL;
	}
	xrtFree(Access.paidKey);
	Access.paidKey = NULL;
	AccessDb = NULL;
}

void Access_Reply(XS_ResponseObject resp, int status, xvalue* result, const char* error)
{
	if (!result) result = ValueObject();
	bool ok = result && ValueSetBool(result, "result", error == NULL) && (!error || ValueSetText(result, "message", error));
	size_t length = 0;
	char* json = ok ? xrtJsonStringify(result, false, &length) : NULL;
	xsHttpReplyAuto(resp, json ? status : 500, "Content-Type: application/json; charset=utf-8\r\nCache-Control: private, no-store\r\n",
		json ? json : "{\"result\":false}", json ? length : 0);
	xrtFree(json);
	xrtValueRelease(result);
}

static bool Access_Method(XS_RequestObject req, XS_ResponseObject resp, int method)
{
	int actual = xsReqMethodID(req);
	if (actual == method || (method == XHTTP_METHOD_GET && actual == XHTTP_METHOD_HEAD)) return true;
	Access_Reply(resp, 405, NULL, "method not allowed");
	return false;
}

static int64 Access_QueryInt(XS_RequestObject req, const char* key, int64 fallback)
{
	char value[32] = {0};
	int64 parsed;
	return xsReqQueryValue(req, key, value, sizeof(value)) > 0 &&
		xrtIntParse(xrtStrView(value), 10, XNUMBER_PARSE_SPACE, &parsed) ? parsed : fallback;
}

static bool Access_Int(sqlite3_stmt* stmt, int index, int64 value)
{
	return sqlite3_bind_int64(stmt, index, value) == SQLITE_OK;
}

static bool Access_Text(sqlite3_stmt* stmt, int index, const char* value)
{
	return sqlite3_bind_text(stmt, index, value, -1, SQLITE_STATIC) == SQLITE_OK;
}

static void Access_Reset(sqlite3_stmt* stmt)
{
	sqlite3_reset(stmt);
	sqlite3_clear_bindings(stmt);
}

static bool Access_Time(xvalue* row, const char* key, int64 time)
{
	char* text = time > 0 ? TimeText(time, TIME_TEXT_DATETIME) : NULL;
	return text ? ValueSetOwnedText(row, key, text) : ValueSetText(row, key, "");
}

static bool Access_AppendRule(xvalue* rows, sqlite3_stmt* stmt)
{
	xvalue* row = ValueObject();
	int64 target = sqlite3_column_int64(stmt, 1);
	const char* title = (const char*)sqlite3_column_text(stmt, 2);
	bool ok = row && target != INT64_MIN && ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0)) &&
		ValueSetText(row, "targetType", target < 0 ? "category" : "content") && ValueSetInt(row, "targetId", target < 0 ? -target : target) &&
		ValueSetInt(row, "categoryId", target < 0 ? -target : 0) && ValueSetInt(row, "contentId", target > 0 ? target : 0) &&
		ValueSetInt(row, "ruleTargetId", target) && ValueSetText(row, "contentTitle", title ? title : "") &&
		ValueSetText(row, "accessMode", (const char*)sqlite3_column_text(stmt, 3)) &&
		ValueSetInt(row, "requiredReadLevel", sqlite3_column_int64(stmt, 4)) &&
		ValueSetText(row, "memberGroupIds", (const char*)sqlite3_column_text(stmt, 5)) &&
		ValueSetInt(row, "price", sqlite3_column_int64(stmt, 6)) && ValueSetInt(row, "status", sqlite3_column_int64(stmt, 7)) &&
		Access_Time(row, "updateTimeText", sqlite3_column_int64(stmt, 8));
	if (ok) return ValueArrayOwn(rows, row);
	xrtValueRelease(row);
	return false;
}

void Access_List(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Access_Method(req, resp, XHTTP_METHOD_GET)) return;
	char type[32] = {0}, mode[32] = {0};
	xsReqQueryValue(req, "targetType", type, sizeof(type));
	xsReqQueryValue(req, "accessMode", mode, sizeof(mode));
	int64 target = Access_QueryInt(req, "targetId", 0), status = Access_QueryInt(req, "status", INT64_MIN);
	int64 limit = Access_Bound(Access_QueryInt(req, "limit", 0), Access.maxRows, Access.maxRows);
	xvalue* rows = ValueArray(), *result = ValueObject();
	sqlite3_stmt* stmt = RuleStatements[RULE_LIST];
	bool ok = rows && result && Access_Text(stmt, 1, type) && Access_Int(stmt, 2, target) && Access_Text(stmt, 3, mode) &&
		(status == INT64_MIN || Access_Int(stmt, 4, status)) && Access_Int(stmt, 5, limit);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) ok = Access_AppendRule(rows, stmt);
	Access_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetRef(result, "data", rows) && ValueSetInt(result, "limit", limit) &&
		ValueSetInt(result, "maxListRows", Access.maxRows) && ValueSetText(result, "targetTypeFilter", type) &&
		ValueSetInt(result, "targetIdFilter", target) && ValueSetText(result, "accessModeFilter", mode) &&
		(status == INT64_MIN || ValueSetInt(result, "statusFilter", status));
	xrtValueRelease(rows);
	Access_Reply(resp, ok ? 200 : 500, result, ok ? NULL : "could not list access rules");
}

static bool Access_AppendMode(xvalue* modes, sqlite3_stmt* stmt)
{
	xvalue* row = ValueObject();
	bool ok = row && ValueSetText(row, "accessMode", (const char*)sqlite3_column_text(stmt, 0)) &&
		ValueSetInt(row, "totalCount", sqlite3_column_int64(stmt, 1)) && ValueSetInt(row, "enabledCount", sqlite3_column_int64(stmt, 2)) &&
		ValueSetInt(row, "disabledCount", sqlite3_column_int64(stmt, 3)) && ValueSetInt(row, "lastUpdateTime", sqlite3_column_int64(stmt, 4)) &&
		Access_Time(row, "lastUpdateTimeText", sqlite3_column_int64(stmt, 4));
	if (ok) return ValueArrayOwn(modes, row);
	xrtValueRelease(row);
	return false;
}

void Access_Stats(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Access_Method(req, resp, XHTTP_METHOD_GET)) return;
	xvalue* result = ValueObject(), *data = ValueObject(), *modes = ValueArray();
	sqlite3_stmt* totals = RuleStatements[RULE_TOTALS], *stmt = RuleStatements[RULE_MODES];
	bool ok = result && data && modes && sqlite3_step(totals) == SQLITE_ROW;
	static const char* const keys[] = {"totalCount", "enabledCount", "disabledCount", "contentRuleCount", "categoryRuleCount", "lastUpdateTime"};
	for (size_t i = 0; ok && i < sizeof(keys) / sizeof(*keys); i++) ok = ValueSetInt(data, keys[i], sqlite3_column_int64(totals, (int)i));
	ok = ok && Access_Time(data, "lastUpdateTimeText", sqlite3_column_int64(totals, 5));
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) ok = Access_AppendMode(modes, stmt);
	Access_Reset(stmt);
	Access_Reset(totals);
	ok = ok && rc == SQLITE_DONE && ValueSetRef(data, "modeStats", modes) && ValueSetRef(result, "data", data);
	xrtValueRelease(modes);
	xrtValueRelease(data);
	Access_Reply(resp, ok ? 200 : 500, result, ok ? NULL : "could not read access rule stats");
}

static bool Access_ValidMode(const char* mode)
{
	static const char* const modes[] = {"public", "login", "level", "group", "password", "paid", "private"};
	for (size_t i = 0; i < sizeof(modes) / sizeof(*modes); i++) if (!strcmp(mode, modes[i])) return true;
	return false;
}

static bool Access_Exec(const char* sql)
{
	return sqlite3_exec(AccessDb, sql, NULL, NULL, NULL) == SQLITE_OK;
}

static bool Access_OldTarget(int64 id, int64* target)
{
	*target = 0;
#ifdef XADMIN_CAP_CONTENT_STATIC
	if (id > 0) {
		sqlite3_stmt* stmt = RuleStatements[RULE_OLD_TARGET];
		int rc = Access_Int(stmt, 1, id) ? sqlite3_step(stmt) : SQLITE_ERROR;
		if (rc == SQLITE_ROW) *target = sqlite3_column_int64(stmt, 0);
		Access_Reset(stmt);
		return rc == SQLITE_DONE || rc == SQLITE_ROW;
	}
#else
	(void)id;
#endif
	return true;
}

static bool Access_Commit(bool saved, int64 id, int64 oldTarget, int64 target,
	const char* action, const char* summary, XS_RequestObject req, xvalue* session)
{
#ifdef XADMIN_CAP_CONTENT_STATIC
	if (saved) saved = StaticPack_QueueAccess(AccessDb, target) &&
		(oldTarget == target || StaticPack_QueueAccess(AccessDb, oldTarget));
#else
	(void)oldTarget; (void)target;
#endif
#ifdef XADMIN_CAP_CONTENT_SITEMAP
	if (saved) saved = Sitemap_Invalidate(AccessDb, "access-change");
#endif
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
	if (saved) saved = AuditLog_Record("access_rule", id, action, summary, NULL, req, session);
#else
	(void)id; (void)action; (void)summary; (void)req; (void)session;
#endif
	if (saved && Access_Exec("COMMIT")) return true;
	Access_Exec("ROLLBACK");
	return false;
}

static const char* Access_SaveRule(xvalue* body, XS_RequestObject req, xvalue* session)
{
	int64 id = ValueInt(body, "id"), target = ValueInt(body, "contentId");
	int64 targetId = ValueInt(body, "targetId"), level = ValueInt(body, "requiredReadLevel");
	const char* type = ValueText(body, "targetType"), *mode = ValueText(body, "accessMode");
	const char* groups = ValueText(body, "memberGroupIds"), *password = ValueText(body, "password");
	if (type && !strcmp(type, "category")) {
#ifndef XADMIN_CAP_CONTENT_CATEGORY
		return "category ability pack is not enabled";
#else
		int64 category = ValueInt(body, "categoryId");
		if (category <= 0) category = targetId;
		target = category > 0 ? -category : 0;
#endif
	} else if (target <= 0 && targetId > 0) target = targetId;
	if (!target || target == INT64_MIN) return "targetId is required";
	if (Access_Blank(mode)) mode = "public";
	if (!Access_ValidMode(mode)) return "access mode is invalid";
	if (!strcmp(mode, "level") && (level < 0 || level > Access.maxLevel)) return "access read level out of range";
	if (password && strlen(password) > (size_t)Access.maxPassword) return "access password is too long";
	if (ValueHas(body, "password") && password && !XP_Text(body, "password", Access.maxPassword)) return "access password is invalid";
	bool protect = !strcmp(mode, "password"), hasPassword = !Access_Blank(password);
	if (protect && !hasPassword && id <= 0) return "password is required";
	char* encoded = protect && hasPassword ? Access_EncodePassword(target, password) : NULL;
	if (protect && hasPassword && !encoded) return "could not encode access password";
	if (!Access_Exec("BEGIN IMMEDIATE")) { xrtFree(encoded); return "access rule save failed"; }
	sqlite3_stmt* lookup = RuleStatements[RULE_TARGET];
	bool exists = Access_Int(lookup, 1, target) && sqlite3_step(lookup) == SQLITE_ROW;
	Access_Reset(lookup);
	sqlite3_stmt* stmt = RuleStatements[id > 0 ? RULE_UPDATE : RULE_INSERT];
	int64 oldTarget;
	bool saved = Access_OldTarget(id, &oldTarget) && exists && Access_Int(stmt, 1, target) && Access_Text(stmt, 2, mode) && Access_Int(stmt, 3, level) &&
		Access_Text(stmt, 4, groups ? groups : "") && (!protect ? Access_Text(stmt, 5, "") : !encoded || Access_Text(stmt, 5, encoded)) &&
		Access_Int(stmt, 6, ValueInt(body, "price")) && Access_Int(stmt, 7, ValueInt(body, "status") != 0) &&
		Access_Int(stmt, 8, xrtNow()) && (id <= 0 || Access_Int(stmt, 9, id)) && sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(AccessDb) > 0;
	if (saved && id <= 0) id = sqlite3_last_insert_rowid(AccessDb);
	Access_Reset(stmt);
	xrtFree(encoded);
	if (Access_Commit(saved, id, oldTarget, target, "access_rule.save", mode, req, session)) return NULL;
	return exists ? "access rule save failed" : "access target not found";
}

void Access_Save(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Access_Method(req, resp, XHTTP_METHOD_POST)) return;
	xvalue* body = XP_Body(req, Access.maxBody);
	const char* error = XAdmin_ReqBodyLen(req) > (size_t)Access.maxBody ? "access request body is too large" :
		xrtValueType(body) == XVALUE_OBJECT ? Access_SaveRule(body, req, session) : "invalid request body";
	xrtValueRelease(body);
	xvalue* result = ValueObject();
	if (!error && result) ValueSetText(result, "message", "saved");
	Access_Reply(resp, 200, result, error);
}

void Access_Delete(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Access_Method(req, resp, XHTTP_METHOD_POST)) return;
	xvalue* body = XP_Body(req, Access.maxBody);
	int64 id = ValueInt(body, "id");
	xrtValueRelease(body);
	const char* error = XAdmin_ReqBodyLen(req) > (size_t)Access.maxBody ? "access request body is too large" :
		id <= 0 ? "id is required" : NULL;
	if (!error) {
		if (!Access_Exec("BEGIN IMMEDIATE")) error = "access rule delete failed";
		else {
			sqlite3_stmt* stmt = RuleStatements[RULE_DELETE];
			int64 target;
			bool saved = Access_OldTarget(id, &target) && Access_Int(stmt, 1, xrtNow()) && Access_Int(stmt, 2, id) &&
				sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(AccessDb) > 0;
			Access_Reset(stmt);
			if (!Access_Commit(saved, id, target, 0, "access_rule.delete", "delete access rule", req, session)) error = "access rule not found";
		}
	}
	xvalue* result = ValueObject();
	if (!error && result) ValueSetText(result, "message", "deleted");
	Access_Reply(resp, 200, result, error);
}

void Access_View(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (Access_Method(req, resp, XHTTP_METHOD_GET))
		xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\n", AccessPage, strlen(AccessPage));
}

extern const char AccessCheckout[];
void Access_Checkout(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Content_HasDetailPage()) return Access_Reply(resp, 409, NULL, "reading page disabled");
	if (Access_Method(req, resp, XHTTP_METHOD_GET))
		xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\nX-Frame-Options: DENY\r\n",
			AccessCheckout, strlen(AccessCheckout));
}

static int Access_Order(int64 member, int64 id, const char* operation, int64 price, XBillingPurchase* receipt)
{
	if (member <= 0 || id <= 0) return 404;
	XAdminServiceLease lease = NULL;
	const void* table = NULL;
	if (XAdmin_AcquireService(NULL, XADMIN_BILLING_PURCHASE_SERVICE, 1, &lease, &table)) return XBILL_UNAVAILABLE;
	const XBillingPurchaseService* service = table;
	char asset[96];
	snprintf(asset, sizeof(asset), "read.%s.%lld", AccessStore, (long long)id);
	int rc = XBILL_UNAVAILABLE;
	if (service && service->size >= offsetof(XBillingPurchaseService, scan) && service->version == 1)
		rc = operation ? service->buy(member, asset, operation, price * 10000, receipt) : service->lookup(member, asset, receipt);
	XAdmin_ReleaseService(lease);
	return rc;
}

void Access_Batch(AccessReader* reader, bool begin)
{
	reader->batch = begin;
	if (!begin) {
		xrtValueRelease(reader->owned);
		reader->owned = NULL;
	}
}

static int Access_CollectOwned(void* context, const char* model)
{
	AccessReader* reader = context;
	int64_t id;
	const char* suffix = strrchr(model, '.');
	if (!suffix || !XP_Positive(suffix + 1, &id)) return 1;
	/* Bound temporary storage for unusually large subscriber libraries. */
	if (ValueCount(reader->owned) >= 65536) return 0;
	return ValueMapSetBool(reader->owned, id, true);
}

static void Access_LoadOwned(AccessReader* reader)
{
	reader->scanned = true;
	XAdminServiceLease lease = NULL;
	const void* table = NULL;
	if (XAdmin_AcquireService(NULL, XADMIN_BILLING_PURCHASE_SERVICE, 1, &lease, &table)) return;
	const XBillingPurchaseService* service = table;
	reader->fallback = true;
	if (service && service->size >= offsetof(XBillingPurchaseService, history) && service->version == 1 && service->scan) {
		char prefix[48];
		snprintf(prefix, sizeof(prefix), "read.%s.", AccessStore);
		reader->owned = xrtValueIntMap();
		if (reader->owned && !service->scan(reader->memberId, prefix, Access_CollectOwned, reader)) reader->fallback = false;
	}
	XAdmin_ReleaseService(lease);
}

bool Access_Owns(AccessReader* reader, int64 id)
{
	if (reader->memberId <= 0) return false;
	if (reader->batch) {
		if (!reader->scanned) Access_LoadOwned(reader);
		if (!reader->fallback) return reader->owned && ValueMapBool(reader->owned, id);
	}
	XBillingPurchase receipt = {sizeof(receipt)};
	return Access_Order(reader->memberId, id, NULL, 0, &receipt) == XBILL_OK;
}

void Access_Purchase(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (xsReqMethodID(req) != XHTTP_METHOD_POST) return Access_Reply(resp, 405, NULL, "POST required");
	AccessReader reader;
	Access_InitReader(&reader, req, session);
	if (!Content_HasDetailPage()) return Access_Reply(resp, 409, NULL, "reading page disabled");
	if (reader.memberId <= 0) return Access_Reply(resp, 401, NULL, "member login required");
	xvalue* body = XP_Body(req, Access.maxBody);
	const char* key = XP_Text(body, "operationId", 64);
	int64_t id, price;
	if (!XP_Id(key, 64) || !XP_Int(body, "contentId", 1, INT64_MAX, &id) ||
		!XP_Int(body, "price", 1, XBILL_MAX_AMOUNT / 10000, &price)) {
		xrtValueRelease(body);
		return Access_Reply(resp, 400, NULL, "contentId, operationId and price in fen required");
	}
	char operation[97];
	snprintf(operation, sizeof(operation), "read.%lld.%s", (long long)reader.memberId, key);
	xrtValueRelease(body);
	sqlite3_stmt* item = XP_SQL(AccessDb, "SELECT 1 FROM content_item WHERE id=? AND delete_time=0 AND is_draft=0 AND status>=?");
	if (item) { sqlite3_bind_int64(item, 1, id); sqlite3_bind_int(item, 2, Content_PublicStatus()); }
	int rc = item ? sqlite3_step(item) : SQLITE_ERROR;
	sqlite3_finalize(item);
	if (rc != SQLITE_ROW) return Access_Reply(resp, rc == SQLITE_DONE ? 404 : 503, NULL, "content unavailable");
	xvalue* rule = Access_ReadInfo(id, &reader);
	bool match = rule && ValueBool(rule, "payRequired") && ValueInt(rule, "price") == price &&
		(!ValueBool(rule, "allowed") || ValueBool(rule, "orderValidated"));
	xrtValueRelease(rule);
	if (!match) return Access_Reply(resp, 409, NULL, "check current price and access before purchase");
	XBillingPurchase receipt = {sizeof(receipt)};
	rc = Access_Order(reader.memberId, id, operation, price, &receipt);
	if (rc) return Access_Reply(resp, rc, NULL, rc == 402 ? "insufficient cash" : rc == 409 ? "order conflict" : "billing unavailable");
	xvalue* result = ValueObject();
	bool ok = result && ValueSetText(result, "requestId", receipt.request_id) && ValueSetInt(result, "chargedMicros", receipt.charged) &&
		ValueSetBool(result, "allowed", true);
	Access_Reply(resp, ok ? 200 : 500, result, ok ? NULL : "retry with the same operationId");
}

void Access_Orders(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Access_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 member = ValueInt(session, "id");
	if (member <= 0) return Access_Reply(resp, 401, NULL, "member login required");
	char input[20] = {0}, prefix[48];
	int64_t page = 1;
	int n = xsReqQueryValue(req, "page", input, sizeof(input));
	if (n > 0 && (n >= sizeof(input) || !XP_Positive(input, &page) || page > 1000000))
		return Access_Reply(resp, 400, NULL, "invalid page");
	XAdminServiceLease lease = NULL;
	const void* table = NULL;
	if (XAdmin_AcquireService(NULL, XADMIN_BILLING_PURCHASE_SERVICE, 1, &lease, &table))
		return Access_Reply(resp, 503, NULL, "billing unavailable");
	const XBillingPurchaseService* service = table;
	snprintf(prefix, sizeof(prefix), "read.%s.", AccessStore);
	xvalue* rows = service && service->size >= sizeof(*service) && service->version == 1 && service->history ?
		service->history(member, prefix, (int)(page - 1) * 20, 20) : NULL;
	XAdmin_ReleaseService(lease);
	xvalue* reply = ValueObject();
	bool ok = rows && reply && ValueSetRef(reply, "data", rows) && ValueSetInt(reply, "page", page);
	xrtValueRelease(rows);
	Access_Reply(resp, ok ? 200 : 503, reply, ok ? NULL : "order history unavailable");
}
