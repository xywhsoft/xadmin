/* Generation-time assembly for the native core. Legacy capability models
 * continue to use their existing generator while packages are migrated. */
typedef struct ContentCoreFile {
	const char* path;
	const char* source;
	char* data;
} ContentCoreFile;

static bool ContentCore_RequiresNative(xvalue* spec)
{
	xvalue* pages = ValueGet(spec, "pages");
	const char* theme = ValueText(pages, "theme");
	if ((theme && *theme && strcmp(theme, "default")) || ValueCount(ValueGet(pages, "siteModels"))) return true;
	xvalue* caps = ValueGet(spec, "capabilities");
	for (size_t i = 0; i < ValueCount(caps); ++i) {
		xvalue* cap = xrtValueArrayGet(caps, i);
		if (!Content_CapabilityEnabled(cap)) continue;
		const char* key = ValueText(cap, "key");
		const char* stages = ValueText(ValueGet(cap, "config"), "reviewStages");
		if (key && !strcmp(key, "content.workflow") && stages && *stages) return true;
	}
	return false;
}

static bool ContentCore_Eligible(xvalue* spec)
{
	xvalue* fields = ValueGet(spec, "fields");
	for (size_t i = 0; i < ValueCount(fields); i++) {
		bool legacy;
		if (ContentCore_FieldIssue(xrtValueArrayGet(fields, i), &legacy)) return false;
	}
	return true;
}

static bool ContentCore_FieldPublic(xvalue* field)
{
	return !ValueHas(field, "public") || ValueBool(field, "public");
}

static const char* ContentCore_PrivateField(xvalue* spec)
{
	xvalue* fields = ValueGet(spec, "fields");
	for (size_t i = 0; i < ValueCount(fields); i++) {
		xvalue* field = xrtValueArrayGet(fields, i);
		if (!ContentCore_FieldPublic(field)) return ValueText(field, "name");
	}
	return NULL;
}

static bool ContentCore_Text(xstrbuf* out, const char* text)
{
	return xrtStrBufAppend(out, xrtStrView(text));
}

/* Break large static page assets into C literals that TCC can concatenate. */
static bool ContentCore_Literal(xstrbuf* out, const char* text)
{
	if (!text) return false;
	if (!*text) return ContentCore_Text(out, "\"\"");
	while (*text) {
		size_t length = 0;
		while (length < 1024 && text[length]) length++;
		while (((unsigned char)text[length] & 0xc0) == 0x80) length++;
		char* part = xrtStrDupN(text, length);
		char* escaped = part ? Content_EscapeCString(part) : NULL;
		bool ok = escaped && xrtStrBufAppendFormat(out, "\"%s\"\n", escaped);
		xrtFree(escaped); xrtFree(part);
		if (!ok) return false;
		text += length;
	}
	return true;
}

static bool ContentCore_Asset(xstrbuf* out, const char* identifier, const char* text)
{
	return xrtStrBufAppendFormat(out, "static const char %s[] =\n", identifier) &&
		ContentCore_Literal(out, text) && ContentCore_Text(out, ";\n");
}

static char* ContentCore_Response(const char* spec, const char* schema, const char* managed,
	const char* contracts, const char* plugin, const char* title, bool publicOnly)
{
	xvalue* root = ValueObject(), *data = ValueObject();
	xvalue* model = spec ? JsonParseN(spec, 0) : NULL;
	xvalue* form = schema ? JsonParseN(schema, 0) : NULL;
	xvalue* metadata = managed ? JsonParseN(managed, 0) : NULL;
	xvalue* api = contracts ? JsonParseN(contracts, 0) : NULL;
	if (publicOnly && model) {
		xrtValueObjectRemove(model, XRT_STR_LITERAL("capabilitySlots"));
		xvalue* entity = ValueGet(model, "entity");
		xvalue* fields = ValueGet(entity, "fields");
		xvalue* visible = ValueArray();
		bool ok = visible != NULL;
		for (size_t i = 0; ok && i < ValueCount(fields); i++) {
			xvalue* field = xrtValueArrayGet(fields, i);
			if (ContentCore_FieldPublic(field)) ok = ValueArrayRef(visible, field);
		}
		ok = ok && ValueSetRef(entity, "fields", visible);
		xrtValueRelease(visible);
		if (!ok) { xrtValueRelease(model); model = NULL; }
	}
	bool ok = root && data && model && api && (publicOnly || (form && metadata)) &&
		ValueSetBool(root, "result", true) && ValueSetRef(root, "data", data) &&
		ValueSetText(data, "pluginXid", plugin) && ValueSetText(data, "title", title) &&
		ValueSetBool(data, "draftEnabled", true) && ValueSetRef(data, "spec", model) &&
		(publicOnly || (ValueSetRef(data, "schema", form) && ValueSetRef(data, "managed", metadata))) &&
		ValueSetRef(data, "contracts", api) && ValueSetOwn(data, "fieldTypes", ValueObject());
	char* result = ok ? Content_StringifyJson(root, false) : NULL;
	xrtValueRelease(root); xrtValueRelease(data); xrtValueRelease(model); xrtValueRelease(form);
	xrtValueRelease(metadata); xrtValueRelease(api);
	return result;
}

static char* ContentCore_PublicContracts(const char* contracts)
{
	xvalue* value = contracts ? JsonParseN(contracts, 0) : NULL;
	xvalue* capabilities = ValueGet(value, "capabilities");
	xvalue* packs = ValueGet(value, "abilityPacks");
	for (size_t i = 0; i < ValueCount(capabilities); i++) {
		xvalue* item = xrtValueArrayGet(capabilities, i);
		xrtValueObjectRemove(item, XRT_STR_LITERAL("config"));
		xrtValueObjectRemove(item, XRT_STR_LITERAL("mount"));
	}
	for (size_t i = 0; i < ValueCount(packs); i++) {
		xvalue* item = xrtValueArrayGet(packs, i);
		xrtValueObjectRemove(item, XRT_STR_LITERAL("instanceConfig"));
		xrtValueObjectRemove(item, XRT_STR_LITERAL("mount"));
	}
	char* result = value ? Content_StringifyJson(value, false) : NULL;
	xrtValueRelease(value);
	return result;
}

static bool ContentCore_Selected(const xvalue* fields, const char* name)
{
	return !ValueCount(fields) || Content_ValueArrayTextContains((xvalue*)fields, name);
}

static const char* ContentCore_FieldKind(xvalue* field, const char** affinity)
{
	const char* type = Content_TextOr(ValueText(ValueGet(field, "storage"), "type"),
		Content_TextOr(ValueText(field, "type"), "text"));
	if (!strcmp(type, "json") || ContentCore_ArrayField(field)) {
		*affinity = "TEXT";
		return "Json";
	}
	if (!strcmp(type, "boolean") || !strcmp(type, "bool") || !strcmp(type, "switch") || !strcmp(type, "checkbox")) {
		*affinity = "INTEGER";
		return "Boolean";
	}
	if (!strcmp(type, "integer") || !strcmp(type, "int")) {
		*affinity = "INTEGER";
		return "Integer";
	}
	if (!strcmp(type, "real") || !strcmp(type, "number") || !strcmp(type, "float") || !strcmp(type, "double")) {
		*affinity = "REAL";
		return "Real";
	}
	*affinity = "TEXT";
	return "Text";
}

/* The compatibility generator still reads payload_json for some operations.
 * Build SQL once for transition from a native image that wrote typed columns. */
