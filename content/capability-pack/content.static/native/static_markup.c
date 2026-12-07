#include "static_render.h"
#include "value_util.h"
#include <limits.h>
#include <string.h>

/* Match the legacy renderer's Markdown dialect and HTML handling. */
enum { MD_RAW_HTML_OFF = 0x20u | 0x40u, MD_GITHUB = 0xcu | 0x100u | 0x200u | 0x400u | 0x800u | 0x80000u | 0x100000u,
	MD_SKIP_UTF8_BOM = 0x0004u };
extern int md_html(const char* text, unsigned size, void (*write)(const char*, unsigned, void*),
	void* data, unsigned parserFlags, unsigned rendererFlags);

bool StaticMarkup_Configure(StaticRenderer* renderer)
{
	xvalue* metadata = xrtJsonParse(xrtStrView(Content_ModelMetadata()));
	const xvalue* spec = ValueGet(ValueGet(metadata, "data"), "spec");
	const xvalue* fields = ValueGet(ValueGet(spec, "entity"), "fields");
	renderer->groups = xrtValueRetain(ValueGet(ValueGet(spec, "presentation"), "displayGroups"));
	renderer->fields = ValueObject();
	bool ok = renderer->fields != NULL && xrtValueType(fields) == XVALUE_ARRAY;
	for (size_t i = 0; ok && i < ValueCount(fields); i++) {
		const xvalue* field = xrtValueArrayGet(fields, i);
		const char* name = ValueText(field, "name");
		if (name) ok = ValueSetRef(renderer->fields, name, field);
	}
	xrtValueRelease(metadata);
	return ok;
}

static bool StaticMarkup_Escape(xtemplatecall* call, xstrview text)
{
	size_t size = 0;
	char* escaped = xrtHtmlEscape(text, XHTML_ESCAPE_TEXT, &size);
	bool ok = escaped && xrtTemplateCallWrite(call, xrtStrViewN(escaped, size));
	xrtFree(escaped);
	return ok;
}

static bool StaticMarkup_Value(xtemplatecall* call, const xvalue* value)
{
	if (!value || xrtValueType(value) == XVALUE_NULL) return true;
	xstrview text;
	if (xrtValueGetString(value, &text)) return StaticMarkup_Escape(call, text);
	size_t size;
	char* json = xrtJsonStringify(value, false, &size);
	bool ok = json && StaticMarkup_Escape(call, xrtStrViewN(json, size));
	xrtFree(json);
	return ok;
}

static bool StaticMarkup_Group(xtemplatecall* call, const StaticRenderer* renderer, const xvalue* group, const xvalue* fields)
{
	const xvalue* names = ValueGet(group, "fields");
	bool open = false;
	for (size_t i = 0; i < ValueCount(names); i++) {
		const xvalue* field = xrtValueArrayGet(names, i);
		const char* key = ValueText(field, "name");
		if (!key) key = ValueTextOf(field);
		const xvalue* value = key ? ValueGet(fields, key) : NULL;
		if (!value || xrtValueType(value) == XVALUE_NULL) continue;
		if (!open) {
			const char* title = ValueText(group, "title");
			if (!xrtTemplateCallWrite(call, XRT_STR_LITERAL("<section class=\"field-group\"><h2>")) ||
				!StaticMarkup_Escape(call, xrtStrView(title ? title : "")) ||
				!xrtTemplateCallWrite(call, XRT_STR_LITERAL("</h2><dl>"))) return false;
			open = true;
		}
		const char* label = ValueText(field, "title");
		if (!label) label = ValueText(ValueGet(renderer->fields, key), "title");
		if (!xrtTemplateCallWrite(call, XRT_STR_LITERAL("<dt>")) || !StaticMarkup_Escape(call, xrtStrView(label ? label : key)) ||
			!xrtTemplateCallWrite(call, XRT_STR_LITERAL("</dt><dd>")) || !StaticMarkup_Value(call, value) ||
			!xrtTemplateCallWrite(call, XRT_STR_LITERAL("</dd>"))) return false;
	}
	return !open || xrtTemplateCallWrite(call, XRT_STR_LITERAL("</dl></section>"));
}

typedef struct StaticMarkdown {
	xtemplatecall* call;
	bool ok;
} StaticMarkdown;

static void StaticMarkup_MarkdownPart(const char* text, unsigned size, void* context)
{
	StaticMarkdown* output = context;
	output->ok = output->ok && xrtTemplateCallWrite(output->call, xrtStrViewN(text, size));
}

static bool StaticMarkup_Field(xtemplatecall* call)
{
	const StaticRenderer* renderer = xrtTemplateCallData(call);
	xtemplateargview argument;
	xtemplatevalue name;
	if (!xrtTemplateCallArgument(call, 0, &argument) || !xrtTemplateCallEval(call, &argument, &name) ||
		name.Type != XVALUE_STRING || !name.Text.Size || name.Text.Size > 105) return false;
	const xvalue* root = xrtTemplateCallRoot(call);
	if (xrtStrEqual(name.Text, XRT_STR_LITERAL("display_groups"))) {
		const xvalue* fields = ValueGet(ValueGet(root, "item"), "data");
		for (size_t i = 0; i < ValueCount(renderer->groups); i++)
			if (!StaticMarkup_Group(call, renderer, xrtValueArrayGet(renderer->groups, i), fields)) return false;
		return true;
	}
	char key[106];
	memcpy(key, name.Text.Data, name.Text.Size);
	key[name.Text.Size] = '\0';
	const xvalue* value = ValueGet(root, key);
	const char* typeKey = !strcmp(key, "content") ? renderer->bodyField : !strcmp(key, "summary") ? renderer->summaryField : key;
	const xvalue* field = ValueGet(renderer->fields, typeKey);
	const char* type = ValueText(ValueGet(field, "component"), "type");
	if (!type || !*type) type = ValueText(field, "type");
	xstrview text;
	if (!type || !xrtValueGetString(value, &text)) return StaticMarkup_Value(call, value);
	if (!strcmp(type, "editor_html") || !strcmp(type, "richtext")) return xrtTemplateCallWrite(call, text);
	if (!strcmp(type, "editor_md") || !strcmp(type, "markdown")) {
		StaticMarkdown output = {call, true};
		return text.Size <= UINT_MAX && md_html(text.Data, (unsigned)text.Size, StaticMarkup_MarkdownPart,
			&output, MD_GITHUB | MD_RAW_HTML_OFF, MD_SKIP_UTF8_BOM) == 0 && output.ok;
	}
	return StaticMarkup_Escape(call, text);
}

xtemplate* StaticMarkup_Compile(const StaticRenderer* renderer, xstrview source)
{
	const xtemplateextension extension = {XRT_STR_LITERAL("static_html"), XTEMPLATE_EXTENSION_STATEMENT,
		1, 1, StaticMarkup_Field, (void*)renderer, NULL};
	return XAdmin_CompilePluginTemplateWith(source, &extension);
}
