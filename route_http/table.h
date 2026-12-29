typedef struct {
	const char* key;
	enum { TABLE_TEXT, TABLE_INT, TABLE_INT32, TABLE_LOG, TABLE_BOOL,
		TABLE_TIME, TABLE_OPTIONAL_TIME } type;
	const char* missing; /* 可选时间非正时的显示文本，NULL 表示省略该字段。 */
} TableColumn;

#define TABLE_COLUMN_COUNT(columns) ((int)(sizeof(columns) / sizeof((columns)[0])))

typedef struct {
	const TableColumn* fields;
	int count;
	const char* message;
	bool (*extra)(xjsonwriter*);
} TableFormat;

#define TABLE_FIELDS(columns) columns, TABLE_COLUMN_COUNT(columns)

/* 查询片段只使用程序中的固定 SQL。筛选值按非空顺序绑定，计数和取数共用条件。 */
typedef struct TableQuery {
	const char* columns;
	const char* source;
	const char* order;
	int64 id;
	const char* filters[5];
	int defaultLimit;
	DBPage* prepared;
	DBList* orderedList; /* Same filters, with a plan that avoids sorting large results. */
	int maxSort;
	TableFormat format;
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

static bool Table_SetText(xvalue* row, const char* key, sqlite3_stmt* stmt, int col, size_t* remaining)
{
	xstrview value;
	return Table_ReadText(stmt, col, remaining, &value, NULL) && ValueSetOwn(row, key, xrtValueString(value));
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

static int64 Table_Number(sqlite3_stmt* stmt, int i, const TableColumn* col)
{
	return (col->type == TABLE_INT32 || col->type == TABLE_BOOL) ? sqlite3_column_int(stmt, i) : sqlite3_column_int64(stmt, i);
}

static bool Table_IsTime(const TableColumn* col)
{
	return col->type == TABLE_TIME || col->type == TABLE_OPTIONAL_TIME;
}

static xvalue* Table_ReadColumns(sqlite3_stmt* stmt, const TableColumn* columns, int count, size_t* remaining)
{
	if (sqlite3_column_count(stmt) < count) return NULL;
	xvalue* row = ValueObject();
	for (int i = 0; row && i < count; ++i) {
		const TableColumn* col = columns + i;
		bool ok;
		if (col->type == TABLE_LOG) ok = Table_LogText(row, col->key, stmt, i, remaining);
		else if (col->type == TABLE_TEXT) ok = Table_SetText(row, col->key, stmt, i, remaining);
		else if (Table_IsTime(col)) {
			int64 us = sqlite3_column_int64(stmt, i);
			if (col->type == TABLE_OPTIONAL_TIME && us <= 0) {
				if (!col->missing) continue;
				ok = ValueSetText(row, col->key, col->missing);
			} else ok = DB_SetTimeText(row, col->key, us);
		} else if (col->type == TABLE_BOOL) ok = ValueSetBool(row, col->key, sqlite3_column_int(stmt, i) != 0);
		else ok = ValueSetInt(row, col->key, Table_Number(stmt, i, col));
		if (ok) continue;
		xrtValueRelease(row);
		return NULL;
	}
	return row;
}

static xvalue* Table_ReadObject(sqlite3_stmt* stmt, const TableColumn* columns, int count, size_t remaining)
{
	return Table_ReadColumns(stmt, columns, count, &remaining);
}

/* 调度任务列表列数最多。先验证列数，再使用栈上临时空间。 */
enum { TABLE_SNAPSHOT_COLUMNS = 31 };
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
		if (columns[i].type != TABLE_TEXT && columns[i].type != TABLE_LOG)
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

/* 显示精度为秒，只在同一份响应内复用上次转换的文本。 */
typedef struct {
	int64 second;
	size_t length;
	char text[40];
} TableTime;

static bool Table_WriteRow(xjsonwriter* writer, const TableColumn* columns, int count, const TableCell* row, TableTime* last)
{
	if (!xrtJsonWriterObject(writer)) return false;
	const char* data = (const char*)(row + count);
	for (int i = 0; i < count; ++i) {
		const char* key = columns[i].key;
		bool missing = columns[i].type == TABLE_OPTIONAL_TIME && row[i].number <= 0;
		if (missing && !columns[i].missing) continue;
		if (columns[i].type == TABLE_LOG && row[i].text.base64) {
			char* field = xrtFormat("%sEncoding", key);
			bool ok = field && xrtJsonWriterName(writer, xrtStrView(field)) && xrtJsonWriterString(writer, xrtStrView("base64"));
			xrtFree(field);
			if (!ok) return false;
		}
		if (!xrtJsonWriterName(writer, xrtStrView(key))) return false;
		if (columns[i].type == TABLE_TEXT || columns[i].type == TABLE_LOG) {
			if (!xrtJsonWriterString(writer, xrtStrViewN(data, row[i].text.size))) return false;
			data += row[i].text.size;
		} else if (missing) {
			if (!xrtJsonWriterString(writer, xrtStrView(columns[i].missing))) return false;
		} else if (Table_IsTime(&columns[i])) {
			int64 us = row[i].number, second = us / 1000000;
			if (us < 0 && us % 1000000) --second;
			if (!last->length || last->second != second) {
				last->second = second;
				last->length = DB_FormatTime(last->text, sizeof(last->text), us);
				if (last->length >= sizeof(last->text)) return false;
			}
			if (!xrtJsonWriterString(writer, xrtStrViewN(last->text, last->length))) return false;
		} else if (columns[i].type == TABLE_BOOL) {
			if (!xrtJsonWriterBool(writer, row[i].number != 0)) return false;
		} else if (!xrtJsonWriterInt(writer, row[i].number)) return false;
	}
	return xrtJsonWriterEnd(writer);
}

/* 先复制查询结果，释放游标后再格式化本地时间和 JSON。 */
static bool Table_Snapshot(sqlite3_stmt* stmt, const TableFormat* format, size_t limit, xptrarray* rows, size_t* used)
{
	const TableColumn* columns = format->fields;
	int count = format->count;
	if (!stmt || count > TABLE_SNAPSHOT_COLUMNS || sqlite3_column_count(stmt) != count || !xrtPtrArrayInit(rows)) return false;
	size_t remaining = limit, rowMin = 1;
	for (int i = 0; i < count; ++i) {
		if (columns[i].type == TABLE_OPTIONAL_TIME && !columns[i].missing) continue;
		rowMin += strlen(columns[i].key) + (columns[i].type == TABLE_TEXT || columns[i].type == TABLE_LOG ? 6 : 5);
	}
	int rc;
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		if (remaining < rowMin) return false;
		remaining -= rowMin;
		TableCell* row = Table_CopyRow(stmt, columns, count, &remaining);
		if (!row || !xrtPtrArrayPush(rows, row)) {
			xrtFree(row);
			return false;
		}
	}
	if (used) *used = limit - remaining;
	return rc == SQLITE_DONE;
}

/* 消费快照，包括读取失败时的部分结果。无分页计数时沿用菜单或导出格式。 */
static char* Table_Encode(XS_ResponseObject resp, const TableFormat* format, xptrarray* rows,
	bool ok, const int64* total, size_t* size)
{
	xjsonwriteconfig config = Http_JsonConfig(resp);
	xjsonwriter* writer = ok ? xrtJsonWriterCreate(&config) : NULL;
	bool envelope = total || format->message;
	ok = writer != NULL;
	if (ok && envelope) {
		ok = xrtJsonWriterObject(writer) && xrtJsonWriterName(writer, xrtStrView("result")) && xrtJsonWriterBool(writer, true);
		if (total) ok = ok && xrtJsonWriterName(writer, xrtStrView("code")) && xrtJsonWriterInt(writer, 0) &&
			xrtJsonWriterName(writer, xrtStrView("count")) && xrtJsonWriterInt(writer, *total);
		if (format->message) ok = ok && xrtJsonWriterName(writer, xrtStrView("message")) &&
			xrtJsonWriterString(writer, xrtStrView(format->message));
		if (!total) ok = ok && xrtJsonWriterName(writer, xrtStrView("count")) && xrtJsonWriterInt(writer, rows->Count);
		ok = ok && xrtJsonWriterName(writer, xrtStrView("data"));
	}
	ok = ok && xrtJsonWriterArray(writer);
	TableTime last = {0};
	for (size_t i = 0; i < rows->Count; ++i) {
		TableCell* row = xrtPtrArrayGet(rows, i);
		ok = ok && Table_WriteRow(writer, format->fields, format->count, row, &last);
		xrtFree(row);
	}
	xrtPtrArrayUnit(rows);
	ok = ok && xrtJsonWriterEnd(writer) && (!format->extra || format->extra(writer)) && (!envelope || xrtJsonWriterEnd(writer));
	char* json = ok && xrtJsonWriterFinish(writer) ? xrtJsonWriterTake(writer, size) : NULL;
	xrtJsonWriterFree(writer);
	return json;
}

static char* Table_JsonRows(XS_ResponseObject resp, sqlite3_stmt* stmt, const TableColumn* columns, int count,
	bool prepared, const char* message, size_t* size)
{
	TableFormat format = {columns, count, message};
	xptrarray rows = {0};
	bool ok = Table_Snapshot(stmt, &format, Http_JsonConfig(resp).MaxOutputBytes, &rows, NULL);
	if (prepared) sqlite3_reset(stmt);
	else sqlite3_finalize(stmt);
	return Table_Encode(resp, &format, &rows, ok, NULL, size);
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

static void Table_Reply(XS_ResponseObject resp, xvalue* data, int64 count)
{
	xvalue* tbl = xrtValueObject();
	size_t size = 0;
	if (!tbl) {
		xrtValueRelease(data);
		Table_Error(resp);
		return;
	}
	bool ok = ValueSetBool(tbl, "result", true) && ValueSetInt(tbl, "code", 0) && ValueSetInt(tbl, "count", count);
	ok = ValueSetOwn(tbl, "data", data) && ok;
	char* json = ok ? Http_JsonBody(resp, tbl, &size) : NULL;
	if (json) xsHttpReplyAuto(resp, 200, HTTP_CT_JSON, json, size);
	else Table_Error(resp);
	xrtFree(json);
	xrtValueRelease(tbl);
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

enum { TABLE_DEFAULT_MAX_LIMIT = 100 };

/* 先判断页码范围再乘，超出范围返回 -1，避免偏移溢出。 */
static int64 Table_Offset(XS_RequestObject req, int64 count, int defaultLimit, int64 maxLimit, int64* pageSize)
{
	int64 page = XA_QueryInteger(req, "page"), limit = XA_QueryInteger(req, "limit");
	if (page < 1) page = 1;
	if (limit < 1) limit = defaultLimit > 0 ? defaultLimit : 20;
	if (maxLimit <= 0) maxLimit = TABLE_DEFAULT_MAX_LIMIT;
	if (limit > maxLimit) limit = maxLimit;
	*pageSize = limit;
	return count && page - 1 <= (count - 1) / limit ? (page - 1) * limit : -1;
}

static xvalue* Table_Rows(XS_RequestObject req, const TableQuery* query, int64 limit, int64 offset)
{
	xvalue* data = xrtValueArray();
	sqlite3_stmt* stmt = Table_Prepare(query, limit, offset);
	int rc = SQLITE_ERROR;
	size_t remaining = Http_JsonConfig(req).MaxOutputBytes;
	while (stmt && data && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row;
		if (query->format.fields) {
			row = Table_ReadColumns(stmt, query->format.fields, query->format.count, &remaining);
		} else {
			row = xrtValueObject();
			if (!row || !query->readLargeRow || !query->readLargeRow(row, stmt, &remaining)) {
				xrtValueRelease(row);
				break;
			}
		}
		if (!row || !ValueArrayOwn(data, row)) break;
	}
	Table_Close(query, stmt);
	if (rc == SQLITE_DONE) return data;
	xrtValueRelease(data);
	return NULL;
}

typedef struct {
	int64 count;
	xptrarray rows; /* 固定列快照 */
	size_t bytes;   /* 已扣除的字段和行结构预算 */
	xvalue* data;   /* 需要业务计算的列表 */
} TablePage;

static bool Table_Read(XS_RequestObject req, const TableQuery* query, TablePage* page)
{
	/* 取数时保留计数语句的读快照。 */
	sqlite3_stmt* total = Table_Prepare(query, 0, 0);
	bool ok = total && sqlite3_step(total) == SQLITE_ROW;
	if (ok) {
		page->count = sqlite3_column_int64(total, 0);
		int64 limit, offset = Table_Offset(req, page->count, query->defaultLimit, query->maxLimit, &limit);
		if (!query->format.fields) {
			page->data = offset < 0 ? xrtValueArray() : Table_Rows(req, query, limit, offset);
			ok = page->data != NULL;
		} else if (offset >= 0) {
			TableQuery ordered = *query;
			if (query->orderedList && page->count > query->maxSort)
				ordered.prepared = query->filters[1] && *query->filters[1] ?
					&query->orderedList->matching : &query->orderedList->all;
			sqlite3_stmt* stmt = Table_Prepare(&ordered, limit, offset);
			ok = Table_Snapshot(stmt, &query->format, Http_JsonConfig(req).MaxOutputBytes, &page->rows, &page->bytes);
			Table_Close(&ordered, stmt);
		}
	}
	Table_Close(query, total);
	return ok;
}

static void Table_Page(XS_RequestObject req, XS_ResponseObject resp, const TableQuery* query)
{
	TablePage page = {0};
	bool ok = Table_Read(req, query, &page);
	if (query->format.fields) {
		/* 所有游标均已关闭。带 extra 的页面还要读共享状态，小页也不值得二次排队。
		 * 大批量本地时间转换并发争用明显，仅并行处理常规页。锁内记账，给 JSON 转义留余量。 */
		static size_t inFlight;
		bool parallel = ok && !query->format.extra && page.rows.Count <= TABLE_DEFAULT_MAX_LIMIT &&
			page.bytes >= 4096 && page.bytes <= HTTP_BUFFERED_BODY_MAX / 8 - inFlight;
		if (parallel) {
			inFlight += page.bytes;
			xrtMutexUnlock(G_RequestLock);
		}
		size_t size = 0;
		char* json = Table_Encode(resp, &query->format, &page.rows, ok, &page.count, &size);
		if (parallel) {
			xrtMutexLock(G_RequestLock);
			inFlight -= page.bytes;
		}
		if (json) xsHttpReplyAuto(resp, 200, HTTP_CT_JSON, json, size);
		else Table_Error(resp);
		xrtFree(json);
	} else if (ok) Table_Reply(resp, page.data, page.count);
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