static char* ContentCore_BuildLegacyBridge(xvalue* spec)
{
	xstrbuf output = {0}, sql = {0};
	xvalue* fields = ValueGet(spec, "fields");
	char* title = Content_R2ResolveRoleField(spec, "title", "title");
	char* status = Content_R2ResolveRoleField(spec, "status", "status");
	bool ok = ContentCore_Text(&output, "static const char* const CONTENT_LEGACY_PAYLOAD_SQL[] = {\n");
	for (size_t i = 0; ok && i < ValueCount(fields); i++) {
		xvalue* field = xrtValueArrayGet(fields, i);
		const char* name = ValueText(field, "name");
		const char* affinity;
		const char* kind = ContentCore_FieldKind(field, &affinity);
		char column[108];
		if (title && !strcmp(name, title)) { strcpy(column, "title"); kind = "Text"; }
		else if (status && !strcmp(name, status)) { strcpy(column, "status"); kind = "Integer"; }
		else snprintf(column, sizeof(column), "\"f_%s\"", Content_FieldStorageKey(field));
		if (i % 32 == 0) ok = ContentCore_Text(&sql,
			"UPDATE content_item SET payload_json=json_set(CASE WHEN json_valid(payload_json) THEN payload_json ELSE '{}' END");
		ok = ok && xrtStrBufAppendFormat(&sql, ",'$.\"%s\"',", name);
		if (ok && !strcmp(kind, "Boolean"))
			ok = xrtStrBufAppendFormat(&sql, "CASE %s WHEN 0 THEN json('false') WHEN 1 THEN json('true') ELSE %s END", column, column);
		else if (ok && !strcmp(kind, "Json"))
			ok = xrtStrBufAppendFormat(&sql, "json(%s)", column);
		else if (ok) ok = ContentCore_Text(&sql, column);
		if (ok && (i % 32 == 31 || i + 1 == ValueCount(fields))) {
			ok = ContentCore_Text(&sql, ")") && ContentCore_Literal(&output, sql.Data) && ContentCore_Text(&output, ",\n");
			xrtStrBufFree(&sql);
			xrtStrBufInit(&sql);
		}
	}
	ok = ok && ContentCore_Text(&output, "NULL\n};\n");
	char* slug = Content_R2ResolveRoleField(spec, "slug", "slug");
	char* legacySlugSql = xrtFormat("UPDATE content_item SET slug_value=COALESCE(CAST(json_extract(payload_json,'$.\"%s\"') AS TEXT),'')",
		Content_TextOr(slug, "slug"));
	ok = ok && legacySlugSql && xrtStrBufAppendFormat(&output, "#define CONTENT_LEGACY_DEFAULT_SLUG %d\n", !slug) &&
		ContentCore_Text(&output, "static const char* CONTENT_LEGACY_SLUG_SQL = ") &&
		ContentCore_Literal(&output, legacySlugSql) && ContentCore_Text(&output, ";\n");
	char* result = ok ? xrtStrBufTake(&output) : NULL;
	xrtStrBufFree(&sql);
	xrtStrBufFree(&output);
	xrtFree(title);
	xrtFree(status);
	xrtFree(slug);
	xrtFree(legacySlugSql);
	return result;
}

static int ContentCore_DefaultSort(const char* spec, bool* ascending)
{
	static const char* keys[] = {"id", "title", "status", "create_time", "update_time"};
	*ascending = false;
	if (!spec || !*spec) return 4;
	if (!strcmp(spec, "create_desc")) return 3;
	if (!strcmp(spec, "update_desc")) return 4;
	for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
		size_t length = strlen(keys[i]);
		if (!strncmp(spec, keys[i], length) && (!strcmp(spec + length, "_asc") || !strcmp(spec + length, "_desc"))) {
			*ascending = !strcmp(spec + length, "_asc");
			return (int)i;
		}
	}
	return 4;
}

/* Generate one binding for a typed default. The write path parses only the
 * incoming request and never parses a second JSON value for model defaults. */
static bool ContentCore_DefaultBind(xstrbuf* out, const char* kind, int index, const xvalue* value)
{
	if (xrtValueType(value) == XVALUE_NULL)
		return xrtStrBufAppendFormat(out, "sqlite3_bind_null(stmt,%d)", index);
	if (!strcmp(kind, "Text")) {
		const char* text = ValueTextOf(value);
		return text && xrtStrBufAppendFormat(out, "sqlite3_bind_text(stmt,%d,", index) &&
			ContentCore_Literal(out, text) && ContentCore_Text(out, ",-1,SQLITE_STATIC)");
	}
	if (!strcmp(kind, "Json")) {
		char* text = Content_StringifyJson(value, false);
		bool ok = text && xrtStrBufAppendFormat(out, "sqlite3_bind_text(stmt,%d,", index) &&
			ContentCore_Literal(out, text) && ContentCore_Text(out, ",-1,SQLITE_STATIC)");
		xrtFree(text);
		return ok;
	}
	if (!strcmp(kind, "Boolean")) {
		bool enabled = false;
		int64 integer = 0;
		if (!xrtValueGetBool(value, &enabled)) {
			if (!xrtValueGetInt(value, &integer) || (integer != 0 && integer != 1)) return false;
			enabled = integer != 0;
		}
		return xrtStrBufAppendFormat(out, "sqlite3_bind_int(stmt,%d,%d)", index, enabled);
	}
	int64 integer;
	if (!strcmp(kind, "Integer")) {
		const char* text = ValueTextOf(value);
		return (xrtValueGetInt(value, &integer) || (text && xrtIntParse(xrtStrView(text), 10, 0, &integer))) &&
			xrtStrBufAppendFormat(out, "sqlite3_bind_int64(stmt,%d,(int64)0x%llxULL)", index, (unsigned long long)integer);
	}
	double real;
	if (!xrtValueGetFloat(value, &real)) {
		const char* text;
		char* end;
		if (xrtValueGetInt(value, &integer)) real = (double)integer;
		else if ((text = ValueTextOf(value)) && *text) {
			real = strtod(text, &end);
			if (*end) return false;
		} else return false;
	}
	xvalue* number = xrtValueFloat(real);
	char* literal = number ? Content_StringifyJson(number, false) : NULL;
	bool ok = literal && strcmp(literal, "null") != 0 &&
		xrtStrBufAppendFormat(out, "sqlite3_bind_double(stmt,%d,%s)", index, literal);
	xrtFree(literal);
	xrtValueRelease(number);
	return ok;
}

static bool ContentCore_EmitMigration(xstrbuf* columns, xvalue* migrations, const char* name,
	const char* key, const char* column, const char* affinity, const char* legacyColumn, bool json, bool array)
{
	char* ddl = xrtFormat("ALTER TABLE content_item ADD COLUMN \"%s\" %s", column, affinity);
	const char* expression = json ? "payload_json -> '$.\"%s\"'" : "json_extract(payload_json,'$.\"%s\"')";
	/* Legacy upload/list components can store an array as a JSON string. */
	char* extract = array ? xrtFormat(
		"CASE WHEN json_type(payload_json,'$.\"%s\"')='text' AND json_valid(json_extract(payload_json,'$.\"%s\"')) "
		"THEN CASE WHEN json_type(json_extract(payload_json,'$.\"%s\"'))='array' THEN json_extract(payload_json,'$.\"%s\"') "
		"ELSE payload_json -> '$.\"%s\"' END ELSE payload_json -> '$.\"%s\"' END", name, name, name, name, name, name) :
		xrtFormat(expression, name);
	char* backfill = extract ? xrtFormat("UPDATE content_item SET \"%s\"=%s "
		"WHERE CASE WHEN json_valid(payload_json) THEN json_type(payload_json,'$.\"%s\"') END IS NOT NULL", column, extract, name) : NULL;
	xrtFree(extract);
	char* importPrior = legacyColumn ? xrtFormat(
		"UPDATE content_item SET \"%s\"=CAST(\"%s\" AS TEXT) WHERE \"%s\" IS NULL AND \"%s\"<>'' "
		"AND CASE WHEN json_valid(payload_json) THEN json_type(payload_json,'$.\"%s\"') END IS NULL",
		column, legacyColumn, column, legacyColumn, name) : NULL;
	xvalue* migration = ValueObject();
	bool ok = ddl && backfill && (!legacyColumn || importPrior) && migration && ValueSetText(migration, "field", name) &&
		ValueSetText(migration, "storageKey", key) && ValueSetText(migration, "column", column) &&
		ValueSetText(migration, "affinity", affinity) && ValueSetText(migration, "addSql", ddl) &&
		ValueSetText(migration, "backfillSql", backfill) &&
		(!legacyColumn || (ValueSetText(migration, "legacyColumn", legacyColumn) && ValueSetText(migration, "importLegacySql", importPrior))) &&
		ValueArrayRef(migrations, migration) &&
		xrtStrBufAppendFormat(columns, "\t{\"%s\",\"%s\",", column, affinity) &&
		ContentCore_Literal(columns, ddl) && ContentCore_Text(columns, ",") &&
		ContentCore_Literal(columns, backfill) && ContentCore_Text(columns, ",") &&
		(legacyColumn ? ContentCore_Literal(columns, legacyColumn) && ContentCore_Text(columns, ",") &&
			ContentCore_Literal(columns, importPrior) : ContentCore_Text(columns, "NULL,NULL")) && ContentCore_Text(columns, "},\n");
	xrtValueRelease(migration);
	xrtFree(ddl);
	xrtFree(backfill);
	xrtFree(importPrior);
	return ok;
}

