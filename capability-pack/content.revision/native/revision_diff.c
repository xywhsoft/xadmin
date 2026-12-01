#include "revision_internal.h"
#include <ctype.h>

typedef enum RevisionRelation { REVISION_NO_RELATION, REVISION_CONTENT_RELATION, REVISION_CATEGORY_RELATION } RevisionRelation;

typedef struct RevisionField {
	const char* name, *title, *type;
	const xvalue* options;
	RevisionRelation relation;
} RevisionField;

static const RevisionField BaseFields[] = {
	{"title", "Title", "text"}, {"status", "Status", "status"},
	{"categoryId", "Category", "category", NULL, REVISION_CATEGORY_RELATION}, {"isDraft", "Draft", "bool"}
};
static xvalue* FieldDefinitions;
static RevisionField* Fields;
static size_t FieldCount;

static bool Revision_OneOf(const char* text, const char* const* options)
{
	for (; text && *options; options++) if (!strcmp(text, *options)) return true;
	return false;
}

static bool Revision_EndsWith(const char* text, const char* suffix)
{
	size_t length = strlen(text), tail = strlen(suffix);
	return length >= tail && !strcmp(text + length - tail, suffix);
}

static RevisionRelation Revision_Relation(const RevisionField* field, const xvalue* def, const xvalue* props)
{
	static const char* const relationTypes[] = {
		"relation", "reference", "content", "contentId", "content_picker", "content-select", "content_select", NULL
	};
	if (!strcmp(field->type, "category") || !strcmp(field->name, "categoryId")) return REVISION_CATEGORY_RELATION;
	if (Revision_OneOf(field->type, relationTypes) || Revision_EndsWith(field->name, "ContentId") ||
		Revision_EndsWith(field->name, "contentId")) return REVISION_CONTENT_RELATION;
	const char* targets[] = {ValueText(def, "relationTarget"), ValueText(props, "relationTarget"),
		ValueText(props, "target"), ValueText(props, "entity")};
	for (size_t i = 0; i < sizeof(targets) / sizeof(*targets); i++)
		if (targets[i] && !strcmp(targets[i], "content")) return REVISION_CONTENT_RELATION;
	return REVISION_NO_RELATION;
}

static const xvalue* Revision_FieldOptions(const xvalue* def, const xvalue* component, const xvalue* props)
{
	const xvalue* owners[] = {def, component, props};
	for (size_t i = 0; i < sizeof(owners) / sizeof(*owners); i++) {
		const xvalue* options = ValueGet(owners[i], "list");
		if (xrtValueType(options) == XVALUE_ARRAY) return options;
		options = ValueGet(owners[i], "options");
		if (xrtValueType(options) == XVALUE_ARRAY) return options;
	}
	return NULL;
}

bool Revision_PrepareDiff(void)
{
	xvalue* meta = xrtJsonParse(xrtStrView(Content_ModelMetadata()));
	const xvalue* entity = ValueGet(ValueGet(ValueGet(meta, "data"), "spec"), "entity");
	FieldDefinitions = xrtValueRetain(ValueGet(entity, "fields"));
	xrtValueRelease(meta);
	if (xrtValueType(FieldDefinitions) != XVALUE_ARRAY) return false;
	size_t count = ValueCount(FieldDefinitions);
	Fields = count ? xrtMalloc(count * sizeof(*Fields)) : NULL;
	if (count && !Fields) return false;
	for (size_t i = 0; i < count; i++) {
		const xvalue* def = xrtValueArrayGet(FieldDefinitions, i);
		const xvalue* component = ValueGet(def, "component"), *props = ValueGet(component, "props");
		const char* name = ValueText(def, "name");
		if (!name || !strcmp(name, "title") || !strcmp(name, "status") || !strcmp(name, "categoryId") || !strcmp(name, "isDraft")) continue;
		const char* title = ValueText(def, "title");
		const char* type = ValueText(component, "type");
		if (!type || !*type) type = ValueText(def, "type");
		RevisionField field = {name, title && *title ? title : name, type && *type ? type : "text",
			Revision_FieldOptions(def, component, props), REVISION_NO_RELATION};
		field.relation = Revision_Relation(&field, def, props);
		Fields[FieldCount++] = field;
	}
	return true;
}

