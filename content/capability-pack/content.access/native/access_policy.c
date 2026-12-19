#include "access_internal.h"
#include "value_util.h"
#include <stdio.h>
#include <string.h>

static sqlite3_stmt* AccessRule;

void Access_InitReader(AccessReader* reader, XS_RequestObject request, xvalue* session)
{
	memset(reader, 0, sizeof(*reader));
	reader->memberId = ValueInt(session, "id");
	reader->member = ValueInt(session, "memberID") > 0 || ValueInt(session, "memberId") > 0 || ValueInt(session, "id") > 0;
	int64 level = ValueInt(session, "authLevel");
	if (level <= 0) level = ValueInt(session, "__authLevel__");
	if (request && Access.allowQueryLevel) {
		char input[32] = {0};
		int64 parsed;
		if (xsReqQueryValue(request, "readLevel", input, sizeof(input)) > 0 &&
			xrtIntParse(xrtStrView(input), 10, XNUMBER_PARSE_SPACE, &parsed)) level = parsed;
	}
	reader->level = level < 0 ? 0 : level > Access.maxLevel ? Access.maxLevel : level;
	reader->groupId = ValueInt(session, "memberGroupId");
	if (reader->groupId <= 0) reader->groupId = ValueInt(session, "groupId");
	if (reader->groupId <= 0) reader->groupId = ValueInt(session, "roleId");
	if (reader->groupId > 0) snprintf(reader->group, sizeof(reader->group), "%lld", (long long)reader->groupId);
	reader->paid = ValueGet(session, Access.paidKey);
	reader->paidAll = ValueBool(session, "paidAllContent");
	if (request && xsReqQueryValue(request, "accessPassword", reader->password, (size_t)Access.maxPassword + 2) > Access.maxPassword)
		reader->password[0] = '\0';
}

static bool Access_InGroup(const AccessReader* reader, const char* groups)
{
	if (Access_Blank(groups)) return true;
	size_t length = strlen(reader->group);
	if (!length) return false;
	for (const char* group = groups; group && *group;) {
		const char* comma = strchr(group, ',');
		size_t size = comma ? (size_t)(comma - group) : strlen(group);
		if (size == length && !memcmp(group, reader->group, length)) return true;
		group = comma ? comma + 1 : NULL;
	}
	return false;
}

static bool Access_Claim(const AccessReader* reader, int64 content, int64 target)
{
	if (reader->paidAll) return true;
	if (xrtValueType(reader->paid) != XVALUE_ARRAY) return false;
	size_t count = ValueCount(reader->paid);
	for (size_t i = 0; i < count; i++) {
		int64 id = ValueArrayInt(reader->paid, i);
		if (id == content || (target > 0 && id == target)) return true;
	}
	return false;
}

static bool Access_Allowed(AccessReader* reader, int64 content, int64 target, const char* mode, int64 level,
	const char* groups, const char* hash)
{
	if (Access_Blank(mode) || !strcmp(mode, "public")) return true;
	if (!reader) return false;
	if (!strcmp(mode, "login")) return reader->member;
	if (!strcmp(mode, "level")) return reader->level >= level;
	if (!strcmp(mode, "group")) return reader->member && Access_InGroup(reader, groups);
	if (!strcmp(mode, "paid")) return Access_Claim(reader, content, target) || Access_Owns(reader->memberId, content);
	if (!strcmp(mode, "password") && reader->password[0]) {
		/* Count and rows share a snapshot. Adjacent rows often inherit the same rule. */
		if (reader->lastPasswordTarget != target) {
			reader->lastPasswordAllowed = Access_MatchPassword(target, hash, reader->password);
			reader->lastPasswordTarget = target;
		}
		return reader->lastPasswordAllowed;
	}
	return false;
}

static void Access_SqlAllowed(sqlite3_context* context, int count, sqlite3_value** values)
{
	(void)count;
	AccessReader* reader = sqlite3_value_pointer(values[0], CONTENT_PUBLIC_READER_TYPE);
	bool allowed = Access_Allowed(reader, sqlite3_value_int64(values[1]), sqlite3_value_int64(values[2]),
		(const char*)sqlite3_value_text(values[3]), sqlite3_value_int64(values[4]), (const char*)sqlite3_value_text(values[5]),
		(const char*)sqlite3_value_text(values[6]));
	sqlite3_result_int(context, allowed);
}