static bool ContentCore_EmitBinding(xstrbuf* bind, xvalue* field, const char* name, const char* kind, int index)
{
	const xvalue* defaultValue = ValueGet(field, "defaultValue");
	if (!defaultValue) defaultValue = ValueGet(field, "default");
	if (!defaultValue) defaultValue = ValueGet(ValueGet(field, "storage"), "default");
	const char* defaultText = ValueTextOf(defaultValue);
	if (defaultText && !*defaultText && strcmp(kind, "Text")) defaultValue = NULL;
	bool usableDefault = defaultValue && xrtValueType(defaultValue) != XVALUE_NULL && (!defaultText || *defaultText);
	bool ok = xrtStrBufAppendFormat(bind, "\t{ const xvalue* value = ValueGet(data, \"%s\");\n", name);
	if (ok && ValueBool(field, "required"))
		ok = xrtStrBufAppendFormat(bind, "\t  if (!draft && (value ? !Core_HasValue(value) : !%d)) return false;\n", usableDefault);
	if (ok && defaultValue)
		ok = ContentCore_Text(bind, "\t  if (!value) { if (") &&
			ContentCore_DefaultBind(bind, kind, index, defaultValue) &&
			ContentCore_Text(bind, " != SQLITE_OK) return false; } else ");
	return ok && xrtStrBufAppendFormat(bind, "\t  if (!Core_Bind%s(stmt, %d, value)) return false; }\n", kind, index);
}

static bool ContentCore_EmitValidation(xstrbuf* out, xvalue* field, const char* name)
{
	bool array = ContentCore_ArrayField(field);
	const xvalue* rules = ValueGet(field, "validation");
	if (!array && !ValueCount(rules)) return true;
	const char* pattern = ValueText(rules, "pattern");
	const xvalue* value = ValueGet(field, "defaultValue");
	if (!value) value = ValueGet(field, "default");
	if (!value) value = ValueGet(ValueGet(field, "storage"), "default");
	const char* defaultText = ValueTextOf(value);
	if (array && defaultText && !*defaultText) value = NULL;
	char* defaultJson = value ? Content_StringifyJson(value, false) : NULL;
	const xvalue* min = ValueGet(rules, "min");
	const xvalue* max = ValueGet(rules, "max");
	char* lower = min ? Content_StringifyJson(min, false) : NULL;
	char* upper = max ? Content_StringifyJson(max, false) : NULL;
	bool ok = (!value || defaultJson) && (!min || lower) && (!max || upper) &&
		xrtStrBufAppendFormat(out, "\t{.field=\"%s\",.error=\"invalid content field: %s\",.pattern=", name, name) &&
		(pattern ? ContentCore_Literal(out, pattern) : ContentCore_Text(out, "NULL")) &&
		ContentCore_Text(out, ",.defaultJson=") &&
		(defaultJson ? ContentCore_Literal(out, defaultJson) : ContentCore_Text(out, "NULL")) &&
		xrtStrBufAppendFormat(out, ",.arrayOnly=%d,.hasMin=%d,.hasMax=%d,.min=%s,.max=%s",
			array, min != NULL, max != NULL, Content_TextOr(lower, "0"), Content_TextOr(upper, "0"));
	const char* const limits[] = {"minLength", "maxLength", "minItems", "maxItems"};
	for (size_t i = 0; ok && i < sizeof(limits) / sizeof(*limits); i++)
		ok = xrtStrBufAppendFormat(out, ",.%s=%lld", limits[i],
			(long long)(ValueHas(rules, limits[i]) ? ValueInt(rules, limits[i]) : -1));
	xrtFree(defaultJson);
	xrtFree(lower);
	xrtFree(upper);
	return ok && ContentCore_Text(out, "},\n");
}

static const xvalue* ContentCore_FieldChoices(const xvalue* field)
{
	const xvalue* component = ValueGet(field, "component");
	const xvalue* owners[] = {field, component, ValueGet(component, "props")};
	for (size_t i = 0; i < sizeof(owners) / sizeof(*owners); i++) {
		const xvalue* choices = ValueGet(owners[i], "list");
		if (xrtValueType(choices) == XVALUE_ARRAY) return choices;
		choices = ValueGet(owners[i], "options");
		if (xrtValueType(choices) == XVALUE_ARRAY) return choices;
	}
	return NULL;
}

static char* ContentCore_FieldSearchExpression(const xvalue* field, const char* prefix, const char* column, const char* kind)
{
	bool boolean = !strcmp(kind, "Boolean");
	const xvalue* choices = ContentCore_FieldChoices(field);
	if (!boolean && !ValueCount(choices)) return xrtStrDup("");
	char* raw = boolean ? xrtFormat("CASE content_item.\"%s%s\" WHEN 0 THEN 'false' WHEN 1 THEN 'true' ELSE '' END", prefix, column) :
		xrtFormat("coalesce(CAST(content_item.\"%s%s\" AS TEXT),'')", prefix, column);
	if (raw && !strcmp(kind, "Real")) {
		xrtFree(raw);
		raw = xrtFormat("CASE WHEN content_item.\"%s%s\" IS NULL THEN '' ELSE printf('%%g',content_item.\"%s%s\") END",
			prefix, column, prefix, column);
	}
	xstrbuf branches = {0};
	bool ok = raw != NULL;
	for (size_t i = 0; ok && i < ValueCount(choices); i++) {
		const xvalue* choice = xrtValueArrayGet(choices, i);
		const char* label = ValueText(choice, "label");
		if (!label || !*label) label = ValueText(choice, "title");
		if (!label || !*label) label = ValueText(choice, "text");
		const xvalue* value = ValueGet(choice, "value");
		if (!value) value = ValueGet(choice, "key");
		if (!label || !*label || !value) continue;
		const char* text = ValueTextOf(value);
		char* owned = NULL;
		if (!text && xrtValueType(value) == XVALUE_BOOL) text = ValueBoolOf(value) ? "true" : "false";
		else if (!text && xrtValueType(value) == XVALUE_INT) {
			text = owned = xrtFormat("%lld", (long long)ValueIntOf(value));
			ok = text != NULL;
		} else if (!text && xrtValueType(value) == XVALUE_FLOAT) {
			text = owned = xrtFormat("%g", ValueFloatOf(value));
			ok = text != NULL;
		}
		if (text && *text) {
			char* sql = sqlite3_mprintf(" WHEN %Q THEN %Q", text, label);
			ok = sql && ContentCore_Text(&branches, sql);
			sqlite3_free(sql);
		}
		xrtFree(owned);
	}
	char* result = ok && branches.Size ? xrtFormat("(CASE (%s)%s ELSE (%s) END)", raw, branches.Data, raw) : ok ? xrtStrDup(raw) : NULL;
	xrtStrBufFree(&branches);
	xrtFree(raw);
	return result;
}