void Revision_FreeDiff(void)
{
	xrtValueRelease(FieldDefinitions);
	xrtFree(Fields);
	FieldDefinitions = NULL;
	Fields = NULL;
	FieldCount = 0;
}

typedef struct RevisionText {
	xstrview value;
	char numeric[64];
	char* owned;
} RevisionText;

static bool Revision_Describe(const xvalue* data, RevisionText* out)
{
	if (xrtValueGetString(data, &out->value)) return true;
	switch (xrtValueType(data)) {
	case XVALUE_INT:
		snprintf(out->numeric, sizeof(out->numeric), "%lld", (long long)ValueIntOf(data));
		out->value = xrtStrView(out->numeric);
		return true;
	case XVALUE_FLOAT:
		snprintf(out->numeric, sizeof(out->numeric), "%g", ValueFloatOf(data));
		out->value = xrtStrView(out->numeric);
		return true;
	case XVALUE_BOOL:
		out->value = xrtStrView(ValueBoolOf(data) ? "true" : "false");
		return true;
	case XVALUE_ARRAY: case XVALUE_OBJECT: {
		size_t size;
		out->owned = xrtJsonStringify(data, false, &size);
		if (!out->owned) return false;
		out->value = xrtStrViewN(out->owned, size);
		return true;
	}
	default:
		out->value = xrtStrView("");
		return true;
	}
}

static const char* Revision_Kind(const xvalue* value)
{
	switch (xrtValueType(value)) {
	case XVALUE_STRING: return "text";
	case XVALUE_BOOL: return "bool";
	case XVALUE_INT: case XVALUE_FLOAT: return "number";
	case XVALUE_ARRAY: return "array";
	case XVALUE_OBJECT: return "object";
	default: return "null";
	}
}

static size_t Revision_Lines(xstrview value)
{
	size_t lines = value.Size ? 1 : 0;
	for (size_t i = 0; i < value.Size; i++) if (value.Data[i] == '\n') lines++;
	return lines;
}

static bool Revision_LooksLikeMedia(const char* field, xstrview value)
{
	if (!value.Size) return false;
	char name[256];
	size_t size = strlen(field);
	if (size >= sizeof(name)) size = sizeof(name) - 1;
	for (size_t i = 0; i < size; i++) name[i] = (char)tolower((unsigned char)field[i]);
	name[size] = '\0';
	static const char* const terms[] = {"image", "cover", "media", "file", "url"};
	for (size_t i = 0; i < sizeof(terms) / sizeof(*terms); i++) if (strstr(name, terms[i])) return true;
	const char* const suffix[] = {".png", ".jpg", ".jpeg", ".gif", ".webp", ".svg"};
	for (size_t i = 0; i < sizeof(suffix) / sizeof(*suffix); i++) if (strstr(value.Data, suffix[i])) return true;
	return false;
}

static const char* Revision_DiffMode(const RevisionField* field, const char* beforeKind, const char* afterKind,
	xstrview before, xstrview after, size_t beforeLines, size_t afterLines)
{
	static const char* const enumTypes[] = {"select", "radio", "checkbox", "checklist", "combobox", NULL};
	static const char* const dateTypes[] = {"date", "time", "datetime", "daterange", "timerange", "datetimerange", NULL};
	static const char* const numericTypes[] = {"number", "integer", "int", "real", "float", NULL};
	static const char* const structuredKinds[] = {"array", "object", NULL};
	if (field->relation) return "relation";
	if (Revision_OneOf(field->type, enumTypes)) return "enum";
	if (Revision_OneOf(beforeKind, structuredKinds) || Revision_OneOf(afterKind, structuredKinds)) return "structured";
	if (Revision_OneOf(field->type, dateTypes)) return "datetime";
	if (!strcmp(field->type, "status")) return "status";
	if (!strcmp(beforeKind, "number") || !strcmp(afterKind, "number") || Revision_OneOf(field->type, numericTypes)) return "numeric";
	if (!strcmp(beforeKind, "bool") || !strcmp(afterKind, "bool") || !strcmp(field->type, "bool") || !strcmp(field->type, "boolean"))
		return "boolean";
	if (Revision_LooksLikeMedia(field->name, before) || Revision_LooksLikeMedia(field->name, after)) return "media";
	if (before.Size > 160 || after.Size > 160 || beforeLines > 1 || afterLines > 1) return "longText";
	return "text";
}

