#include "static_render.h"
#include "static_files.h"
#include "static_paths.h"
#include "value_util.h"
#include <stdio.h>
#include <string.h>

bool StaticRenderer_Start(StaticRenderer* renderer, XAdminPluginHandle handle)
{
	char* resource = XAdmin_PluginResourcePath(handle, "template", "static");
	renderer->templatePath = resource ? xrtPathParent(resource) : NULL;
	xrtFree(resource);
	renderer->summaryField = "summary";
	renderer->bodyField = "content";
	for (const ContentModelColumn* field = Content_ModelColumns(); field->name; field++) {
		if (!field->publicField) continue;
		if (!strcmp(field->role, "summary")) renderer->summaryField = field->name;
		if (!strcmp(field->role, "content") || !strcmp(field->role, "body") ||
			(!strcmp(field->name, "body") && !strcmp(renderer->bodyField, "content"))) renderer->bodyField = field->name;
	}
	if (!StaticMarkup_Configure(renderer)) return false;
	renderer->defaultPage = StaticMarkup_Compile(renderer, xrtStrView(StaticDefaultPage));
	return renderer->defaultPage != NULL;
}

void StaticRenderer_Stop(StaticRenderer* renderer)
{
	xrtFree(renderer->templatePath);
	xrtTemplateRelease(renderer->defaultPage);
	xrtValueRelease(renderer->fields);
	xrtValueRelease(renderer->groups);
	memset(renderer, 0, sizeof(*renderer));
}

static bool Static_SetAlias(xvalue* variables, const xvalue* fields, const char* key, const char* source)
{
	const xvalue* value = ValueGet(fields, source);
	if (!value && strcmp(key, source)) value = ValueGet(fields, key);
	return !value || ValueSetRef(variables, key, value);
}

static xvalue* Static_Variables(const StaticRenderer* renderer, const xvalue* item)
{
	xvalue* variables = ValueObject();
	const xvalue* fields = ValueGet(item, "data");
	static const char* const keys[] = {"id", "title", "status", "slug", "cover", "categoryId",
		"createTime", "updateTime", "createTimeText", "updateTimeText", "publishTime"};
	bool ok = variables && fields && xrtValueObjectMerge(variables, fields, XVALUE_MERGE_REPLACE) &&
		ValueSetRef(variables, "item", item) &&
		Static_SetAlias(variables, fields, "summary", renderer->summaryField) &&
		Static_SetAlias(variables, fields, "content", renderer->bodyField);
	for (size_t i = 0; ok && i < sizeof(keys) / sizeof(*keys); i++) {
		const xvalue* field = ValueGet(item, keys[i]);
		if (field) ok = ValueSetRef(variables, keys[i], field);
	}
	if (ok) return variables;
	xrtValueRelease(variables);
	return NULL;
}

static bool Static_LegacyToken(const char* name, size_t size)
{
	const char* valid = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_0123456789";
	if (!size || size > 105 || (*name >= '0' && *name <= '9')) return false;
	for (size_t i = 0; i < size; i++) if (!strchr(valid, name[i])) return false;
	return true;
}

/* Translate old tokens before compiling. A value containing @@title@@ can
 * never become another substitution because xrt inserts it only at render. */
static xtemplate* Static_CompileTemplate(const StaticRenderer* renderer, char* source)
{
	xstrbuf adapted = {0};
	bool ok = true;
	while (ok && *source) {
		char* open = strstr(source, "@@");
		if (!open) { ok = xrtStrBufAppend(&adapted, xrtStrView(source)); break; }
		char* close = strstr(open + 2, "@@");
		size_t size = close ? (size_t)(close - open - 2) : 0;
		if (!Static_LegacyToken(open + 2, size)) {
			ok = xrtStrBufAppend(&adapted, xrtStrViewN(source, (size_t)(open - source) + 2));
			source = open + 2;
			continue;
		}
		bool markup = size > 5 && !memcmp(open + 2 + size - 5, "_html", 5);
		if (markup) size -= 5;
		ok = xrtStrBufAppend(&adapted, xrtStrViewN(source, (size_t)(open - source))) &&
			xrtStrBufAppend(&adapted, xrtStrView(markup ? "{{#static_html:'" : "{{$")) &&
			xrtStrBufAppend(&adapted, xrtStrViewN(open + 2, size)) &&
			xrtStrBufAppend(&adapted, xrtStrView(markup ? "'}}" : "}}"));
		source = close + 2;
	}
	xtemplate* page = ok ? StaticMarkup_Compile(renderer, xrtStrBufView(&adapted)) : NULL;
	xrtStrBufFree(&adapted);
	return page;
}

static char* Static_TemplateSource(const char* templatePath, const char* relative)
{
	const xfileoptions options = {.Flags = XFILE_READ | XFILE_NOFOLLOW, .Share = XFILE_SHARE_READ};
	/* Generation replaces the package directory while the old image is
	 * still running. Retain a root handle only for this read. */
	xroot root = templatePath ? xrtRootOpen(templatePath) : NULL;
	xfile file = root ? xrtRootFileOpen(root, relative, &options) : NULL;
	if (root) xrtRootClose(root);
	if (!file) return NULL;
	xfileinfo info;
	char* text = NULL;
	if (xrtFileStat(file, &info) && info.Type == XFILE_TYPE_FILE && info.Size > 0 && info.Size <= 1024 * 1024) {
		size_t size = (size_t)info.Size, read = 0;
		text = xrtMalloc(size + 1);
		if (text && (!xrtReadFull(file, text, size, &read) || read != size || memchr(text, 0, size))) {
			xrtFree(text);
			text = NULL;
		}
		if (text) text[size] = '\0';
	}
	xrtClose(file);
	return text;
}

bool StaticRenderer_Render(const StaticRenderer* renderer, const char* templateName,
	const xvalue* publicItem, xstrbuf* html)
{
	if (!publicItem) return xrtStrBufAppend(html, xrtStrView(StaticRestrictedPage));
	char* path = Static_TemplatePath(templateName);
	if (!path) return false;
	char* source = Static_TemplateSource(renderer->templatePath, path);
	xtemplate* custom = source ? Static_CompileTemplate(renderer, source) : NULL;
	xtemplate* page = source ? custom : !strcmp(path, "static/detail.html") ? renderer->defaultPage : NULL;
	xvalue* variables = page ? Static_Variables(renderer, publicItem) : NULL;
	xtemplaterenderconfig config;
	xrtTemplateRenderHtmlConfigInit(&config);
	config.Root = variables;
	config.Current = variables;
	bool ok = variables && xrtTemplateRenderTo(page, &config, html) && html->Size > 0;
	if (!ok) {
		const xerror* error = xrtGetError();
		printf("[static] template %s could not render: %s\n", path,
			error && xrtErrorMessage(error) ? xrtErrorMessage(error) : "missing or empty output");
	}
	xrtValueRelease(variables);
	xrtTemplateRelease(custom);
	xrtFree(source);
	xrtFree(path);
	return ok;
}