static char* ContentCore_BuildModel(xvalue* spec, const char* plugin, const char* title, const char* menuTitle,
	xvalue* migrations, ContentNativePlan* plan)
{
	bool snapshots = plan->snapshots, categoryProvider = plan->categoryProvider;
	xstrbuf output = {0}, columns = {0}, admin = {0}, public = {0}, list = {0}, search = {0}, searchPublic = {0};
	xstrbuf insert = {0}, args = {0}, mapList = {0};
	xstrbuf update = {0}, mapAdmin = {0}, mapPublic = {0}, bind = {0};
	xstrbuf filters = {0}, filtersPublic = {0}, bindFilters = {0};
	xstrbuf sorts = {0}, sortsPublic = {0}, sortFields = {0};
	xstrbuf indexedSorts = {0}, validators = {0};
	xvalue* fields = ValueGet(spec, "fields"), *pages = ValueGet(spec, "pages"), *policies = ValueGet(spec, "policies");
	xvalue* visible = Content_ParseNameList(ValueText(pages, "detailFields"));
	xvalue* listFields = Content_ParseNameList(ValueText(pages, "publicListFields"));
	char* mappedTitle = Content_R2ResolveRoleField(spec, "title", "title");
	char* mappedStatus = Content_R2ResolveRoleField(spec, "status", "status");
	const ContentNativeDetailKey* detailKey = &plan->detailKey;
	char* mappedKey = detailKey->field ? Content_R2ResolveRoleField(spec, detailKey->role, detailKey->field) : NULL;
	char mappedKeyColumn[104] = {0};
	const char* titleField = Content_TextOr(mappedTitle, "title");
	const char* statusField = Content_TextOr(mappedStatus, "status");
	char* escapedTitle = Content_EscapeCString(title), *escapedMenu = Content_EscapeCString(menuTitle);
	bool ascending, requireTitle = false;
	bool hasStatus = false;
	const char* sortOption = ValueText(pages, "defaultSort");
	int sort = ContentCore_DefaultSort(sortOption, &ascending), publicSort = sort;
	int64 pageSize = ValueInt(pages, "pageSize");
	const char* flow = ValueText(policies, "statusFlow");
	int publish = (flow && !strcmp(flow, "draft-review-published")) || ValueBool(policies, "statusFlow") ? 2 : 1;
	int fieldCount = 0, publicCount = 0, listCount = 0;
	int sortCount = 5, filterCount = 0;
	bool ok = escapedTitle && escapedMenu && visible && listFields && strcmp(titleField, statusField) != 0 &&
		(!detailKey->field || (mappedKey && strcmp(mappedKey, titleField) && strcmp(mappedKey, statusField)));
	for (size_t i = 0; ok && i < ValueCount(fields); i++) {
		xvalue* field = xrtValueArrayGet(fields, i);
		const char* name = ValueText(field, "name");
		const char* affinity;
		const char* kind = ContentCore_FieldKind(field, &affinity);
		bool array = ContentCore_ArrayField(field);
		bool publicField = ContentCore_FieldPublic(field);
		bool keyField = mappedKey && !strcmp(mappedKey, name);
		if (keyField && (!publicField || strcmp(kind, "Text"))) { ok = false; break; }
		bool visibleField = publicField && ContentCore_Selected(visible, name);
		bool listField = publicField && ContentCore_Selected(listFields, name);
		if (!ContentCore_EmitValidation(&validators, field, name)) { ok = false; break; }
		if (!strcmp(name, titleField) || !strcmp(name, statusField)) {
			if (!publicField) { ok = false; break; }
			int index = !strcmp(name, titleField) ? 1 : 2;
			const char* reader = index == 1 ? "Text" : "Integer";
			if (index == 1) requireTitle = ValueBool(field, "required");
			else hasStatus = true;
			ok = xrtStrBufAppendFormat(&mapAdmin, "\t\tCore_Read%s(data, \"%s\", stmt, %d) &&\n", reader, name, index) &&
				(!visibleField || xrtStrBufAppendFormat(&mapPublic, "\t\tCore_Read%s(data, \"%s\", stmt, %d) &&\n", reader, name, index)) &&
				(!listField || xrtStrBufAppendFormat(&mapList, "\t\tCore_Read%s(data, \"%s\", stmt, %d) &&\n", reader, name, index));
			continue;
		}
		const char* key = Content_FieldStorageKey(field);
		char col[104];
		snprintf(col, sizeof(col), "f_%s", key);
		if (keyField) strcpy(mappedKeyColumn, col);
		bool searchable = !ValueHas(field, "searchable") || ValueBool(field, "searchable");
		ok = ContentCore_EmitMigration(&columns, migrations, name, key, col, affinity, keyField ? detailKey->legacyColumn : NULL,
			!strcmp(kind, "Json"), array) &&
			xrtStrBufAppendFormat(&admin, ",content_item.\"%s\"", col) &&
			(!searchable || xrtStrBufAppendFormat(&search, " OR instr(lower(ifnull(CAST(content_item.\"%s\" AS TEXT),'')),lower(?3))>0", col)) &&
			xrtStrBufAppendFormat(&insert, ",\"%s\"", col) && ContentCore_Text(&args, ",?") &&
			xrtStrBufAppendFormat(&update, ",\"%s\"=?", col) &&
			xrtStrBufAppendFormat(&mapAdmin, "\t\tCore_Read%s(data, \"%s\", stmt, %d) &&\n", kind, name, 8 + fieldCount);
		if (ok && visibleField) {
			ok = xrtStrBufAppendFormat(&public, ",content_item.\"%s\"", col) &&
				xrtStrBufAppendFormat(&mapPublic, "\t\tCore_Read%s(data, \"%s\", stmt, %d) &&\n", kind, name, 8 + publicCount);
			publicCount++;
		}
		if (ok && listField) {
			ok = xrtStrBufAppendFormat(&list, ",content_item.\"%s\"", col) &&
				xrtStrBufAppendFormat(&mapList, "\t\tCore_Read%s(data, \"%s\", stmt, %d) &&\n", kind, name, 8 + listCount);
			listCount++;
		}
		if (ok && listField && searchable)
			ok = xrtStrBufAppendFormat(&searchPublic, " OR instr(lower(ifnull(CAST(content_item.\"%s\" AS TEXT),'')),lower(?3))>0", col);
		if (ok && ValueBool(field, "sortable")) {
			ok = xrtStrBufAppendFormat(&sorts, ",CONTENT_LIST_SQL(query,\"\\\"%s\\\"\")", col) &&
				xrtStrBufAppendFormat(&sortFields, "\t{\"%s\",%d},\n", name, listField);
			if (ok && listField) ok = xrtStrBufAppendFormat(&sortsPublic, ",CONTENT_LIST_SQL(query,\"\\\"%s\\\"\")", col);
			else if (ok) ok = ContentCore_Text(&sortsPublic, ",CONTENT_LIST_SQL(query,\"update_time\")");
			if (ok && ValueBool(field, "sortIndex"))
				ok = xrtStrBufAppendFormat(&indexedSorts, "CREATE INDEX IF NOT EXISTS \"idx_cms_sort_%s\" "
					"ON content_item(\"%s\",id) WHERE delete_time=0;", key, col);
			size_t length = strlen(name);
			if (sortOption && !strncmp(sortOption, name, length) &&
				(!strcmp(sortOption + length, "_asc") || !strcmp(sortOption + length, "_desc"))) {
				sort = sortCount;
				if (listField) publicSort = sortCount;
				ascending = !strcmp(sortOption + length, "_asc");
			}
			sortCount++;
		}
		if (ok && ValueBool(field, "filterable")) {
			int index = (categoryProvider ? 7 : 6) + filterCount++;
			const char* clause = " AND (?%d='' OR content_item.\"%s\" COLLATE NOCASE=?%d)";
			ok = xrtStrBufAppendFormat(&filters, clause, index, col, index) &&
				(!listField || xrtStrBufAppendFormat(&filtersPublic, clause, index, col, index)) &&
				xrtStrBufAppendFormat(&bindFilters, "\t\t(%sCore_BindFilter(stmt,%d,req,\"f_%s\",%d)) &&\n",
					listField ? "" : "publicOnly || ", index, name, !strcmp(kind, "Boolean"));
		}
		ok = ok && ContentCore_EmitBinding(&bind, field, name, kind, 5 + fieldCount);
		fieldCount++;
	}
	int64 createLevel = Content_ResolveRoleAuthLevel(ValueText(policies, "createRole"));
	int64 manageLevel = Content_ResolveRoleAuthLevel(ValueText(policies, "manageRole"));
	bool soft = !ValueHas(policies, "softDelete") || ValueBool(policies, "softDelete");
	bool audit = !ValueHas(policies, "auditTime") || ValueBool(policies, "auditTime");
	const char* rowColumns = "content_item.id,content_item.title,content_item.status,content_item.is_draft,"
		"content_item.create_time,content_item.update_time,content_item.category_id,content_item.publish_time";
	char* allColumns = xrtFormat("SELECT %s%s", rowColumns, Content_TextOr(admin.Data, ""));
	char* detailColumns = xrtFormat("SELECT %s%s", rowColumns, Content_TextOr(public.Data, ""));
	char* listColumns = xrtFormat("SELECT %s%s", rowColumns, Content_TextOr(list.Data, ""));
	char* filter = xrtFormat(" AND (?1<0 OR content_item.status=?1) AND (?2<0 OR content_item.is_draft=?2) "
		"AND (?3='' OR instr(lower(content_item.title),lower(?3))>0%s)%s", Content_TextOr(search.Data, ""), Content_TextOr(filters.Data, ""));
	char* publicFilter = xrtFormat(" AND (?1<0 OR content_item.status=?1) AND (?2<0 OR content_item.is_draft=?2) "
		"AND (?3='' OR instr(lower(content_item.title),lower(?3))>0%s)%s", Content_TextOr(searchPublic.Data, ""),
		Content_TextOr(filtersPublic.Data, ""));
	char* insertSql = xrtFormat("INSERT INTO content_item(title,status,is_draft,create_time,update_time,publish_time%s%s) "
		"VALUES(?1,?2,?3,?4,?4,CASE WHEN ?3=0 AND ?2>=%d THEN ?4 ELSE 0 END%s%s)",
		Content_TextOr(insert.Data, ""), categoryProvider ? ",category_id" : "", publish, Content_TextOr(args.Data, ""),
		categoryProvider ? ",?" : "");
	char* updateSql = xrtFormat("UPDATE content_item SET title=?1,status=?2,is_draft=?3,update_time=?4,"
		"publish_time=CASE WHEN publish_time=0 AND ?3=0 AND ?2>=%d THEN ?4 ELSE publish_time END%s%s WHERE id=? AND delete_time=0",
		publish, Content_TextOr(update.Data, ""), categoryProvider ? ",category_id=?" : "");
	ok = ok && allColumns && detailColumns && listColumns && filter && publicFilter && insertSql && updateSql && xrtStrBufAppendFormat(&output,
		"#define CONTENT_XID \"%s\"\n#define CONTENT_TITLE \"%s\"\n#define CONTENT_MENU_TITLE \"%s\"\n"
		"#define CONTENT_TITLE_FIELD \"%s\"\n#define CONTENT_STATUS_FIELD \"%s\"\n"
		"#define CONTENT_CREATE_LEVEL %lld\n#define CONTENT_MANAGE_LEVEL %lld\n#define CONTENT_AUDIT_TIME %d\n"
		"#define CONTENT_SOFT_DELETE %d\n#define CONTENT_REQUIRE_TITLE %d\n#define CONTENT_PUBLISH_STATUS %d\n"
		"#define CONTENT_HAS_STATUS %d\n#define CONTENT_PAGE_SIZE %d\n#define CONTENT_CUSTOM_PAGE_SIZE %d\n"
		"#define CONTENT_SORT %d\n#define CONTENT_PUBLIC_SORT %d\n#define CONTENT_ASC %d\n#define CONTENT_FIELD_COUNT %d\n"
		"#define CONTENT_SORT_COUNT %d\n#define CONTENT_HAS_FILTERS %d\n#define CONTENT_HAS_CATEGORY %d\n"
		"#define CONTENT_ADMIN_SORTS(query) %s\n#define CONTENT_PUBLIC_SORTS(query) %s\n"
		"static const struct {const char* name; bool publicField;} CONTENT_FIELD_SORTS[] = {\n%s\t{NULL,false}\n};\n",
		plugin, escapedTitle, escapedMenu, titleField, statusField, (long long)createLevel, (long long)manageLevel,
		audit, soft, requireTitle, publish, hasStatus, (pageSize > 0 && pageSize <= 200) ? (int)pageSize : 20,
		pageSize > 0 && pageSize <= 200, sort, publicSort, ascending, fieldCount, sortCount, filterCount != 0, categoryProvider,
		Content_TextOr(sorts.Data, ""), Content_TextOr(sortsPublic.Data, ""), Content_TextOr(sortFields.Data, ""));
	if (ok) ok = xrtStrBufAppendFormat(&output,
		"#define CONTENT_ADMIN_PAGES %d\n#define CONTENT_INDEX_PAGE %d\n#define CONTENT_DETAIL_PAGE_ENABLED %d\n",
		!ValueHas(pages, "admin") || ValueBool(pages, "admin"),
		!ValueHas(pages, "public") || ValueBool(pages, "public"),
		!ValueHas(pages, "detail") || ValueBool(pages, "detail"));
	int64 poolSize = ValueInt(pages, "readerPoolSize");
	if (ok) ok = xrtStrBufAppendFormat(&output, "#define CONTENT_READER_POOL_SIZE %d\n",
		poolSize >= 1 && poolSize <= 16 ? (int)poolSize : 4);
	if (ok && filterCount) ok = xrtStrBufAppendFormat(&output,
		"static bool Content_BindFilters(sqlite3_stmt* stmt, XS_RequestObject req, bool publicOnly)\n{\n"
		"\t(void)publicOnly;\n\treturn\n%s\t\ttrue;\n}\n", bindFilters.Data);
	if (ok) ok = xrtStrBufAppendFormat(&output, "static CoreFieldValidation CONTENT_VALIDATORS[] = {\n%s\t{0}\n};\n",
		Content_TextOr(validators.Data, ""));
	if (ok && mappedKey) ok = xrtStrBufAppendFormat(&output,
		"#define CONTENT_DETAIL_KEY_COLUMN \"\\\"%s\\\"\"\n#define CONTENT_DETAIL_KEY_INDEX \"\\\"idx_cms_key_%s\\\"\"\n"
		"#define CONTENT_DETAIL_KEY_FIELD \"%s\"\n#define CONTENT_DETAIL_KEY_PARAMETER \"%s\"\n",
		mappedKeyColumn, mappedKeyColumn, mappedKey, detailKey->parameter);
	if (ok && plan->sharedRouteRules) ok = ContentCore_Text(&output, "#define CONTENT_PACK_ROUTE_RULES 1\n");
	int readerIndex = (categoryProvider ? 7 : 6) + filterCount;
	int cursorIndex = readerIndex + (int)plan->listFilters.Count + 1;
	if (ok) ok = xrtStrBufAppendFormat(&output, "#define CONTENT_PARALLEL_LIST %d\n#define CONTENT_PARALLEL_DETAIL %d\n#define CONTENT_ISOLATED_WRITES %d\n",
		!plan->publicReadProvider && !plan->requiresHostReader,
		!plan->publicReadProvider && !plan->requiresHostReader && !plan->slots[CONTENT_NATIVE_DETAIL_FIELDS].Size && !mappedKey,
		plan->packs.Count == 0);
	if (ok) ok = xrtStrBufAppendFormat(&output, "#define CONTENT_CURSOR_FIRST_PARAMETER %d\n"
		"#define CONTENT_CURSOR_SECOND_PARAMETER %d\n#define CONTENT_INDEXED_SORTS_SQL ", cursorIndex, cursorIndex + 1) &&
		ContentCore_Literal(&output, Content_TextOr(indexedSorts.Data, "")) && ContentCore_Text(&output, "\n");
	if (ok) ok = xrtStrBufAppendFormat(&output, "#define CONTENT_LIST_READER_INDEX %d\n#define CONTENT_PACK_LIST_FILTER_SQL \"\"", readerIndex);
	for (size_t i = 0; ok && i < plan->listFilters.Count; i++) {
		const ContentNativeListFilter* filter = xrtArrayGet(&plan->listFilters, i);
		ok = xrtStrBufAppendFormat(&output, " %s(\"?%d\")", filter->predicate, readerIndex + 1 + (int)i);
	}
	if (ok) ok = ContentCore_Text(&output, "\n");
	if (ok && plan->listFilters.Count) {
		ok = ContentCore_Text(&output, "#define CONTENT_PACK_LIST_FILTERS 1\nstatic bool Content_BindPackListFilters(sqlite3_stmt* stmt, XS_RequestObject req)\n{\n\treturn\n");
		for (size_t i = 0; ok && i < plan->listFilters.Count; i++) {
			const ContentNativeListFilter* filter = xrtArrayGet(&plan->listFilters, i);
			ok = xrtStrBufAppendFormat(&output, "\t\tsqlite3_bind_int64(stmt,%d,Core_QueryInteger(req,\"%s\",0))==SQLITE_OK &&\n",
				readerIndex + 1 + (int)i, filter->parameter);
		}
		if (ok) ok = ContentCore_Text(&output, "\t\ttrue;\n}\n");
		if (ok) ok = ContentCore_Text(&output, "static bool Content_SetPackListValues(xvalue* page, XS_RequestObject req)\n{\n\treturn\n");
		for (size_t i = 0; ok && i < plan->listFilters.Count; i++) {
			const ContentNativeListFilter* filter = xrtArrayGet(&plan->listFilters, i);
			ok = xrtStrBufAppendFormat(&output, "\t\tValueSetInt(page,\"%s\",Core_QueryInteger(req,\"%s\",0)) &&\n", filter->parameter, filter->parameter);
		}
		if (ok) ok = ContentCore_Text(&output, "\t\ttrue;\n}\n");
	}
	if (ok && snapshots) {
		ok = ContentCore_Text(&output, "#define CONTENT_PACK_WRITE_SNAPSHOTS 1\nstatic const ContentFieldInfo CONTENT_WRITE_FIELDS[] = {\n");
		for (size_t i = 0; ok && i < ValueCount(fields); i++) {
			xvalue* field = xrtValueArrayGet(fields, i);
			const char* name = ValueText(field, "name");
			const char* type = Content_TextOr(ValueText(ValueGet(field, "component"), "type"), Content_TextOr(ValueText(field, "type"), "text"));
			char* fieldTitle = Content_EscapeCString(Content_TextOr(ValueText(field, "title"), name));
			char* fieldType = Content_EscapeCString(type);
			ok = fieldTitle && fieldType && xrtStrBufAppendFormat(&output, "\t{\"%s\",\"%s\",\"%s\"},\n", name, fieldTitle, fieldType);
			xrtFree(fieldTitle);
			xrtFree(fieldType);
		}
		ok = ok && ContentCore_Text(&output, "};\n");
	}
	if (ok) {
		ok = ContentCore_Text(&output, "static const char* const CONTENT_FIELD_NAMES[] = {\n");
		for (size_t i = 0; ok && i < ValueCount(fields); i++)
			ok = xrtStrBufAppendFormat(&output, "\t\"%s\",\n", ValueText(xrtValueArrayGet(fields, i), "name"));
		if (ok) ok = ContentCore_Text(&output, "\tNULL\n};\n");
	}
	if (ok) {
		ok = ContentCore_Text(&output, "static const ContentModelColumn CONTENT_MODEL_COLUMNS[] = {\n");
		for (size_t i = 0; ok && i < ValueCount(fields); i++) {
			xvalue* field = xrtValueArrayGet(fields, i);
			const char* name = ValueText(field, "name"), *affinity;
			const char* kind = ContentCore_FieldKind(field, &affinity);
			const char* prefix = "", *column = NULL;
			if (!strcmp(name, titleField)) column = "title";
			else if (!strcmp(name, statusField)) column = "status";
			else { prefix = "f_"; column = Content_FieldStorageKey(field); }
			char* role = Content_EscapeCString(Content_TextOr(ValueText(ValueGet(field, "semantic"), "role"), ""));
			bool searchable = !ValueHas(field, "searchable") || ValueBool(field, "searchable");
			char* expression = searchable ? ContentCore_FieldSearchExpression(field, prefix, column, kind) : xrtStrDup("");
			char* escaped = expression ? Content_EscapeCString(expression) : NULL;
			const char* storage = !strcmp(kind, "Text") ? "CONTENT_VALUE_TEXT" :
				!strcmp(kind, "Boolean") ? "CONTENT_VALUE_BOOLEAN" :
				!strcmp(kind, "Real") ? "CONTENT_VALUE_REAL" : !strcmp(kind, "Json") ? "CONTENT_VALUE_JSON" : "CONTENT_VALUE_INTEGER";
			if (column && !*prefix) storage = !strcmp(column, "title") ? "CONTENT_VALUE_TEXT" : "CONTENT_VALUE_INTEGER";
			ok = role && escaped && xrtStrBufAppendFormat(&output, "\t{\"%s\",\"%s%s\",\"%s\",%d,%d,%d,\"%s\",%s},\n",
				name, prefix, column, role, ContentCore_FieldPublic(field), searchable, !strcmp(kind, "Text"), escaped, storage);
			xrtFree(escaped);
			xrtFree(expression);
			xrtFree(role);
		}
		if (ok) ok = ContentCore_Text(&output, "\t{0}\n};\n");
	}
	/* Keep SQL literals adjacent so the compiler assembles each statement. */
	if (ok) ok = xrtStrBufAppendFormat(&output,
		"#define CONTENT_READ_JOINS \"\"%s\n"
		"#define CONTENT_ADMIN_COLUMN_COUNT %zu\n#define CONTENT_DETAIL_COLUMN_COUNT %zu\n#define CONTENT_LIST_COLUMN_COUNT %zu\n",
		Content_TextOr(plan->readJoins.Data, ""), 8 + (size_t)fieldCount + plan->readColumnCount,
		8 + (size_t)publicCount + plan->readColumnCount, 8 + (size_t)listCount + plan->readColumnCount);
	const char* names[] = {"CONTENT_SELECT", "CONTENT_DETAIL_SELECT", "CONTENT_LIST_SELECT", "CONTENT_FILTER", "CONTENT_PUBLIC_FILTER", "CONTENT_INSERT_SQL", "CONTENT_UPDATE_SQL"};
	const char* values[] = {allColumns, detailColumns, listColumns, filter, publicFilter, insertSql, updateSql};
	for (size_t i = 0; ok && i < sizeof(names) / sizeof(names[0]); i++) {
		char* escaped = Content_EscapeCString(values[i]);
		if (!escaped) ok = false;
		else if (i == 2) ok = xrtStrBufAppendFormat(&output,
			"#define CONTENT_LIST_PROJECTION \"%s\"%s\n#define %s CONTENT_LIST_PROJECTION \" FROM content_item\" CONTENT_READ_JOINS\n",
			escaped, Content_TextOr(plan->readColumns.Data, ""), names[i]);
		else if (i == 0) ok = xrtStrBufAppendFormat(&output,
			"#define CONTENT_ADMIN_PROJECTION \"%s\"%s\n#define %s CONTENT_ADMIN_PROJECTION \" FROM content_item\" CONTENT_READ_JOINS\n",
			escaped, Content_TextOr(plan->readColumns.Data, ""), names[i]);
		else if (i == 1) ok = xrtStrBufAppendFormat(&output, "#define %s \"%s\"%s \" FROM content_item\" CONTENT_READ_JOINS\n",
			names[i], escaped, Content_TextOr(plan->readColumns.Data, ""));
		else ok = xrtStrBufAppendFormat(&output, "#define %s \"%s\"\n", names[i], escaped);
		xrtFree(escaped);
	}
	if (ok && (snapshots || (plan->stateWrites && plan->writes[3].Size))) {
		char* modelSelect = Content_EscapeCString(allColumns);
		ok = modelSelect && xrtStrBufAppendFormat(&output, "#define CONTENT_MODEL_SELECT \"%s\" \" FROM content_item\"\n", modelSelect);
		xrtFree(modelSelect);
	}
	if (ok && plan->readFields.Size) ok = xrtStrBufAppendFormat(&output,
		"#define CONTENT_PACK_READ_FIELDS 1\n"
		"static bool Content_ReadPackFields(xvalue* item, sqlite3_stmt* stmt, enum ContentProjection projection)\n{\n"
		"\tint offset = projection == CONTENT_PROJECT_DETAIL ? %d : projection == CONTENT_PROJECT_LIST ? %d : %d;\n"
		"\treturn\n%s\t\ttrue;\n}\n", 8 + publicCount, 8 + listCount, 8 + fieldCount, plan->readFields.Data);
	ok = ok && xrtStrBufAppendFormat(&output,
		"#define CONTENT_PUBLIC_WHERE \" WHERE content_item.delete_time=0 AND content_item.is_draft=0 AND content_item.status>=%d\"\n"
		"static const ContentColumnMigration CONTENT_COLUMNS[] = {\n%s\t{0}\n};\n"
		"static bool Content_BindFields(sqlite3_stmt* stmt, const xvalue* data, bool draft)\n{\n"
		"\t(void)stmt; (void)data; (void)draft;\n%s\treturn true;\n}\n"
		"static bool Content_ReadFields(xvalue* data, sqlite3_stmt* stmt, enum ContentProjection projection)\n{\n"
		"\t(void)data; (void)stmt;\n\tif (projection == CONTENT_PROJECT_DETAIL) return\n%s\t\ttrue;\n"
		"\tif (projection == CONTENT_PROJECT_LIST) return\n%s\t\ttrue;\n\treturn\n%s\t\ttrue;\n}\n",
		publish, Content_TextOr(columns.Data, ""), Content_TextOr(bind.Data, ""),
		Content_TextOr(mapPublic.Data, ""), Content_TextOr(mapList.Data, ""), Content_TextOr(mapAdmin.Data, ""));
	xvalue* siteModels = ValueGet(pages, "siteModels");
	int64 siteLimit = ValueInt(pages, "siteLimit");
	if (ok) ok = xrtStrBufAppendFormat(&output,
		"#define CONTENT_SITE_COUNT %d\n#define CONTENT_SITE_LIMIT %d\nstatic const char* const CONTENT_SITE_MODELS[] = {\n",
		(int)ValueCount(siteModels), (int)(siteLimit > 0 ? siteLimit : 5));
	for (size_t i = 0; ok && i < ValueCount(siteModels); i++) {
		const char* id = ValueArrayText(siteModels, i);
		xvalue* model = Content_GetModelByXid(id);
		const char* target = Content_TextOr(ValueText(model, "generatedPluginXid"), id);
		ok = model && Content_IsValidXid(target) && xrtStrBufAppendFormat(&output, "\"%s\",\n", target);
		xrtValueRelease(model);
	}
	ok = ok && ContentCore_Text(&output, "NULL};\n");
	char* result = ok ? xrtStrBufTake(&output) : NULL;
	xrtStrBufFree(&output); xrtStrBufFree(&columns); xrtStrBufFree(&admin); xrtStrBufFree(&public);
	xrtStrBufFree(&search); xrtStrBufFree(&searchPublic); xrtStrBufFree(&list); xrtStrBufFree(&mapList); xrtStrBufFree(&insert); xrtStrBufFree(&args); xrtStrBufFree(&update);
	xrtStrBufFree(&mapAdmin); xrtStrBufFree(&mapPublic); xrtStrBufFree(&bind);
	xrtStrBufFree(&filters); xrtStrBufFree(&filtersPublic); xrtStrBufFree(&bindFilters);
	xrtStrBufFree(&sorts); xrtStrBufFree(&sortsPublic); xrtStrBufFree(&sortFields);
	xrtStrBufFree(&indexedSorts); xrtStrBufFree(&validators);
	xrtFree(mappedTitle); xrtFree(mappedStatus); xrtFree(mappedKey); xrtFree(escapedTitle); xrtFree(escapedMenu);
	xrtFree(allColumns); xrtFree(detailColumns); xrtFree(listColumns); xrtFree(filter); xrtFree(publicFilter); xrtFree(insertSql); xrtFree(updateSql);
	xrtValueRelease(visible); xrtValueRelease(listFields);
	return result;
}

