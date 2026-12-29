/* 查询片段只使用程序中的固定 SQL。筛选值按非空顺序绑定，计数和取数共用条件。 */
typedef struct TableQuery {
	const char* columns;
	const char* source;
	const char* order;
	void (*fill)(xvalue*, sqlite3_stmt*);
	int64 id;
	const char* filters[5];
	int defaultLimit;
	DBPage* prepared;
	DBList* orderedList; /* Same filters, with a plan that avoids sorting large results. */
	int maxSort;
	const char* message;
	bool (*extra)(xvalue*);
	int64 maxLimit; /* 省略时按后台列表的 100 条上限处理。 */
	const char* lookupTable; /* 可选，先分页取 rowid，再按行读取大字段。 */
	bool (*readLargeRow)(xvalue*, sqlite3_stmt*, size_t*); /* 大字段按页累计，失败时丢弃整页。 */
} TableQuery;

/* 在复制前扣除字段占用的输出字节。日志字段允许非 UTF-8，按带补位的 Base64 长度计算。 */
static bool Table_ReadText(sqlite3_stmt* stmt, int col, size_t* remaining, xstrview* raw, size_t* base64Size)
{
	const char* text = (const char*)sqlite3_column_text(stmt, col);
	if (!text && sqlite3_column_type(stmt, col) != SQLITE_NULL) return false;
	*raw = xrtStrViewN(text ? text : "", sqlite3_column_bytes(stmt, col));
	size_t bytes = raw->Size;
	if (bytes >= *remaining) return false;
	if (base64Size) *base64Size = 0;
	if (base64Size && !xrtUtf8Valid(*raw, NULL)) {
		if (!xrtBase64Encode(raw->Data, raw->Size, NULL, 0, &bytes, NULL) || bytes >= *remaining) return false;
		*base64Size = bytes;
	}
	*remaining -= bytes;
	return true;
}

static bool Table_LogText(xvalue* row, const char* key, sqlite3_stmt* stmt, int col, size_t* remaining)
{
	xstrview raw;
	size_t bytes;
	if (!Table_ReadText(stmt, col, remaining, &raw, &bytes)) return false;
	if (!bytes) return ValueSetOwn(row, key, xrtValueString(raw));
	char* encoded = xrtBase64EncodeNew(raw.Data, raw.Size, NULL);
	char* field = xrtFormat("%sEncoding", key);
	bool ok = encoded && field && ValueSetText(row, field, "base64") &&
		ValueSetOwn(row, key, xrtValueStringTakeTerminated(&encoded, bytes));
	xrtFree(field);
	xrtFree(encoded);
	return ok;
}

/* data 由调用方持有，失败时不发布空结果。 */
static void Table_ReplyData(XS_ResponseObject resp, const xvalue* data, const char* errorJson)
{
	xvalue* result = ValueObject();
	size_t size = 0;
	char* json = data && result && ValueSetBool(result, "result", true) && ValueSetRef(result, "data", data) ?
		Http_JsonBody(resp, result, &size) : NULL;
	if (json) xsHttpReplyAuto(resp, 200, HTTP_CT_JSON, json, size);
	else xsHttpReplyAuto(resp, 500, HTTP_CT_JSON, errorJson, 0);
	xrtFree(json);
	xrtValueRelease(result);
}

static void Table_Error(XS_ResponseObject resp)
{
	xsHttpReplyAuto(resp, 500, HTTP_CT_JSON, "{\"result\":false,\"message\":\"分页查询失败\"}", 0);
}

static void Table_Send(XS_ResponseObject resp, xvalue* data, int64 count, const TableQuery* query)
{
	xvalue* tbl = xrtValueObject();
	size_t size = 0;
	if (!tbl) {
		xrtValueRelease(data);
		Table_Error(resp);
		return;
	}
	bool ok = ValueSetBool(tbl, "result", true) && ValueSetInt(tbl, "code", 0) && ValueSetInt(tbl, "count", count);
	if (query && query->message) ok = ok && ValueSetText(tbl, "message", query->message);
	ok = ValueSetOwn(tbl, "data", data) && ok;
	if (query && query->extra) ok = ok && query->extra(tbl);
	char* json = ok ? Http_JsonBody(resp, tbl, &size) : NULL;
	if (json) xsHttpReplyAuto(resp, 200, HTTP_CT_JSON, json, size);
	else Table_Error(resp);
	xrtFree(json);
	xrtValueRelease(tbl);
}

static void Table_Reply(XS_ResponseObject resp, xvalue* data, int64 count)
{
	Table_Send(resp, data, count, NULL);
}

static void Table_Close(const TableQuery* query, sqlite3_stmt* stmt)
{
	if (query->prepared) DB_ResetStatement(stmt);
	else sqlite3_finalize(stmt);
}

static bool Table_Bind(sqlite3_stmt* stmt, const TableQuery* query, int64 limit, int64 offset)
{
	int pos = 1;
	if (query->id > 0 && sqlite3_bind_int64(stmt, pos++, query->id) != SQLITE_OK) return false;
	for (size_t i = 0; i < sizeof(query->filters) / sizeof(query->filters[0]); ++i) {
		const char* value = query->filters[i];
		if (value && *value && sqlite3_bind_text(stmt, pos++, value, -1, SQLITE_STATIC) != SQLITE_OK) return false;
	}
	if (limit && (sqlite3_bind_int64(stmt, pos++, limit) != SQLITE_OK ||
		sqlite3_bind_int64(stmt, pos, offset) != SQLITE_OK)) return false;
	return true;
}