static char* Revision_RelationLabel(RevisionRelation relation, const xvalue* value)
{
	int64 id = 0;
	const char* hint = ValueTextOf(value);
	if (!xrtValueGetInt(value, &id) && hint) xrtIntParse(xrtStrView(hint), 10, XNUMBER_PARSE_SPACE, &id);
	sqlite3_stmt* stmt = Revision.sql[relation == REVISION_CATEGORY_RELATION ? REVISION_CATEGORY_LABEL : REVISION_CONTENT_LABEL];
	if (!stmt || id <= 0) return NULL;
	char* label = NULL;
	if (Pack_BindInt(stmt, 1, id) && sqlite3_step(stmt) == SQLITE_ROW) {
		const char* title = (const char*)sqlite3_column_text(stmt, 0);
		if (relation == REVISION_CONTENT_RELATION) label = xrtFormat("%s (#%lld)", title && *title ? title : "content", (long long)id);
		else {
			const char* path = (const char*)sqlite3_column_text(stmt, 1);
			label = path && *path ? xrtFormat("%s (%s)", title ? title : "", path) : xrtStrDup(title ? title : "");
		}
	}
	Pack_Reset(stmt);
	return label;
}

static char* Revision_OptionLabel(const xvalue* options, const xvalue* value)
{
	if (!ValueCount(options)) return NULL;
	RevisionText key = {0};
	if (!Revision_Describe(value, &key)) return NULL;
	char* label = NULL;
	for (size_t i = 0; i < ValueCount(options); i++) {
		const xvalue* option = xrtValueArrayGet(options, i);
		const xvalue* id = option;
		if (xrtValueType(option) == XVALUE_OBJECT) {
			id = ValueGet(option, "value");
			if (!id) id = ValueGet(option, "key");
		}
		if (!id) continue;
		RevisionText candidate = {0};
		bool match = Revision_Describe(id, &candidate) && key.value.Size == candidate.value.Size &&
			!memcmp(key.value.Data, candidate.value.Data, key.value.Size);
		xrtFree(candidate.owned);
		if (!match) continue;
		const xvalue* title = ValueGet(option, "label");
		if (!title) title = ValueGet(option, "title");
		if (!title) title = ValueGet(option, "text");
		RevisionText output = {0};
		if (Revision_Describe(title ? title : id, &output)) label = xrtStrDupN(output.value.Data, output.value.Size);
		xrtFree(output.owned);
		break;
	}
	xrtFree(key.owned);
	return label;
}

static char* Revision_Labels(const RevisionField* field, const xvalue* value, bool* related)
{
	if (!value || xrtValueType(value) == XVALUE_NULL || (!field->relation && !ValueCount(field->options))) return NULL;
	bool array = xrtValueType(value) == XVALUE_ARRAY;
	xstrbuf labels = {0};
	bool ok = true;
	for (size_t i = 0; ok && i < (array ? ValueCount(value) : 1); i++) {
		const xvalue* entry = array ? xrtValueArrayGet(value, i) : value;
		char* label = field->relation ? Revision_RelationLabel(field->relation, entry) : NULL;
		if (label) *related = true;
		if (!label) label = Revision_OptionLabel(field->options, entry);
		if (label) ok = (!labels.Size || xrtStrBufAppend(&labels, xrtStrView(", "))) &&
			xrtStrBufAppend(&labels, xrtStrView(label));
		xrtFree(label);
	}
	char* result = ok && labels.Size ? xrtStrBufTake(&labels) : NULL;
	xrtStrBufFree(&labels);
	return result;
}

static bool Revision_Number(const xvalue* value, double* number)
{
	int64 integer;
	if (xrtValueGetInt(value, &integer)) { *number = (double)integer; return true; }
	return xrtValueGetFloat(value, number);
}

static bool Revision_Typed(xvalue* row, const char* mode, const xvalue* before, const xvalue* after)
{
	double a, b;
	bool hasA = Revision_Number(before, &a), hasB = Revision_Number(after, &b);
	bool ok = (!hasA || ValueSetFloat(row, "beforeNumber", a)) && (!hasB || ValueSetFloat(row, "afterNumber", b)) &&
		(!hasA || !hasB || ValueSetFloat(row, "numberDelta", b - a));
	if (!strcmp(mode, "boolean")) {
		bool one, two;
		ok = ok && (!xrtValueGetBool(before, &one) || ValueSetBool(row, "beforeBool", one)) &&
			(!xrtValueGetBool(after, &two) || ValueSetBool(row, "afterBool", two));
	}
	if (!strcmp(mode, "datetime")) {
		int64 one, two;
		ok = ok && (!xrtValueGetInt(before, &one) || one <= 0 || Pack_SetTime(row, "beforeTimeText", one)) &&
			(!xrtValueGetInt(after, &two) || two <= 0 || Pack_SetTime(row, "afterTimeText", two));
	}
	return ok;
}

