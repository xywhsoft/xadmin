#include "static_paths.h"
#include "value_util.h"
#include <stdio.h>
#include <string.h>

static bool Static_PathCharacter(unsigned char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		(c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
}

static bool Static_EqualFold(const char* text, size_t length, const char* value)
{
	return xrtStrCaseEqual(xrtStrViewN(text, length), xrtStrView(value));
}

static bool Static_PathSegment(const char* start, size_t length)
{
	if (!length || length > 127 || start[0] == '.' || start[length - 1] == '.') return false;
	for (size_t i = 0; i < length; i++) {
		unsigned char c = (unsigned char)start[i];
		if (!Static_PathCharacter(c) && c < 128) return false;
	}
	/* Device names also alias with an extension on Windows. */
	const char* dot = memchr(start, '.', length);
	size_t stem = dot ? (size_t)(dot - start) : length;
	if (stem == 3) {
		if (Static_EqualFold(start, stem, "con") || Static_EqualFold(start, stem, "prn") ||
			Static_EqualFold(start, stem, "aux") || Static_EqualFold(start, stem, "nul")) return false;
	}
	if (stem == 4 && start[3] >= '0' && start[3] <= '9' &&
		(Static_EqualFold(start, 3, "com") || Static_EqualFold(start, 3, "lpt"))) return false;
	return true;
}

bool Static_IsRelativePath(const char* path)
{
	if (!path || !*path) return false;
	size_t length = strlen(path);
	if (length > 240 || strstr(path, "..") || !xrtUtf8Valid(xrtStrViewN(path, length), NULL)) return false;
	for (const char* start = path;;) {
		const char* slash = strchr(start, '/');
		if (!Static_PathSegment(start, slash ? (size_t)(slash - start) : strlen(start))) return false;
		if (!slash) return true;
		start = slash + 1;
	}
}

char* Static_NormalizePath(const char* path, const char* urlPrefix)
{
	if (!path) return NULL;
	if (urlPrefix && !strncmp(path, urlPrefix, strlen(urlPrefix))) path += strlen(urlPrefix);
	else if (!strncmp(path, "/plugin-static/", 15)) return NULL;
	while (*path == '/') path++;
	if (!strncmp(path, "static/", 7)) path += 7;
	return Static_IsRelativePath(path) ? xrtStrDup(path) : NULL;
}

bool Static_IsHtmlPath(const char* relative)
{
	const char* extension = relative ? strrchr(relative, '.') : NULL;
	return extension && (Static_EqualFold(extension, strlen(extension), ".html") ||
		Static_EqualFold(extension, strlen(extension), ".htm"));
}

static bool Static_AppendSegment(xstrbuf* out, const char* text)
{
	if (!text || !*text) text = "item";
	bool dash = false;
	for (const unsigned char* cursor = (const unsigned char*)text; *cursor; cursor++) {
		unsigned char c = *cursor;
		if (Static_PathCharacter(c)) {
			if (!xrtStrBufAppendByte(out, (char)c)) return false;
			dash = false;
		} else if (!dash) {
			if (!xrtStrBufAppendByte(out, '-')) return false;
			dash = true;
		}
		if (out->Size > 240) return false;
	}
	return true;
}

static char* Static_ExpandPattern(const char* pattern, int64 id, const xvalue* item)
{
	if (strlen(pattern) > 240) return NULL;
	char identifier[24], category[24];
	snprintf(identifier, sizeof(identifier), "%lld", (long long)id);
	snprintf(category, sizeof(category), "%lld", (long long)ValueInt(item, "categoryId"));
	const char* title = ValueText(item, "title"), *slug = ValueText(item, "slug");
	if (!slug || !*slug) slug = ValueText(ValueGet(item, "data"), "slug");
	xstrbuf out = {0};
	bool ok = true;
	while (ok && *pattern) {
		const char* open = strchr(pattern, '{');
		if (!open) { ok = xrtStrBufAppend(&out, xrtStrView(pattern)); break; }
		ok = xrtStrBufAppend(&out, xrtStrViewN(pattern, (size_t)(open - pattern)));
		const char* close = strchr(open, '}');
		if (!ok || !close) { ok = false; break; }
		xstrview key = xrtStrViewN(open + 1, (size_t)(close - open - 1));
		const char* value = xrtStrEqual(key, XRT_STR_LITERAL("id")) ? identifier :
			xrtStrEqual(key, XRT_STR_LITERAL("title")) ? (title && *title ? title : identifier) :
			xrtStrEqual(key, XRT_STR_LITERAL("slug")) ? (slug && *slug ? slug : identifier) :
			xrtStrEqual(key, XRT_STR_LITERAL("categoryId")) ? category : NULL;
		ok = value && Static_AppendSegment(&out, value);
		pattern = close + 1;
	}
	char* result = ok ? xrtStrBufTake(&out) : NULL;
	xrtStrBufFree(&out);
	return result;
}

char* Static_OutputPath(const char* explicitPath, const char* pattern, const char* outputDir,
	const char* urlPrefix, int64 id, const xvalue* item)
{
	if (id <= 0) return NULL;
	char* expanded = explicitPath && *explicitPath ? NULL :
		pattern && *pattern ? Static_ExpandPattern(pattern, id, item) :
		xrtFormat("%s/%lld.html", outputDir, (long long)id);
	char* relative = Static_NormalizePath(expanded ? expanded : explicitPath, urlPrefix);
	xrtFree(expanded);
	if (relative && (!Static_IsHtmlPath(relative) ||
		(strlen(relative) >= 14 && Static_EqualFold(relative, 14, "content-packs/")))) {
		xrtFree(relative);
		relative = NULL;
	}
	return relative;
}

const char* Static_PathWarning(const char* pattern)
{
	if (!pattern || !*pattern) return NULL;
	if (!strcmp(pattern, "/") || !strcmp(pattern, "/*"))
		return "static pathPattern covers site root";
	if (!strncmp(pattern, "/admin", 6) || !strncmp(pattern, "/api", 4))
		return "static pathPattern overlaps admin/API prefix";
	if (!strncmp(pattern, "/css", 4) || !strncmp(pattern, "/js", 3) || !strncmp(pattern, "/img", 4) ||
		!strncmp(pattern, "/res", 4) || !strncmp(pattern, "/static", 7) || !strncmp(pattern, "/uploads", 8) ||
		!strncmp(pattern, "/plugin-static", 14))
		return "static pathPattern looks like a static resource path";
	if (!strncmp(pattern, "/{", 2) || !strncmp(pattern, "/*", 2))
		return "static pathPattern is broad; prefer a fixed prefix before placeholders";
	return NULL;
}

char* Static_TemplatePath(const char* name)
{
	if (!name || !*name) return xrtStrDup("static/detail.html");
	if (!Static_IsRelativePath(name)) return NULL;
	char* qualified = strchr(name, '/') ? xrtStrDup(name) : xrtFormat("static/%s", name);
	if (!qualified || Static_IsHtmlPath(qualified)) return qualified;
	char* result = xrtFormat("%s.html", qualified);
	xrtFree(qualified);
	return result;
}