static void ContentCore_ClearFiles(ContentCoreFile* files, size_t count)
{
	for (size_t i = 0; i < count; i++) xrtFree(files[i].data);
}

static char* ContentCore_LoadEntry(const char* source, const ContentNativePlan* plan)
{
	char* text = Content_LoadGeneratorTemplate(source);
	for (size_t i = 0; text && i < CONTENT_NATIVE_SLOT_COUNT; i++)
		if (strstr(text, CONTENT_NATIVE_MARKERS[i]))
			text = Content_TemplateSet(text, CONTENT_NATIVE_MARKERS[i], Content_TextOr(plan->slots[i].Data, ""));
	return text;
}

static const char* ContentCore_PresetTemplate(const xvalue* spec, bool detail)
{
	const char* preset = ValueText(ValueGet(spec, "pages"), "sitePreset");
	if (preset && !strcmp(preset, "blog-v1")) return detail ? "../presets/blog-detail.html" : "../presets/blog-index.html";
	if (preset && !strcmp(preset, "downloads-v1")) return detail ? "../presets/downloads-detail.html" : "../presets/downloads-index.html";
	return detail ? "core_detail.html.tpl" : "core_index.html.tpl";
}

static char* ContentCore_Page(const char* plugin, const char* relative, const char* fallback)
{
	ContentPackagePaths package = Content_PackagePaths(plugin);
	char* path = package.root ? xrtPathJoin(package.root, relative) : NULL;
	char* page = NULL;
	if (path && xrtPathExists(path)) {
		size_t size = 0;
		bytes source = xrtFileReadAll(path, &size);
		if (source && !memchr(source, 0, size)) page = xrtStrDupN((const char*)source, size);
		xrtFree(source);
	} else if (path) page = Content_LoadGeneratorTemplate(fallback);
	xrtFree(path);
	Content_FreePackagePaths(&package);
	return page;
}