static bool Revision_AddDiff(xvalue* changes, const RevisionField* field, const xvalue* before, const xvalue* after)
{
	const char* beforeKind = Revision_Kind(before), *afterKind = Revision_Kind(after);
	bool missingBefore = !strcmp(beforeKind, "null"), missingAfter = !strcmp(afterKind, "null");
	if ((missingBefore && missingAfter) ||
		(xrtValueType(before) == xrtValueType(after) && xrtValueEqual(before, after))) return true;
	RevisionText a = {0}, b = {0};
	bool ok = Revision_Describe(before, &a) && Revision_Describe(after, &b);
	xvalue* row = ok ? ValueObject() : NULL;
	if (row) {
		size_t beforeLines = Revision_Lines(a.value), afterLines = Revision_Lines(b.value);
		const char* mode = Revision_DiffMode(field, beforeKind, afterKind, a.value, b.value, beforeLines, afterLines);
		bool related = false;
		char* oldLabel = Revision_Labels(field, before, &related), *newLabel = Revision_Labels(field, after, &related);
		ok = ValueSetText(row, "field", field->name) && ValueSetText(row, "title", field->title) &&
			ValueSetText(row, "fieldType", field->type) && ValueSetText(row, "diffMode", mode) &&
			ValueSetText(row, "beforeKind", beforeKind) && ValueSetText(row, "afterKind", afterKind) &&
			ValueSetText(row, "changeKind", missingBefore ? "added" : missingAfter ? "removed" : "modified") &&
			ValueSetBool(row, "typeChanged", strcmp(beforeKind, afterKind) != 0) && ValueSetBool(row, "changed", true) &&
			ValueSetInt(row, "beforeLength", a.value.Size) && ValueSetInt(row, "afterLength", b.value.Size) &&
			ValueSetInt(row, "beforeLineCount", beforeLines) && ValueSetInt(row, "afterLineCount", afterLines) &&
			(!related || ValueSetText(row, "relationKind", field->relation == REVISION_CATEGORY_RELATION ? "category" : "content")) &&
			((!oldLabel && !newLabel) || ValueSetBool(row, "optionLabelResolved", true)) &&
			(!oldLabel || ValueSetText(row, "beforeLabel", oldLabel)) && (!newLabel || ValueSetText(row, "afterLabel", newLabel)) &&
			Revision_Typed(row, mode, before, after) &&
			ValueSetOwn(row, "before", xrtValueString(a.value)) && ValueSetOwn(row, "after", xrtValueString(b.value)) &&
			(before ? ValueSetRef(row, "beforeValue", before) : ValueSetOwn(row, "beforeValue", xrtValueNull())) &&
			(after ? ValueSetRef(row, "afterValue", after) : ValueSetOwn(row, "afterValue", xrtValueNull())) && ValueArrayRef(changes, row);
		xrtFree(oldLabel);
		xrtFree(newLabel);
	} else ok = false;
	xrtValueRelease(row);
	xrtFree(a.owned);
	xrtFree(b.owned);
	return ok;
}

xvalue* Revision_Compare(const xvalue* before, const xvalue* after)
{
	xvalue* changes = ValueArray();
	bool ok = changes != NULL;
	for (size_t i = 0; ok && i < sizeof(BaseFields) / sizeof(*BaseFields); i++)
		ok = Revision_AddDiff(changes, &BaseFields[i], ValueGet(before, BaseFields[i].name), ValueGet(after, BaseFields[i].name));
	const xvalue* a = ValueGet(before, "data"), *b = ValueGet(after, "data");
	for (size_t i = 0; ok && i < FieldCount; i++)
		ok = Revision_AddDiff(changes, &Fields[i], ValueGet(a, Fields[i].name), ValueGet(b, Fields[i].name));
	if (ok) return changes;
	xrtValueRelease(changes);
	return NULL;
}
