#include "transfer_internal.h"

typedef struct TransferField {
	const char* name;
	const ContentModelColumn* column;
	bool alias;
} TransferField;

static TransferField* Fields;
static size_t FieldCount;
static bool HasCategory;

typedef struct TransferProjection {
	sqlite3_stmt* stmt;
	const TransferField** fields;
	unsigned char* selected;
	size_t count;
} TransferProjection;

static TransferProjection FullProjection, Projections[8];
static unsigned NextProjection;

static size_t Transfer_FindField(const char* name)
{
	for (size_t i = 0; i < FieldCount; i++)
		if (!strcmp(name, Fields[i].name)) return i;
	return FieldCount;
}

static void Transfer_AddAlias(const char* name, const ContentModelColumn* columns)
{
	if (Transfer_FindField(name) != FieldCount) return;
	const ContentModelColumn* column = columns;
	while (column->name && strcmp(column->role, name)) column++;
	Fields[FieldCount++] = (TransferField){name, column->name ? column : NULL, true};
}

static void Transfer_FreeProjection(TransferProjection* projection)
{
	sqlite3_finalize(projection->stmt);
	xrtFree(projection->fields);
	xrtFree(projection->selected);
	memset(projection, 0, sizeof(*projection));
}

static bool Transfer_PrepareProjection(TransferProjection* projection, const unsigned char* selected)
{
	projection->fields = xrtMalloc(FieldCount * sizeof(*projection->fields));
	if (selected) projection->selected = xrtMalloc(FieldCount);
	if (!projection->fields || (selected && !projection->selected)) return false;
	if (selected) memcpy(projection->selected, selected, FieldCount);
	sqlite3_str* sql = sqlite3_str_new(TransferDb);
	sqlite3_str_appendall(sql, "SELECT id,status,is_draft");
	if (HasCategory) sqlite3_str_appendall(sql, ",category_id");
	for (size_t i = 0; i < FieldCount; i++) {
		const TransferField* field = &Fields[i];
		if ((!selected || selected[i]) && field->column && strcmp(field->name, "status") &&
			strcmp(field->name, "id") && strcmp(field->name, "isDraft") && (!HasCategory || strcmp(field->name, "categoryId"))) {
			sqlite3_str_appendf(sql, ",\"%w\"", field->column->column);
			projection->fields[projection->count++] = field;
		}
	}
	sqlite3_str_appendall(sql, " FROM content_item WHERE delete_time=0 ORDER BY id LIMIT ?1 OFFSET ?2");
	char* text = sqlite3_str_finish(sql);
	bool ok = text && sqlite3_prepare_v3(TransferDb, text, -1, SQLITE_PREPARE_PERSISTENT, &projection->stmt, NULL) == SQLITE_OK;
	sqlite3_free(text);
	return ok;
}

static TransferProjection* Transfer_Projection(const TransferSelection* selection)
{
	if (ValueBool(selection->plan, "allFields")) return &FullProjection;
	for (size_t i = 0; i < sizeof(Projections) / sizeof(*Projections); i++)
		if (Projections[i].stmt && !memcmp(selection->selected, Projections[i].selected, FieldCount)) return &Projections[i];
	TransferProjection* projection = &Projections[NextProjection++ % (sizeof(Projections) / sizeof(*Projections))];
	Transfer_FreeProjection(projection);
	if (Transfer_PrepareProjection(projection, selection->selected)) return projection;
	Transfer_FreeProjection(projection);
	return NULL;
}

bool Transfer_StartFields(void)
{
	const ContentModelColumn* columns = Content_ModelColumns();
	size_t count = 0;
	while (columns[count].name) count++;
	Fields = xrtMalloc((count + 6) * sizeof(*Fields));
	if (!Fields) return false;
	for (size_t i = 0; i < count; i++) Fields[FieldCount++] = (TransferField){columns[i].name, &columns[i], false};
	HasCategory = Content_HasCategory();
	Transfer_AddAlias("slug", columns);
	Transfer_AddAlias("summary", columns);
	const char* metadata[] = {"id", "status", "isDraft", "categoryId"};
	for (size_t i = 0; i < (HasCategory ? 4u : 3u); i++)
		if (Transfer_FindField(metadata[i]) == FieldCount) Fields[FieldCount++] = (TransferField){metadata[i], NULL, false};

	return Transfer_PrepareProjection(&FullProjection, NULL);
}

void Transfer_StopFields(void)
{
	Transfer_FreeProjection(&FullProjection);
	for (size_t i = 0; i < sizeof(Projections) / sizeof(*Projections); i++) Transfer_FreeProjection(&Projections[i]);
	NextProjection = 0;
	xrtFree(Fields);
	Fields = NULL;
	FieldCount = 0;
}

static bool Transfer_AppendName(xvalue* rows, const char* name)
{
	xvalue* field = xrtValueString(xrtStrView(name));
	bool ok = field && ValueArrayRef(rows, field);
	xrtValueRelease(field);
	return ok;
}