static sqlite3_stmt* Table_Prepare(const TableQuery* query, int64 limit, int64 offset)
{
	sqlite3_stmt* stmt;
	if (query->prepared) stmt = limit ? query->prepared->rows : query->prepared->total;
	else if (limit && query->lookupTable) {
		char sql[1024];
		int n = snprintf(sql, sizeof(sql),
			"SELECT %s FROM %s WHERE rowid IN (SELECT rowid FROM %s ORDER BY %s LIMIT ? OFFSET ?) ORDER BY %s",
			query->columns, query->lookupTable, query->source, query->order, query->order);
		stmt = n > 0 && n < (int)sizeof(sql) ? XA_SQL(sql) : NULL;
	} else stmt = DB_PageSQL(limit ? query->columns : "COUNT(*)", query->source, "", limit ? query->order : NULL, 0);
	if (!stmt) return NULL;
	if (Table_Bind(stmt, query, limit, offset)) return stmt;
	Table_Close(query, stmt);
	return NULL;
}

/* 先判断页码范围再乘，超出范围返回 -1，避免偏移溢出。 */
static int64 Table_Offset(XS_RequestObject req, int64 count, int defaultLimit, int64 maxLimit, int64* pageSize)
{
	int64 page = XA_QueryInteger(req, "page"), limit = XA_QueryInteger(req, "limit");
	if (page < 1) page = 1;
	if (limit < 1) limit = defaultLimit > 0 ? defaultLimit : 20;
	if (maxLimit <= 0) maxLimit = 100;
	if (limit > maxLimit) limit = maxLimit;
	*pageSize = limit;
	return count && page - 1 <= (count - 1) / limit ? (page - 1) * limit : -1;
}

static xvalue* Table_Rows(XS_RequestObject req, const TableQuery* query, int64 limit, int64 offset)
{
	xvalue* data = xrtValueArray();
	sqlite3_stmt* stmt = Table_Prepare(query, limit, offset);
	int rc = SQLITE_ERROR;
	size_t remaining = query->readLargeRow ? Http_JsonConfig(req).MaxOutputBytes : 0;
	while (stmt && data && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = xrtValueObject();
		if (!row) break;
		if (query->readLargeRow) {
			if (!query->readLargeRow(row, stmt, &remaining)) {
				xrtValueRelease(row);
				break;
			}
		} else query->fill(row, stmt);
		if (!ValueArrayOwn(data, row)) break;
	}
	Table_Close(query, stmt);
	if (rc == SQLITE_DONE) return data;
	xrtValueRelease(data);
	return NULL;
}

static xvalue* Table_Read(XS_RequestObject req, const TableQuery* query, int64* outCount)
{
	/* 取数前保留计数语句的读快照。 */
	sqlite3_stmt* total = Table_Prepare(query, 0, 0);
	xvalue* data = NULL;
	if (total && sqlite3_step(total) == SQLITE_ROW) {
		*outCount = sqlite3_column_int64(total, 0);
		int64 limit, offset = Table_Offset(req, *outCount, query->defaultLimit, query->maxLimit, &limit);
		if (offset < 0) data = xrtValueArray();
		else if (query->orderedList && *outCount > query->maxSort) {
			TableQuery ordered = *query;
			ordered.prepared = query->filters[1] && *query->filters[1] ?
				&query->orderedList->matching : &query->orderedList->all;
			data = Table_Rows(req, &ordered, limit, offset);
		} else data = Table_Rows(req, query, limit, offset);
	}
	Table_Close(query, total);
	return data;
}

static void Table_Page(XS_RequestObject req, XS_ResponseObject resp, const TableQuery* query)
{
	int64 count;
	xvalue* data = Table_Read(req, query, &count);
	if (data) Table_Send(resp, data, count, query);
	else Table_Error(resp);
}

static char* Table_Filter(XS_RequestObject req, const char* key, char* local, size_t size)
{
	char* text;
	XA_ReadParam(xrtStrViewN(req->query, req->query_size), '&', key, local, size, true, &text);
	return text;
}

static void Table_SearchPage(XS_RequestObject req, XS_ResponseObject resp, TableQuery* query, const char* matching)
{
	char local[128], *search = Table_Filter(req, "search", local, sizeof(local));
	if (!search) { Table_Error(resp); return; }
	if (*search) {
		query->source = matching;
		query->filters[0] = search;
	}
	Table_Page(req, resp, query);
	if (search != local) xrtFree(search);
}

/* 预编译的后台列表。可选的范围参数排在搜索模式之前，LIKE 模式由前端传入。 */
static void Table_List(XS_RequestObject req, XS_ResponseObject resp, DBList* list, TableQuery query)
{
	char local[128], *search = Table_Filter(req, "search", local, sizeof(local));
	if (!search) { Table_Error(resp); return; }
	query.filters[1] = search;
	query.defaultLimit = 10;
	query.prepared = *search ? &list->matching : &list->all;
	Table_Page(req, resp, &query);
	if (search != local) xrtFree(search);
}