/* Only trusted bundled files can supply CSS and script. Model titles are
 * text in both HTML and the template language. */
static bool ContentCore_SiteLabel(xstrbuf* out, const char* text)
{
	for (; *text; text++) {
		const char* encoded = *text == '&' ? "&amp;" : *text == '<' ? "&lt;" : *text == '>' ? "&gt;" :
			*text == '{' ? "&#123;" : *text == '}' ? "&#125;" : NULL;
		if (!(encoded ? ContentCore_Text(out, encoded) : xrtStrBufAppend(out, xrtStrViewN(text, 1)))) return false;
	}
	return true;
}

static bool ContentCore_SiteLink(xstrbuf* nav, const char* modelId)
{
	xvalue* row = Content_GetModelByXid(modelId);
	const char* plugin = Content_TextOr(ValueText(row, "generatedPluginXid"), modelId);
	const char* text = ValueText(row, "specJson");
	xvalue* spec = text ? xrtJsonParse(xrtStrView(text)) : NULL;
	xvalue* pages = ValueGet(spec, "pages");
	bool detail = !ValueHas(pages, "detail") || ValueBool(pages, "detail");
	bool ok = spec && Content_IsValidXid(plugin) && strcmp(plugin, ".") && strcmp(plugin, "..") &&
		xrtStrBufAppendFormat(nav, "<a href=\"/plugin/%s\" data-site-model=\"%s\" data-detail=\"%d\">", plugin, plugin, detail ? 1 : 0) &&
		ContentCore_SiteLabel(nav, Content_TextOr(ValueText(row, "title"), modelId)) && ContentCore_Text(nav, "</a>");
	xrtValueRelease(spec);
	xrtValueRelease(row);
	return ok;
}