bool Access_Prepare(sqlite3* db)
{
	return sqlite3_create_function_v2(db, "content_access_allowed", 7, SQLITE_UTF8 | SQLITE_DIRECTONLY, NULL,
		Access_SqlAllowed, NULL, NULL, NULL) == SQLITE_OK;
}

bool Access_OpenPolicy(sqlite3* db)
{
	const char* sql = "SELECT r.content_id,r.access_mode,r.required_read_level,r.member_group_ids,r.password_hash,r.price "
		"FROM (SELECT ?1 AS id,coalesce((SELECT category_id FROM content_item WHERE id=?1 AND delete_time=0),0) AS category_id) content_item "
		"LEFT JOIN content_access_rule r ON r.content_id=" ACCESS_RULE_TARGET " AND r.status=1 AND r.delete_time=0";
	return sqlite3_prepare_v2(db, sql, -1, &AccessRule, NULL) == SQLITE_OK;
}

void Access_ClosePolicy(void)
{
	sqlite3_finalize(AccessRule);
	AccessRule = NULL;
}

xvalue* Access_ReadInfo(int64 id, AccessReader* reader)
{
	xvalue* data = ValueObject();
	if (!reader) return data;
	bool ok = data && sqlite3_bind_int64(AccessRule, 1, id) == SQLITE_OK && sqlite3_step(AccessRule) == SQLITE_ROW;
	if (ok) {
		int64 target = sqlite3_column_int64(AccessRule, 0), level = sqlite3_column_int64(AccessRule, 2);
		const char* mode = (const char*)sqlite3_column_text(AccessRule, 1);
		const char* groups = (const char*)sqlite3_column_text(AccessRule, 3);
		const char* hash = (const char*)sqlite3_column_text(AccessRule, 4);
		bool paid = mode && !strcmp(mode, "paid");
		bool allowed = Access_Allowed(reader, id, target, mode, level, groups, hash);
		ok = ValueSetBool(data, "allowed", allowed) && ValueSetText(data, "mode", mode ? mode : "public") &&
			ValueSetInt(data, "requiredReadLevel", level) && ValueSetText(data, "memberGroupIds", groups ? groups : "") &&
			ValueSetInt(data, "memberGroupId", reader->groupId) && ValueSetInt(data, "price", sqlite3_column_int64(AccessRule, 5)) &&
			ValueSetBool(data, "payRequired", paid) && ValueSetBool(data, "orderValidated", paid && allowed && !Access_Claim(reader, id, target)) &&
			ValueSetInt(data, "ruleTargetId", target ? target : id) && ValueSetInt(data, "inheritedCategoryId", target < 0 ? -target : 0) &&
			ValueSetBool(data, "inherited", target < 0) && ValueSetBool(data, "ruleMatched", target != 0) &&
			ValueSetText(data, "ruleSource", target < 0 ? "category" : target > 0 ? "content" : "none");
	}
	sqlite3_reset(AccessRule);
	sqlite3_clear_bindings(AccessRule);
	if (ok) return data;
	xrtValueRelease(data);
	return NULL;
}

bool Access_Describe(xvalue* item, AccessReader* reader)
{
	xvalue* data = Access_ReadInfo(ValueInt(item, "id"), reader);
	return data && ValueSetOwn(item, "access", data);
}

void Access_Check(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (xsReqMethodID(req) != XHTTP_METHOD_GET && xsReqMethodID(req) != XHTTP_METHOD_HEAD) {
		Access_Reply(resp, 405, NULL, "method not allowed");
		return;
	}
	char value[32] = {0};
	if (xsReqQueryValue(req, "contentId", value, sizeof(value)) <= 0) xsReqQueryValue(req, "id", value, sizeof(value));
	int64 id;
	if (!xrtIntParse(xrtStrView(value), 10, XNUMBER_PARSE_SPACE, &id) || id <= 0) {
		Access_Reply(resp, 200, NULL, "contentId is required");
		return;
	}
	AccessReader reader;
	Access_InitReader(&reader, req, session);
	xvalue* data = Access_ReadInfo(id, &reader), *result = ValueObject();
	bool ok = data && result && ValueSetBool(result, "allowed", ValueBool(data, "allowed")) && ValueSetRef(result, "data", data);
	xrtValueRelease(data);
	Access_Reply(resp, ok ? 200 : 500, result, ok ? NULL : "could not read access rule");
}
