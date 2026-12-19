static void Table_Reply(XS_ResponseObject objResp, xvalue* data, int64 count)
{
	xvalue* tbl = xrtValueObject();
	size_t size = 0;
	char* json;

	ValueSetBool(tbl, "result", true);
	ValueSetInt(tbl, "code", 0);
	ValueSetInt(tbl, "count", count);
	ValueSetOwn(tbl, "data", data);
	json = xrtJsonStringify(tbl, false, &size);
	xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, json, size);
	xrtFree(json);
	xrtValueRelease(tbl);
}

/* 查询片段只使用程序中的固定 SQL。筛选值按非空顺序绑定，计数和取数共用条件。 */
typedef struct TableQuery {
	const char* columns;
	const char* source;
	const char* order;
	void (*fill)(xvalue*, sqlite3_stmt*);
	int64 id;
	const char* filters[4];
	int defaultLimit;
} TableQuery;

static sqlite3_stmt* Table_Prepare(const TableQuery* query, int64 limit, int64 offset)
{
	char sql[512];
	sqlite3_stmt* stmt = NULL;
	int n = snprintf(sql, sizeof(sql), "SELECT %s FROM %s%s%s%s", limit ? query->columns : "COUNT(*)",
		query->source, limit ? " ORDER BY " : "", limit ? query->order : "", limit ? " LIMIT ? OFFSET ?" : "");
	if (n < 0 || n >= (int)sizeof(sql) || sqlite3_prepare_v3(G_DB, sql, -1, 0, &stmt, NULL) != SQLITE_OK) return NULL;
	int pos = 1;
	if (query->id > 0 && sqlite3_bind_int64(stmt, pos++, query->id) != SQLITE_OK) goto failed;
	for (size_t i = 0; i < sizeof(query->filters) / sizeof(query->filters[0]); ++i) {
		const char* value = query->filters[i];
		if (value && *value && sqlite3_bind_text(stmt, pos++, value, -1, SQLITE_STATIC) != SQLITE_OK) goto failed;
	}
	if (limit && (sqlite3_bind_int64(stmt, pos++, limit) != SQLITE_OK ||
		sqlite3_bind_int64(stmt, pos, offset) != SQLITE_OK)) goto failed;
	return stmt;
failed:
	sqlite3_finalize(stmt);
	return NULL;
}

static void Table_Page(XS_RequestObject req, XS_ResponseObject resp, const TableQuery* query)
{
	char pageText[24] = {0}, limitText[24] = {0};
	xsReqQueryValue(req, "page", pageText, sizeof(pageText));
	xsReqQueryValue(req, "limit", limitText, sizeof(limitText));
	int64 page = Util_ParseI64(pageText), limit = Util_ParseI64(limitText);
	if (page < 1) page = 1;
	if (limit < 1) limit = query->defaultLimit > 0 ? query->defaultLimit : 20;
	if (limit > 100) limit = 100;

	/* 保留计数语句的读快照，先判断页码范围再乘，避免偏移溢出。 */
	xvalue* data = xrtValueArray();
	sqlite3_stmt* total = Table_Prepare(query, 0, 0);
	sqlite3_stmt* stmt = NULL;
	if (!data || !total || sqlite3_step(total) != SQLITE_ROW) goto failed;
	int64 count = sqlite3_column_int64(total, 0);
	if (count && page - 1 <= (count - 1) / limit) {
		stmt = Table_Prepare(query, limit, (page - 1) * limit);
		if (!stmt) goto failed;
		int rc;
		while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
			xvalue* row = xrtValueObject();
			if (!row) goto failed;
			query->fill(row, stmt);
			if (!ValueArrayOwn(data, row)) goto failed;
		}
		if (rc != SQLITE_DONE) goto failed;
		sqlite3_finalize(stmt);
	}
	sqlite3_finalize(total);
	Table_Reply(resp, data, count);
	return;
failed:
	sqlite3_finalize(stmt);
	sqlite3_finalize(total);
	xrtValueRelease(data);
	xsHttpReplyAuto(resp, 500, HTTP_CT_JSON, "{\"result\":false,\"message\":\"分页查询失败\"}", 0);
}