static char* ContentCore_StylePage(char* page, xvalue* spec, const char* plugin, bool detail)
{
	xvalue* pages = ValueGet(spec, "pages");
	xvalue* models = ValueGet(pages, "siteModels");
	const char* theme = Content_TextOr(ValueText(pages, "theme"), "default");
	bool styled = strcmp(theme, "default") != 0;
	if (!page || (!styled && !ValueCount(models))) return page;
	char* css = Content_LoadGeneratorTemplate("../themes/site.css");
	char* palette = styled ? Content_LoadGeneratorTemplate(!strcmp(theme, "ink") ? "../themes/ink.css" : "../themes/grove.css") : NULL;
	bool viewport = strstr(page, "name=\"viewport\"") != NULL;
	char* head = (css && (!styled || palette)) ? xrtFormat("%s<style data-content-theme=\"%s\">%s\n%s</style></head>",
		viewport ? "" : "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">", theme, css, palette ? palette : "") : NULL;
	xrtFree(css);
	xrtFree(palette);
	if (!head || !strstr(page, "</head>")) { xrtFree(head); xrtFree(page); return NULL; }
	page = Content_TemplateSet(page, "</head>", head);
	xrtFree(head);
	if (!page || !ValueCount(models)) return page;
	const char* body = strstr(page, "<body");
	const char* start = body ? strchr(body, '>') : NULL;
	const char* end = start ? strstr(start, "</body>") : NULL;
	xstrbuf out = {0};
	if (start) start++;
	bool ok = end && xrtStrBufAppend(&out, xrtStrViewN(page, (size_t)(start - page))) &&
		ContentCore_Text(&out, "<nav data-content-site aria-label=\"站点栏目\">");
	if (ok && (!ValueHas(pages, "public") || ValueBool(pages, "public")))
		ok = xrtStrBufAppendFormat(&out, "<a href=\"/plugin/%s\">%s</a>", plugin, detail ? "返回列表" : "本栏首页");
	for (size_t i = 0; ok && i < ValueCount(models); i++) ok = ContentCore_SiteLink(&out, ValueArrayText(models, i));
	ok = ok && ContentCore_Text(&out, "</nav>") && xrtStrBufAppend(&out, xrtStrViewN(start, (size_t)(end - start)));
	if (ok && !detail) {
		const char* layout = Content_TextOr(ValueText(pages, "siteLayout"), "grid");
		int64 limit = ValueInt(pages, "siteLimit");
		ok = xrtStrBufAppendFormat(&out, "<aside class=\"content-feeds\" data-layout=\"%s\" data-limit=\"%d\" aria-label=\"其他栏目最新内容\">",
			layout, (int)(limit > 0 ? limit : 5));
		for (size_t i = 0; ok && i < ValueCount(models); i++) {
			ok = ContentCore_Text(&out, "<section><h2>") && ContentCore_SiteLink(&out, ValueArrayText(models, i)) &&
				xrtStrBufAppendFormat(&out, "</h2>{{#if:siteMissing%u}}<p data-fallback>栏目暂不可用</p>{{#end}}"
					"{{#if:siteEmpty%u}}<p>暂无可见内容</p>{{#end}}<ul>{{#foreach:siteItems%u}}<li>"
					"{{#if:linked}}<a href=\"{{$href}}\">{{$title}}</a>{{#end}}"
					"{{#if:plain}}{{$title}}{{#end}}</li>{{#end}}</ul></section>", (unsigned)i, (unsigned)i, (unsigned)i);
		}
		char* feed = Content_LoadGeneratorTemplate("../themes/feed.html");
		ok = ok && feed && ContentCore_Text(&out, "</aside>") && ContentCore_Text(&out, feed);
		xrtFree(feed);
	}
	ok = ok && ContentCore_Text(&out, end);
	xrtFree(page);
	char* html = ok ? xrtStrBufTake(&out) : NULL;
	xrtStrBufFree(&out);
	return html;
}

static const char* ContentCore_TemplateTag(const char* from, const char** open, xstrview* name)
{
	while ((*open = strstr(from, "{{")) != NULL) {
		from = *open + 2;
		if (!strncmp(from, "{{", 2)) { from += 2; continue; }
		const char* end = strstr(from, "}}");
		if (!end) return NULL;
		const char* tagEnd = end;
		while (from < tagEnd && (unsigned char)*from <= ' ') from++;
		while (tagEnd > from && (unsigned char)tagEnd[-1] <= ' ') tagEnd--;
		*name = xrtStrViewN(from, (size_t)(tagEnd - from));
		return end + 2;
	}
	return NULL;
}

static bool ContentCore_TagIs(xstrview tag, const char* name)
{
	return tag.Size == strlen(name) && !memcmp(tag.Data, name, tag.Size);
}

/* Resolve the static xform blocks while assembling the site. The remaining
 * xrt control blocks and field expressions are compiled in the plugin image. */
static bool ContentCore_PreparePage(char** page)
{
	if (!*page) return false;
	xstrbuf result = {0};
	const char* copy = *page;
	const char* scan = copy;
	const char* start = NULL;
	xstrview tag;
	bool ok = true;
	while (ok && (scan = ContentCore_TemplateTag(scan, &start, &tag)) != NULL) {
		bool form = ContentCore_TagIs(tag, "#form");
		if (!form && !ContentCore_TagIs(tag, "#raw")) continue;
		const char* body = scan;
		const char* end = NULL;
		do { scan = ContentCore_TemplateTag(scan, &end, &tag); }
		while (scan && !ContentCore_TagIs(tag, "#end"));
		if (!scan) { ok = false; break; }
		if (!form) continue;
		xvalue* spec = xrtJsonParse(xrtStrViewN(body, (size_t)(end - body)));
		char* error = NULL;
		char* html = spec ? Form_RenderTemplateBlockHTML(spec, &error) : NULL;
		ok = html && xrtStrBufAppend(&result, xrtStrViewN(copy, (size_t)(start - copy))) &&
			ContentCore_Text(&result, "{{#raw}}");
		if (ok) {
			/* Braces in an xform label or value are literal HTML. */
			char* literal = Content_StringReplaceAll(html, "{{", "&#123;{");
			ok = literal && ContentCore_Text(&result, literal) && ContentCore_Text(&result, "{{#end}}");
			xrtFree(literal);
		} else printf("[content] could not render page form: %s\n", error ? error : "invalid form JSON");
		xrtValueRelease(spec);
		xrtFree(html);
		xrtFree(error);
		copy = scan;
	}
	if (ok && copy != *page) {
		ok = ContentCore_Text(&result, copy);
		if (ok) {
			char* expanded = xrtStrBufTake(&result);
			if (expanded) { xrtFree(*page); *page = expanded; }
			else ok = false;
		}
	}
	xrtStrBufFree(&result);
	if (!ok) return false;
	xtemplate* compiled = Template_CompileSource(xrtStrView(*page));
	if (!compiled) return false;
	xrtTemplateRelease(compiled);
	return true;
}

static bool ContentCore_Assemble(ContentCoreFile* files, size_t count, xvalue* spec,
	const char* plugin, const char* title, const char* menuTitle, const char* managedSpec,
	const char* managed, const char* contracts, const char* admin, const char* drafts,
	const char* editor, const char* tasks, const char* publicPage, xvalue* migrations, ContentNativePlan* plan)
{
	char* schema = Content_BuildFormSchemaJson(spec);
	char* response = ContentCore_Response(managedSpec, schema, managed, contracts, plugin, title, false);
	bool privateMeta = plan->packs.Count || ContentCore_PrivateField(spec) != NULL;
	char* publicContracts = privateMeta ? ContentCore_PublicContracts(contracts) : NULL;
	char* publicResponse = privateMeta && publicContracts ?
		ContentCore_Response(managedSpec, NULL, NULL, publicContracts, plugin, title, true) : NULL;
	char* contractResponse = contracts ? xrtFormat("{\"result\":true,\"data\":%s}", contracts) : NULL;
	char* publicContractResponse = publicContracts ? xrtFormat("{\"result\":true,\"data\":%s}", publicContracts) : NULL;
	char* detailPage = ContentCore_Page(plugin, "custom/detail.html", ContentCore_PresetTemplate(spec, true));
	if (detailPage && strstr(detailPage, "{{CONTENT_INDEX_PATH}}")) {
		char* indexPath = xrtFormat("/plugin/%s", plugin);
		if (indexPath) detailPage = Content_TemplateSet(detailPage, "{{CONTENT_INDEX_PATH}}", indexPath);
		else { xrtFree(detailPage); detailPage = NULL; }
		xrtFree(indexPath);
	}
	detailPage = ContentNative_FillPage(plan, detailPage, true);
	detailPage = ContentCore_StylePage(detailPage, spec, plugin, true);
	xstrbuf assets = {0};
	bool ok = ContentCore_PreparePage(&detailPage) &&
		(!privateMeta || (publicResponse && publicContractResponse)) &&
		ContentCore_Asset(&assets, "CONTENT_METADATA", response) &&
		(publicResponse ? ContentCore_Asset(&assets, "CONTENT_PUBLIC_METADATA", publicResponse) :
			ContentCore_Text(&assets, "#define CONTENT_PUBLIC_METADATA CONTENT_METADATA\n")) &&
		ContentCore_Asset(&assets, "CONTENT_CONTRACTS", contractResponse) &&
		(publicContractResponse ? ContentCore_Asset(&assets, "CONTENT_PUBLIC_CONTRACTS", publicContractResponse) :
			ContentCore_Text(&assets, "#define CONTENT_PUBLIC_CONTRACTS CONTENT_CONTRACTS\n")) &&
		ContentCore_Asset(&assets, "CONTENT_ADMIN_PAGE", admin) &&
		ContentCore_Asset(&assets, "CONTENT_DRAFTS_PAGE", drafts) &&
		ContentCore_Asset(&assets, "CONTENT_EDITOR_PAGE", editor) &&
		(!plan->completedTasks || ContentCore_Asset(&assets, "CONTENT_TASKS_PAGE", tasks)) &&
		ContentCore_Asset(&assets, "CONTENT_PUBLIC_PAGE", publicPage) &&
		ContentCore_Asset(&assets, "CONTENT_DETAIL_PAGE", detailPage);
	for (size_t i = 0; ok && i < count; i++) {
		if (!plan->completedTasks && !strcmp(files[i].path, "generated/completed_tasks.h")) continue;
		if (!plan->backgroundTasks && (!strcmp(files[i].path, "generated/task_mutations.h") ||
			!strcmp(files[i].path, "generated/job_queue.h"))) continue;
		if (!plan->sharedRouteRules && (!strncmp(files[i].path, "generated/route_rules", sizeof("generated/route_rules") - 1) ||
			!strcmp(files[i].path, "static/content-packs/route-rules.js"))) continue;
		if (files[i].source) files[i].data = ContentCore_LoadEntry(files[i].source, plan);
		else if (!strcmp(files[i].path, "generated/model.inc"))
			files[i].data = ContentCore_BuildModel(spec, plugin, title, menuTitle, migrations, plan);
		else if (!strcmp(files[i].path, "generated/assets.inc")) files[i].data = xrtStrBufTake(&assets);
		ok = files[i].data != NULL;
		if (!ok) printf("[content] could not assemble %s for %s\n", files[i].path, plugin);
	}
	xrtStrBufFree(&assets);
	xrtFree(schema); xrtFree(response); xrtFree(publicResponse); xrtFree(contractResponse); xrtFree(detailPage);
	xrtFree(publicContracts); xrtFree(publicContractResponse);
	return ok;
}

static char* ContentCore_MigrationPlan(const char* plugin, int revision, xvalue* items)
{
	xvalue* plan = ValueObject(), *sql = ValueArray();
	bool ok = plan && sql && items && ValueSetText(plan, "pluginXid", plugin) &&
		ValueSetInt(plan, "revision", revision) && ValueSetText(plan, "strategy", "additive-startup") &&
		ValueSetRef(plan, "items", items) && ValueSetRef(plan, "sql", sql);
	for (size_t i = 0; ok && i < ValueCount(items); i++) {
		xvalue* item = xrtValueArrayGet(items, i);
		ok = ValueArrayRef(sql, ValueGet(item, "addSql")) && ValueArrayRef(sql, ValueGet(item, "backfillSql"));
	}
	char* result = ok ? Content_StringifyJson(plan, true) : NULL;
	xrtValueRelease(plan);
	xrtValueRelease(sql);
	return result;
}