bool Transfer_SelectFields(TransferSelection* selection, const xvalue* fields)
{
	if (fields && xrtValueType(fields) != XVALUE_ARRAY) return false;
	selection->plan = ValueObject();
	selection->selected = xrtMalloc(FieldCount);
	xvalue* available = ValueArray(), *requested = ValueArray(), *exported = ValueArray(), *ignored = ValueArray();
	bool all = !fields || ValueCount(fields) == 0;
	bool ok = selection->plan && selection->selected && available && requested && exported && ignored;
	if (ok) memset(selection->selected, all, FieldCount);
	for (size_t i = 0; ok && i < FieldCount; i++) ok = Transfer_AppendName(available, Fields[i].name);
	for (size_t i = 0; ok && !all && i < ValueCount(fields); i++) {
		const xvalue* item = xrtValueArrayGet(fields, i);
		xstrview name;
		if (!xrtValueGetString(item, &name) || memchr(name.Data, 0, name.Size)) { ok = false; break; }
		if (Transfer_Blank(name.Data)) continue;
		size_t field = Transfer_FindField(name.Data);
		ok = ValueArrayRef(requested, item) && ValueArrayRef(field == FieldCount ? ignored : exported, item);
		if (field != FieldCount) selection->selected[field] = 1;
	}
	ok = ok && ValueSetBool(selection->plan, "allFields", all) && ValueSetRef(selection->plan, "availableFields", available) &&
		ValueSetRef(selection->plan, "requestedFields", requested) &&
		ValueSetRef(selection->plan, "exportedFields", all ? available : exported) && ValueSetRef(selection->plan, "ignoredFields", ignored);
	xrtValueRelease(available);
	xrtValueRelease(requested);
	xrtValueRelease(exported);
	xrtValueRelease(ignored);
	return ok;
}

void Transfer_FreeSelection(TransferSelection* selection)
{
	xrtValueRelease(selection->plan);
	xrtFree(selection->selected);
}

xvalue* Transfer_ImportFields(const TransferSelection* selection, const xvalue* row)
{
	xvalue* data = ValueObject();
	bool ok = data != NULL;
	for (size_t i = 0; ok && i < FieldCount; i++) {
		const TransferField* field = &Fields[i];
		if (!selection->selected[i] || !field->column) continue;
		const char* target = field->column->name;
		const xvalue* value = ValueGet(row, field->name);
		if (value && (!field->alias || !ValueHas(data, target))) ok = ValueSetRef(data, target, value);
	}
	if (ok) return data;
	xrtValueRelease(data);
	return NULL;
}

static bool Transfer_AppendCell(xvalue* row, const TransferField* field, sqlite3_stmt* stmt, int index)
{
	int type = sqlite3_column_type(stmt, index);
	if (type == SQLITE_NULL) return field->alias || ValueSetOwn(row, field->name, xrtValueNull());
	switch (field->column->storage) {
	case CONTENT_VALUE_INTEGER: return ValueSetInt(row, field->name, sqlite3_column_int64(stmt, index));
	case CONTENT_VALUE_BOOLEAN: return ValueSetBool(row, field->name, sqlite3_column_int(stmt, index) != 0);
	case CONTENT_VALUE_REAL: return ValueSetFloat(row, field->name, sqlite3_column_double(stmt, index));
	case CONTENT_VALUE_JSON: {
		const char* text = (const char*)sqlite3_column_text(stmt, index);
		xvalue* value = text ? xrtJsonParse(xrtStrViewN(text, (size_t)sqlite3_column_bytes(stmt, index))) : NULL;
		return value && ValueSetOwn(row, field->name, value);
	}
	default: {
		const char* text = (const char*)sqlite3_column_text(stmt, index);
		return text && ValueSetOwn(row, field->name, xrtValueString(xrtStrViewN(text, sqlite3_column_bytes(stmt, index))));
	}
	}
}

xvalue* Transfer_ExportFields(const TransferSelection* selection, TransferPage* page)
{
	TransferProjection* projection = Transfer_Projection(selection);
	if (!projection) return NULL;
	sqlite3_stmt* count = TransferSql[TRANSFER_CONTENT_COUNT];
	bool ok = sqlite3_step(count) == SQLITE_ROW;
	if (ok) page->total = sqlite3_column_int64(count, 0);
	Pack_Reset(count);
	sqlite3_stmt* stmt = projection->stmt;
	xvalue* rows = ValueArray();
	ok = ok && rows && Pack_BindInt(stmt, 1, page->offset >= page->total ? 0 : page->limit) &&
		Pack_BindInt(stmt, 2, page->offset);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = row && ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0)) &&
			ValueSetInt(row, "status", sqlite3_column_int64(stmt, 1)) && ValueSetBool(row, "isDraft", sqlite3_column_int(stmt, 2) != 0) &&
			(!HasCategory || ValueSetInt(row, "categoryId", sqlite3_column_int64(stmt, 3)));
		for (size_t i = 0; ok && i < projection->count; i++)
			ok = Transfer_AppendCell(row, projection->fields[i], stmt, (int)i + (HasCategory ? 4 : 3));
		ok = ok && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	Pack_Reset(stmt);
	if (ok && rc == SQLITE_DONE) return rows;
	xrtValueRelease(rows);
	return NULL;
}

void Transfer_FieldPlan(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	xvalue* body = Transfer_Body(req, resp);
	if (!body) return;
	TransferSelection selection = {0};
	xvalue* reply = ValueObject();
	bool ok = reply && Transfer_SelectFields(&selection, ValueGet(body, "fields")) && ValueSetRef(reply, "data", selection.plan);
	Transfer_FreeSelection(&selection);
	xrtValueRelease(body);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? "field plan ready" : "could not build field plan");
}
