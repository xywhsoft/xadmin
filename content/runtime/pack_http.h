#ifndef XADMIN_CONTENT_PACK_HTTP_H
#define XADMIN_CONTENT_PACK_HTTP_H

#include "content_pack.h"
#include "plugin_support.h"

static int64 Pack_Query(XS_RequestObject req, const char* key, int64 fallback)
{
	char text[32];
	int64 number;
	return xsReqQueryValue(req, key, text, sizeof(text)) > 0 && xrtIntParse(xrtStrView(text), 10, XNUMBER_PARSE_SPACE, &number) ? number : fallback;
}

static int Pack_Limit(int64 input, int fallback, int maximum)
{
	return input <= 0 ? fallback : input > maximum ? maximum : (int)input;
}

static bool Pack_BindInt(sqlite3_stmt* stmt, int index, int64 value)
{
	return sqlite3_bind_int64(stmt, index, value) == SQLITE_OK;
}

static bool Pack_BindText(sqlite3_stmt* stmt, int index, const char* value)
{
	return sqlite3_bind_text(stmt, index, value ? value : "", -1, SQLITE_STATIC) == SQLITE_OK;
}

static void Pack_Reset(sqlite3_stmt* stmt)
{
	sqlite3_reset(stmt);
	sqlite3_clear_bindings(stmt);
}

static bool Pack_Done(sqlite3_stmt* stmt, bool bound)
{
	bool ok = bound && sqlite3_step(stmt) == SQLITE_DONE;
	Pack_Reset(stmt);
	return ok;
}

static bool Pack_Exec(sqlite3* db, const char* sql)
{
	return sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK;
}

static bool Pack_Commit(sqlite3* db, bool ok)
{
	if (ok && Pack_Exec(db, "COMMIT")) return true;
	Pack_Exec(db, "ROLLBACK");
	return false;
}

static void Pack_Reply(XS_ResponseObject resp, int status, xvalue* data, bool success, const char* message)
{
	if (!data) data = ValueObject();
	bool ok = data && ValueSetBool(data, "result", success) && (!message || ValueSetText(data, "message", message));
	size_t size = 0;
	char* json = ok ? xrtJsonStringify(data, false, &size) : NULL;
	xsHttpReplyAuto(resp, json ? status : 500, "Content-Type: application/json; charset=utf-8\r\nCache-Control: private, no-store\r\n",
		json ? json : "{\"result\":false}", json ? size : 0);
	xrtFree(json);
	xrtValueRelease(data);
}

static bool Pack_Method(XS_RequestObject req, XS_ResponseObject resp, int method)
{
	int actual = xsReqMethodID(req);
	if (actual == method || (method == XHTTP_METHOD_GET && actual == XHTTP_METHOD_HEAD)) return true;
	Pack_Reply(resp, 405, NULL, false, "method not allowed");
	return false;
}

static xvalue* Pack_Body(XS_RequestObject req, XS_ResponseObject resp, int maximum, const char* tooLarge)
{
	if (!Pack_Method(req, resp, XHTTP_METHOD_POST)) return NULL;
	if (XAdmin_ReqBodyLen(req) > (size_t)maximum) {
		Pack_Reply(resp, 200, NULL, false, tooLarge);
		return NULL;
	}
	xvalue* input = XP_Body(req, (size_t)maximum);
	if (xrtValueType(input) == XVALUE_OBJECT) return input;
	xrtValueRelease(input);
	Pack_Reply(resp, 200, NULL, false, "invalid request body");
	return NULL;
}

static bool Pack_MetricKey(const char* value)
{
	if (!value || value[strspn(value, " \t\r\n")] == '\0' || strlen(value) > 128) return false;
	for (const unsigned char* p = (const unsigned char*)value; *p; p++) if (*p < 32 || *p == 127) return false;
	return true;
}

static bool Pack_ReadColumns(xvalue* row, sqlite3_stmt* stmt, const char* const* names, size_t count, unsigned textColumns)
{
	for (size_t i = 0; i < count; i++) {
		bool ok = textColumns & (1u << i) ? ValueSetText(row, names[i], (const char*)sqlite3_column_text(stmt, (int)i)) :
			ValueSetInt(row, names[i], sqlite3_column_int64(stmt, (int)i));
		if (!ok) return false;
	}
	return true;
}

static bool Pack_ReadRows(sqlite3_stmt* stmt, xvalue* rows, const char* const* names, size_t count, unsigned textColumns)
{
	int rc;
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		bool ok = row && Pack_ReadColumns(row, stmt, names, count, textColumns) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
		if (!ok) return false;
	}
	return rc == SQLITE_DONE;
}

static bool Pack_SetTime(xvalue* value, const char* key, int64 nativeTime)
{
	int64 millis;
	return nativeTime > 0 && xrtTimeToUnixMs(nativeTime, &millis) && millis >= 0 && millis <= INT64_MAX / 1000 ?
		ValueSetOwnedText(value, key, TimeText(millis * 1000, TIME_TEXT_DATETIME)) : ValueSetText(value, key, "");
}

#endif
