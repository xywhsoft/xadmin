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

typedef struct {
	const char* key;
	enum { TABLE_TEXT, TABLE_INT, TABLE_INT32, TABLE_LOG } type;
} TableColumn;

#define TABLE_COLUMN_COUNT(columns) ((int)(sizeof(columns) / sizeof((columns)[0])))

static int64 Table_Number(sqlite3_stmt* stmt, int i, const TableColumn* col)
{
	return col->type == TABLE_INT32 ? sqlite3_column_int(stmt, i) : sqlite3_column_int64(stmt, i);
}

static xvalue* Table_ReadObject(sqlite3_stmt* stmt, const TableColumn* columns, int count, size_t remaining)
{
	xvalue* row = ValueObject();
	for (int i = 0; row && i < count; ++i) {
		const TableColumn* col = columns + i;
		xstrview value;
		bool ok;
		if (col->type == TABLE_LOG) ok = Table_LogText(row, col->key, stmt, i, &remaining);
		else if (col->type == TABLE_TEXT) ok = Table_ReadText(stmt, i, &remaining, &value, NULL) &&
			ValueSetOwn(row, col->key, xrtValueString(value));
		else ok = ValueSetInt(row, col->key, Table_Number(stmt, i, col));
		if (ok) continue;
		xrtValueRelease(row);
		return NULL;
	}
	return row;
}

/* 三种固定查询中，调度配置的列数最多。先验证列数，再使用栈上临时空间。 */
enum { TABLE_SNAPSHOT_COLUMNS = 18 };
typedef union {
	int64 number;
	struct { uint32 size; bool base64; } text;
} TableCell;

/* 每行一次分配。先取得 SQLite 借用视图，再把文本依次写入字段表后面。 */
static TableCell* Table_CopyRow(sqlite3_stmt* stmt, const TableColumn* columns, int count, size_t* remaining)
{
	xstrview raw[TABLE_SNAPSHOT_COLUMNS];
	TableCell fields[TABLE_SNAPSHOT_COLUMNS] = {0};
	size_t header = count * sizeof(TableCell), bytes = 0;
	for (int i = 0; i < count; ++i) {
		if (columns[i].type == TABLE_INT || columns[i].type == TABLE_INT32)
			fields[i].number = Table_Number(stmt, i, columns + i);
		else {
			size_t encoded = 0;
			if (!Table_ReadText(stmt, i, remaining, &raw[i], columns[i].type == TABLE_LOG ? &encoded : NULL)) return NULL;
			fields[i].text.base64 = encoded != 0;
			fields[i].text.size = (uint32)(encoded ? encoded : raw[i].Size);
			bytes += fields[i].text.size;
		}
	}
	/* Base64 写入器需要一个额外的终止字节，后续字段可覆盖它。 */
	TableCell* row = xrtMalloc(header + bytes + 1);
	if (!row) return NULL;
	memcpy(row, fields, header);
	char* out = (char*)row + header;
	for (int i = 0; i < count; ++i) {
		if (columns[i].type != TABLE_TEXT && columns[i].type != TABLE_LOG) continue;
		size_t size = row[i].text.size;
		if (row[i].text.base64) {
			size_t written;
			if (!xrtBase64Encode(raw[i].Data, raw[i].Size, out, size + 1, &written, NULL) || written != size) {
				xrtFree(row);
				return NULL;
			}
		} else if (size) memcpy(out, raw[i].Data, size);
		out += size;
	}
	return row;
}

static bool Table_WriteRow(xjsonwriter* writer, const TableColumn* columns, int count, const TableCell* row)
{
	if (!xrtJsonWriterObject(writer)) return false;
	const char* data = (const char*)(row + count);
	for (int i = 0; i < count; ++i) {
		const char* key = columns[i].key;
		if (columns[i].type == TABLE_INT || columns[i].type == TABLE_INT32) {
			if (!xrtJsonWriterName(writer, xrtStrView(key)) || !xrtJsonWriterInt(writer, row[i].number)) return false;
			continue;
		}
		if (row[i].text.base64) {
			char* field = xrtFormat("%sEncoding", key);
			bool ok = field && xrtJsonWriterName(writer, xrtStrView(field)) && xrtJsonWriterString(writer, xrtStrView("base64"));
			xrtFree(field);
			if (!ok) return false;
		}
		if (!xrtJsonWriterName(writer, xrtStrView(key)) || !xrtJsonWriterString(writer, xrtStrViewN(data, row[i].text.size))) return false;
		data += row[i].text.size;
	}
	return xrtJsonWriterEnd(writer);
}

/* 先读完快照并释放游标，避免 JSON 编码阻塞写入。预编译语句归调用者复用。
 * 有 message 时输出带 count 的列表，否则输出附件数组。失败时不发送残缺结果。 */
static char* Table_JsonRows(XS_ResponseObject resp, sqlite3_stmt* stmt, const TableColumn* columns, int count,
	bool prepared, const char* message, size_t* size)
{
	xjsonwriteconfig config = Http_JsonConfig(resp);
	size_t remaining = config.MaxOutputBytes;
	/* 每列至少一个逗号或左括号、键名及引号、冒号、最短的字段值。 */
	size_t rowMin = 1;
	for (int i = 0; i < count; ++i)
		rowMin += strlen(columns[i].key) + (columns[i].type == TABLE_TEXT || columns[i].type == TABLE_LOG ? 6 : 5);
	xptrarray rows = {0};
	bool ok = stmt && count <= TABLE_SNAPSHOT_COLUMNS && sqlite3_column_count(stmt) == count && xrtPtrArrayInit(&rows);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		if (remaining < rowMin) break;
		remaining -= rowMin;
		TableCell* row = Table_CopyRow(stmt, columns, count, &remaining);
		ok = row && xrtPtrArrayPush(&rows, row);
		if (!ok) xrtFree(row);
	}
	if (prepared) sqlite3_reset(stmt);
	else sqlite3_finalize(stmt);

	xjsonwriter* writer = ok && rc == SQLITE_DONE ? xrtJsonWriterCreate(&config) : NULL;
	ok = writer != NULL;
	if (ok && message) ok = xrtJsonWriterObject(writer) &&
		xrtJsonWriterName(writer, xrtStrView("result")) && xrtJsonWriterBool(writer, true) &&
		xrtJsonWriterName(writer, xrtStrView("message")) && xrtJsonWriterString(writer, xrtStrView(message)) &&
		xrtJsonWriterName(writer, xrtStrView("count")) && xrtJsonWriterInt(writer, rows.Count) &&
		xrtJsonWriterName(writer, xrtStrView("data"));
	ok = ok && xrtJsonWriterArray(writer);
	for (size_t i = 0; i < rows.Count; ++i) {
		TableCell* row = xrtPtrArrayGet(&rows, i);
		ok = ok && Table_WriteRow(writer, columns, count, row);
		xrtFree(row);
	}
	xrtPtrArrayUnit(&rows);
	ok = ok && xrtJsonWriterEnd(writer) && (!message || xrtJsonWriterEnd(writer));
	char* json = ok && xrtJsonWriterFinish(writer) ? xrtJsonWriterTake(writer, size) : NULL;
	xrtJsonWriterFree(writer);
	return json;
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
