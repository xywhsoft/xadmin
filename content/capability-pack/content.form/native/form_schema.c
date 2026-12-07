#include "form_internal.h"
#include <stdlib.h>

typedef enum FormFieldType {
	FORM_ANY, FORM_TEXT, FORM_NUMBER, FORM_INTEGER, FORM_BOOLEAN, FORM_ARRAY, FORM_OBJECT
} FormFieldType;

typedef struct FormField {
	const char* name;
	const char* format;
	FormFieldType type;
	bool required, hasRange, hasMin, hasMax, invalidPattern;
	int64 minLength, maxLength, minItems, maxItems;
	double min, max;
	xvalue* options;
	xregexmatcher* matcher;
} FormField;

struct FormSchema {
	xvalue* definition;
	xvalue* required;
	FormField* fields;
	size_t count;
	int maxBytes;
};

typedef struct FormSchemaSlot {
	int64 id, version;
	FormSchema* schema;
} FormSchemaSlot;

static FormSchemaSlot SchemaCache[16];
static unsigned NextSchema;

static bool Form_NumberText(const char* text, bool integer)
{
	if (!text || !*text) return false;
	if (*text == '+' || *text == '-') text++;
	bool dot = false, digit = false;
	for (; *text; text++) {
		if (*text >= '0' && *text <= '9') digit = true;
		else if (*text == '.' && !integer && !dot) dot = true;
		else return false;
	}
	return digit;
}

static bool Form_Number(const xvalue* value, double* number)
{
	switch (xrtValueType(value)) {
	case XVALUE_INT: *number = (double)ValueIntOf(value); return true;
	case XVALUE_FLOAT: *number = ValueFloatOf(value); return true;
	case XVALUE_STRING: {
		const char* text = ValueTextOf(value);
		if (!Form_NumberText(text, false)) return false;
		*number = atof(text);
		return true;
	}
	default: return false;
	}
}

static const char* Form_OptionText(const xvalue* value, char buffer[64], char** owned)
{
	switch (xrtValueType(value)) {
	case XVALUE_STRING: return ValueTextOf(value);
	case XVALUE_BOOL: return ValueBoolOf(value) ? "true" : "false";
	case XVALUE_INT: snprintf(buffer, 64, "%lld", (long long)ValueIntOf(value)); return buffer;
	case XVALUE_FLOAT: snprintf(buffer, 64, "%g", ValueFloatOf(value)); return buffer;
	case XVALUE_ARRAY: case XVALUE_OBJECT: return *owned = xrtJsonStringify(value, false, NULL);
	default: return "";
	}
}

static xvalue* Form_Options(const xvalue* field)
{
	xvalue* options = ValueGet(field, "list");
	if (xrtValueType(options) == XVALUE_ARRAY) return options;
	options = ValueGet(field, "options");
	if (xrtValueType(options) == XVALUE_ARRAY) return options;
	xvalue* component = ValueGet(field, "component");
	if (ValueHas(component, "list")) return ValueGet(component, "list");
	if (ValueHas(component, "options")) return ValueGet(component, "options");
	xvalue* props = ValueGet(component, "props");
	return ValueHas(props, "list") ? ValueGet(props, "list") : ValueGet(props, "options");
}

static bool Form_CompileOptions(FormField* field, const xvalue* definition)
{
	xvalue* options = Form_Options(definition);
	if (xrtValueType(options) != XVALUE_ARRAY || !ValueCount(options)) return true;
	field->options = ValueObject();
	if (!field->options) return false;
	for (size_t i = 0; i < ValueCount(options); i++) {
		xvalue* value = xrtValueArrayGet(options, i);
		if (xrtValueType(value) == XVALUE_OBJECT)
			value = ValueHas(value, "value") ? ValueGet(value, "value") : ValueGet(value, "key");
		if (!value) continue;
		char buffer[64], *owned = NULL;
		const char* key = Form_OptionText(value, buffer, &owned);
		bool ok = key && ValueSetBool(field->options, key, true);
		xrtFree(owned);
		if (!ok) return false;
	}
	return true;
}

static FormFieldType Form_Type(const char* text)
{
	if (!text) return FORM_ANY;
	if (!strcmp(text, "string") || !strcmp(text, "text") || !strcmp(text, "email") || !strcmp(text, "url")) return FORM_TEXT;
	if (!strcmp(text, "number")) return FORM_NUMBER;
	if (!strcmp(text, "integer") || !strcmp(text, "int")) return FORM_INTEGER;
	if (!strcmp(text, "boolean") || !strcmp(text, "bool")) return FORM_BOOLEAN;
	if (!strcmp(text, "array")) return FORM_ARRAY;
	if (!strcmp(text, "object") || !strcmp(text, "table")) return FORM_OBJECT;
	return FORM_ANY;
}

static bool Form_CompileField(FormField* field, const xvalue* definition)
{
	const char* type = ValueText(definition, "type");
	field->type = Form_Type(type);
	field->format = ValueText(definition, "format");
	if (Form_IsBlank(field->format) && type && (!strcmp(type, "email") || !strcmp(type, "url"))) field->format = type;
	field->required = ValueBool(definition, "required");
	field->minLength = ValueInt(definition, "minLength");
	field->maxLength = ValueInt(definition, "maxLength");
	field->minItems = ValueInt(definition, "minItems");
	field->maxItems = ValueInt(definition, "maxItems");
	xvalue* minimum = ValueGet(definition, "min"), *maximum = ValueGet(definition, "max");
	field->hasRange = minimum || maximum;
	field->hasMin = Form_Number(minimum, &field->min);
	field->hasMax = Form_Number(maximum, &field->max);
	const char* pattern = ValueText(definition, "pattern");
	if (!Form_IsBlank(pattern)) {
		xregex* regex = xrtRegexCompile(xrtStrView(pattern));
		field->matcher = regex ? xrtRegexMatcherCreate(regex) : NULL;
		if (regex) xrtRegexRelease(regex);
		field->invalidPattern = !field->matcher;
	}
	return Form_CompileOptions(field, definition);
}

void Form_FreeSchema(FormSchema* schema)
{
	if (!schema) return;
	for (size_t i = 0; i < schema->count; i++) {
		xrtValueRelease(schema->fields[i].options);
		if (schema->fields[i].matcher) xrtRegexMatcherFree(schema->fields[i].matcher);
	}
	xrtFree(schema->fields);
	xrtValueRelease(schema->definition);
	xrtFree(schema);
}

static bool Form_CheckRequiredNames(FormSchema* schema, bool strict, char** error)
{
	for (size_t i = 0; i < ValueCount(schema->required); i++) {
		xvalue* item = xrtValueArrayGet(schema->required, i);
		if (xrtValueType(item) != XVALUE_STRING) {
			*error = xrtFormat("form schema required #%u must be a field name", (unsigned)i + 1);
			return false;
		}
		const char* name = ValueTextOf(item);
		if (Form_IsBlank(name) || !strict) continue;
		for (size_t j = 0; j < i; j++) {
			const char* prior = ValueTextOf(xrtValueArrayGet(schema->required, j));
			if (prior && !strcmp(name, prior)) {
				*error = xrtFormat("form schema required field duplicated: %s", name);
				return false;
			}
		}
		size_t j = 0;
		while (j < schema->count && strcmp(name, schema->fields[j].name)) j++;
		if (j == schema->count) {
			*error = xrtFormat("form schema required field not found: %s", name);
			return false;
		}
	}
	return true;
}

FormSchema* Form_CompileSchema(const char* json, size_t bytes, bool strict, char** error)
{
	*error = NULL;
	FormSchema* schema = xrtMalloc(sizeof(*schema));
	if (!schema) return NULL;
	memset(schema, 0, sizeof(*schema));
	schema->definition = xrtJsonParse(xrtStrViewN(json, bytes));
	const char* reason = "form schema json is invalid";
	if (xrtValueType(schema->definition) != XVALUE_OBJECT) goto fail;
	xvalue* fields = ValueGet(schema->definition, "fields");
	reason = "form schema fields must be an array";
	if (fields && xrtValueType(fields) != XVALUE_ARRAY) goto fail;
	schema->required = ValueGet(schema->definition, "required");
	reason = "form schema required must be an array";
	if (schema->required && xrtValueType(schema->required) != XVALUE_ARRAY) goto fail;
	size_t count = ValueCount(fields);
	if (count > (size_t)FormOptions.maxFields || ValueCount(schema->required) > (size_t)FormOptions.maxFields) {
		*error = xrtFormat("form schema fields count exceeds %d", FormOptions.maxFields);
		goto fail;
	}
	reason = "could not compile form schema";
	if (count) {
		schema->fields = xrtMalloc(count * sizeof(*schema->fields));
		if (!schema->fields) goto fail;
		memset(schema->fields, 0, count * sizeof(*schema->fields));
	}
	schema->count = count;
	for (size_t i = 0; i < count; i++) {
		xvalue* item = xrtValueArrayGet(fields, i);
		if (xrtValueType(item) != XVALUE_OBJECT) {
			*error = xrtFormat("form schema field #%u must be an object", (unsigned)i + 1);
			goto fail;
		}
		const char* name = ValueText(item, "name");
		if (Form_IsBlank(name)) {
			*error = xrtFormat("form schema field #%u name is required", (unsigned)i + 1);
			goto fail;
		}
		for (size_t j = 0; j < i; j++) {
			if (!strcmp(name, schema->fields[j].name)) {
				*error = xrtFormat("form schema field name duplicated: %s", name);
				goto fail;
			}
		}
		schema->fields[i].name = name;
		if (!Form_CompileField(&schema->fields[i], item)) goto fail;
		if (strict && schema->fields[i].invalidPattern) {
			*error = xrtFormat("%s pattern is invalid", name);
			goto fail;
		}
	}
	if (!Form_CheckRequiredNames(schema, strict, error)) goto fail;
	int64 limit = ValueInt(schema->definition, "maxSubmissionBytes");
	if (limit <= 0) limit = ValueInt(schema->definition, "maxBytes");
	if (limit <= 0) limit = FormOptions.submissionBytes;
	schema->maxBytes = limit < 1024 ? 1024 : limit > 1048576 ? 1048576 : (int)limit;
	return schema;
fail:
	if (!*error) *error = xrtStrDup(reason);
	Form_FreeSchema(schema);
	return NULL;
}

FormSchema* Form_GetSchema(int64 id, int64 version)
{
	FormSchemaSlot* available = NULL;
	for (size_t i = 0; i < sizeof(SchemaCache) / sizeof(*SchemaCache); i++) {
		FormSchemaSlot* slot = &SchemaCache[i];
		if (slot->id == id) {
			if (slot->version == version) return slot->schema;
			available = slot;
			break;
		}
		if (!slot->id && !available) available = slot;
	}
	sqlite3_stmt* stmt = FormSql[FORM_SCHEMA];
	FormSchema* schema = NULL;
	if (Pack_BindInt(stmt, 1, id) && Pack_BindInt(stmt, 2, version) && sqlite3_step(stmt) == SQLITE_ROW) {
		const char* text = (const char*)sqlite3_column_text(stmt, 0);
		char* error;
		if (text) {
			schema = Form_CompileSchema(text, sqlite3_column_bytes(stmt, 0), false, &error);
			xrtFree(error);
		}
	}
	Pack_Reset(stmt);
	if (!schema) return NULL;
	if (!available) available = &SchemaCache[NextSchema++ % (sizeof(SchemaCache) / sizeof(*SchemaCache))];
	Form_FreeSchema(available->schema);
	*available = (FormSchemaSlot){id, version, schema};
	return schema;
}

void Form_ClearSchemas(void)
{
	for (size_t i = 0; i < sizeof(SchemaCache) / sizeof(*SchemaCache); i++) Form_FreeSchema(SchemaCache[i].schema);
	memset(SchemaCache, 0, sizeof(SchemaCache));
	NextSchema = 0;
}

int Form_MaxBytes(const FormSchema* schema)
{
	return schema->maxBytes;
}

static bool Form_ValueEmpty(const xvalue* value)
{
	xvaluetype type = xrtValueType(value);
	return !value || type == XVALUE_NULL || (type == XVALUE_STRING && Form_IsBlank(ValueTextOf(value))) ||
		(type == XVALUE_ARRAY && !ValueCount(value));
}

static bool Form_MatchesType(const FormField* field, const xvalue* value)
{
	xvaluetype type = xrtValueType(value);
	switch (field->type) {
	case FORM_TEXT: return type == XVALUE_STRING;
	case FORM_NUMBER: return type == XVALUE_INT || type == XVALUE_FLOAT ||
		(type == XVALUE_STRING && Form_NumberText(ValueTextOf(value), false));
	case FORM_INTEGER: return type == XVALUE_INT || (type == XVALUE_STRING && Form_NumberText(ValueTextOf(value), true));
	case FORM_BOOLEAN: return type == XVALUE_BOOL;
	case FORM_ARRAY: return type == XVALUE_ARRAY;
	case FORM_OBJECT: return type == XVALUE_OBJECT;
	default: return true;
	}
}

static bool Form_MatchesFormat(const char* text, const char* format)
{
	if (Form_IsBlank(format) || Form_IsBlank(text)) return true;
	if (!strcmp(format, "email")) {
		const char* at = strchr(text, '@'), *dot = at ? strchr(at + 1, '.') : NULL;
		return at && at != text && dot && dot[1] && !strchr(at + 1, '@') && !strpbrk(text, " \t\r\n");
	}
	if (!strcmp(format, "url"))
		return (!strncmp(text, "http://", 7) || !strncmp(text, "https://", 8)) && !strpbrk(text, " \t\r\n");
	if (!strcmp(format, "phone") || !strcmp(format, "tel")) {
		int digits = 0;
		for (; *text; text++) {
			if (*text >= '0' && *text <= '9') digits++;
			else if (!strchr("+- ()", *text)) return false;
		}
		return digits >= 6 && digits <= 20;
	}
	if (!strcmp(format, "date"))
		return strlen(text) == 10 && strspn(text, "0123456789") == 4 && text[4] == '-' &&
			strspn(text + 5, "0123456789") == 2 && text[7] == '-' && strspn(text + 8, "0123456789") == 2;
	return true;
}

static bool Form_ContainsOption(const xvalue* options, const xvalue* value)
{
	char buffer[64], *owned = NULL;
	const char* key = Form_OptionText(value, buffer, &owned);
	bool allowed = key && ValueHas(options, key);
	xrtFree(owned);
	return allowed;
}

static bool Form_MatchesOptions(const FormField* field, const xvalue* value)
{
	if (!field->options || !ValueCount(field->options)) return true;
	if (xrtValueType(value) != XVALUE_ARRAY) return Form_ContainsOption(field->options, value);
	for (size_t i = 0; i < ValueCount(value); i++)
		if (!Form_ContainsOption(field->options, xrtValueArrayGet(value, i))) return false;
	return true;
}

static bool Form_MatchesPattern(FormField* field, xstrview text)
{
	if (field->invalidPattern) return false;
	if (!field->matcher) return true;
	xregexcapture capture = {0};
	return xrtRegexMatcherFind(field->matcher, text, 0) == XREGEX_MATCH &&
		xrtRegexMatcherCapture(field->matcher, 0, &capture) && capture.Matched && capture.Span.Begin == 0 && capture.Span.End == text.Size;
}

static char* Form_FieldError(FormField* field, const xvalue* value, bool* ok)
{
	const char* name = field->name;
	*ok = false;
	if (Form_ValueEmpty(value)) {
		if (field->required) return xrtFormat("%s is required", name);
	} else {
		if (!Form_MatchesType(field, value)) return xrtFormat("%s type is invalid", name);
		if (!Form_MatchesOptions(field, value)) return xrtFormat("%s option is invalid", name);
		xstrview text;
		if (xrtValueGetString(value, &text)) {
			if (memchr(text.Data, 0, text.Size)) return xrtFormat("%s contains an invalid character", name);
			if (!Form_MatchesFormat(text.Data, field->format)) return xrtFormat("%s format is invalid", name);
			if (field->minLength > 0 && text.Size < (uint64)field->minLength)
				return xrtFormat("%s minLength is %lld", name, (long long)field->minLength);
			if (field->maxLength > 0 && text.Size > (uint64)field->maxLength)
				return xrtFormat("%s maxLength is %lld", name, (long long)field->maxLength);
			if (!Form_MatchesPattern(field, text)) return xrtFormat("%s pattern is invalid", name);
		}
		if (xrtValueType(value) == XVALUE_ARRAY) {
			int64 count = ValueCount(value);
			if (field->minItems > 0 && count < field->minItems) return xrtFormat("%s minItems is %lld", name, (long long)field->minItems);
			if (field->maxItems > 0 && count > field->maxItems) return xrtFormat("%s maxItems is %lld", name, (long long)field->maxItems);
		}
		if (field->hasRange) {
			double number;
			if (!Form_Number(value, &number)) return xrtFormat("%s must be numeric", name);
			if (field->hasMin && number < field->min) return xrtFormat("%s min is %g", name, field->min);
			if (field->hasMax && number > field->max) return xrtFormat("%s max is %g", name, field->max);
		}
	}
	*ok = true;
	return NULL;
}

char* Form_CheckData(FormSchema* schema, const xvalue* data, bool* ok)
{
	*ok = false;
	xstrbuf missing = {0};
	bool hasMissing = false, built = true;
	for (size_t i = 0; i < ValueCount(schema->required); i++) {
		const char* name = ValueTextOf(xrtValueArrayGet(schema->required, i));
		if (Form_IsBlank(name) || !Form_ValueEmpty(ValueGet(data, name))) continue;
		built = xrtStrBufAppend(&missing, xrtStrView(hasMissing ? "," : "required fields missing: ")) &&
			xrtStrBufAppend(&missing, xrtStrView(name));
		hasMissing = true;
		if (!built) break;
	}
	if (hasMissing) {
		char* error = built ? xrtStrDupN(missing.Data, missing.Size) : NULL;
		xrtStrBufFree(&missing);
		return error;
	}
	for (size_t i = 0; i < schema->count; i++) {
		FormField* field = &schema->fields[i];
		char* error = Form_FieldError(field, ValueGet(data, field->name), ok);
		if (!*ok) return error;
	}
	*ok = true;
	return NULL;
}
