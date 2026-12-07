#include "seo_internal.h"
#ifdef XADMIN_CAP_CONTENT_SLUG
#include "packs/content.slug/native/slug.h"
#endif

enum SeoToken {
	TOKEN_ID, TOKEN_CONTENT_ID, TOKEN_TITLE, TOKEN_KEYWORDS, TOKEN_DESCRIPTION, TOKEN_SUMMARY,
	TOKEN_SLUG, TOKEN_CANONICAL, TOKEN_CATEGORY_ID, TOKEN_SITE_NAME, TOKEN_PLUGIN_XID, TOKEN_SEO_TITLE,
	TOKEN_SEO_KEYWORDS, TOKEN_SEO_DESCRIPTION, TOKEN_CATEGORY_TITLE, TOKEN_CATEGORY_SLUG,
	TOKEN_CATEGORY_PATH, TOKEN_CATEGORY_DESCRIPTION, TOKEN_PLUGIN_TITLE, TOKEN_COUNT
};

static const char* const SeoTokens[TOKEN_COUNT] = {
	"id", "contentId", "title", "keywords", "description", "summary", "slug", "canonical",
	"categoryId", "siteName", "pluginXid", "seoTitle", "seoKeywords", "seoDescription",
	"categoryTitle", "categorySlug", "categoryPath", "categoryDescription", "pluginTitle"
};

static const char* const SeoKeys[] = {"title", "keywords", "description", "canonical"};

typedef struct SeoPart {
	const char* literal;
	size_t size;
	int token;
} SeoPart;

const char* Seo_Text(const xvalue* object, const char* name)
{
	const char* text = ValueText(object, name);
	return text ? text : "";
}

static bool Seo_Blank(const char* text)
{
	return !text || !text[strspn(text, " \t\r\n")];
}

bool Seo_CanonicalSafe(const char* value)
{
	if (Seo_Blank(value)) return true;
	if (strlen(value) > 512 || (*value != '/' && strncmp(value, "http://", 7) && strncmp(value, "https://", 8))) return false;
	for (const unsigned char* p = (const unsigned char*)value; *p; p++)
		if (*p <= 32 || *p == 127 || *p == '\\') return false;
	return true;
}

static int Seo_FindToken(const char* name, size_t length, bool category)
{
	for (int i = 0; i < TOKEN_COUNT; i++) {
		bool shared = i == TOKEN_CATEGORY_ID || i == TOKEN_SITE_NAME || i == TOKEN_PLUGIN_XID;
		if (!shared && (category != (i >= TOKEN_CATEGORY_TITLE))) continue;
		if (strlen(SeoTokens[i]) == length && !memcmp(name, SeoTokens[i], length)) return i;
	}
	return -1;
}

static bool Seo_Compile(SeoTemplate* plan, const char* source, bool category)
{
	if (Seo_Blank(source)) return true;
	plan->source = xrtStrDup(source);
	if (!plan->source || !xrtArrayInit(&plan->parts, sizeof(SeoPart))) return false;
	const char* literal = plan->source;
	for (const char* open = strchr(literal, '{'); open; open = strchr(open + 1, '{')) {
		const char* end = open + 1 + strspn(open + 1, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ");
		int token = *end == '}' ? Seo_FindToken(open + 1, (size_t)(end - open - 1), category) : -1;
		if (token < 0) continue;
		SeoPart part = {literal, (size_t)(open - literal), token};
		if (!xrtArrayPush(&plan->parts, &part)) return false;
		literal = end + 1;
		open = end;
	}
	SeoPart tail = {literal, strlen(literal), -1};
	return xrtArrayPush(&plan->parts, &tail);
}

static bool Seo_Render(const SeoTemplate* plan, const char* const* variables, char** result)
{
	*result = NULL;
	if (!plan->source) return true;
	xstrbuf out = {0};
	bool ok = true;
	for (size_t i = 0; ok && i < plan->parts.Count; i++) {
		const SeoPart* part = xrtArrayConstGet(&plan->parts, i);
		ok = (!part->size || xrtStrBufAppend(&out, xrtStrViewN(part->literal, part->size))) &&
			(part->token < 0 || !*variables[part->token] || xrtStrBufAppend(&out, xrtStrView(variables[part->token])));
	}
	if (ok && out.Size) *result = xrtStrBufTake(&out);
	xrtStrBufFree(&out);
	return ok;
}

bool Seo_Configure(const xvalue* options)
{
	static const char* const content[] = {"titleTemplate", "keywordsTemplate", "descriptionTemplate", "canonicalTemplate"};
	static const char* const category[] = {"categoryTitleTemplate", "categoryKeywordsTemplate",
		"categoryDescriptionTemplate", "categoryCanonicalTemplate"};
	Seo.maxList = Pack_Limit(ValueInt(options, "maxListRows"), 500, 1000);
	Seo.maxBody = Pack_Limit(ValueInt(options, "maxRequestBytes"), 65536, 262144);
	for (size_t i = 0; i < SEO_FIELD_COUNT; i++)
		if (!Seo_Compile(&Seo.content[i], Seo_Text(options, content[i]), false) ||
			!Seo_Compile(&Seo.category[i], Seo_Text(options, category[i]), true)) {
			Seo_ReleaseTemplates();
			return false;
		}
	return true;
}

void Seo_ReleaseTemplates(void)
{
	for (size_t i = 0; i < SEO_FIELD_COUNT; i++) {
		xrtArrayUnit(&Seo.content[i].parts);
		xrtArrayUnit(&Seo.category[i].parts);
		xrtFree(Seo.content[i].source);
		xrtFree(Seo.category[i].source);
		Seo.content[i].source = Seo.category[i].source = NULL;
	}
}

static bool Seo_AddVariables(xvalue* meta, const char* const* values)
{
	xvalue* table = ValueObject();
	bool ok = table != NULL;
	for (size_t i = 0; ok && i < TOKEN_COUNT; i++)
		if (values[i]) ok = ValueSetText(table, SeoTokens[i], values[i]);
	ok = ok && ValueSetRef(meta, "templateVariables", table);
	xrtValueRelease(table);
	return ok;
}

static bool Seo_AppendMeta(xvalue* item, const char* field, const SeoTemplate* templates, const char* const* overrides,
	const char* const* supplied, const char** fields, const char** variables, bool category)
{
	static const int metaTokens[] = {TOKEN_TITLE, TOKEN_KEYWORDS, TOKEN_DESCRIPTION, TOKEN_CANONICAL};
	char* rendered[SEO_FIELD_COUNT] = {0};
	bool ok = true;
	for (size_t i = 0; ok && i < SEO_FIELD_COUNT; i++) {
		if (Seo_Blank(supplied[i])) ok = Seo_Render(&templates[i], variables, &rendered[i]);
		if (!Seo_Blank(rendered[i])) fields[i] = rendered[i];
		if (!category) variables[metaTokens[i]] = fields[i];
	}
	xvalue* meta = ok ? ValueObject() : NULL;
	ok = meta != NULL;
	for (size_t i = 0; ok && i < SEO_FIELD_COUNT; i++) {
		if (overrides && !Seo_Blank(overrides[i]) && (i != SEO_CANONICAL || Seo_CanonicalSafe(overrides[i])))
			fields[i] = overrides[i];
		if (!category) variables[metaTokens[i]] = fields[i];
		if (i != SEO_CANONICAL || (*fields[i] && Seo_CanonicalSafe(fields[i])))
			ok = ValueSetText(meta, SeoKeys[i], fields[i]);
		else if (!category)
			variables[TOKEN_CANONICAL] = "";
	}
	if (ok && !category) ok = ValueSetText(meta, "slug", variables[TOKEN_SLUG]);
	ok = ok && Seo_AddVariables(meta, variables) && ValueSetRef(item, field, meta);
	xrtValueRelease(meta);
	for (size_t i = 0; i < SEO_FIELD_COUNT; i++) xrtFree(rendered[i]);
	return ok;
}

bool Seo_ReadMeta(xvalue* item, sqlite3_stmt* stmt, int offset)
{
	const xvalue* data = ValueGet(item, "data");
	const char* overrides[SEO_FIELD_COUNT];
	for (int i = 0; i < SEO_FIELD_COUNT; i++) overrides[i] = (const char*)sqlite3_column_text(stmt, offset + i);
	const char* supplied[] = {Seo_Text(data, "seo_title"), Seo_Text(data, "seo_keywords"), Seo_Text(data, "seo_description"), ""};
	char id[32], category[32], canonical[160];
	snprintf(id, sizeof(id), "%lld", (long long)ValueInt(item, "id"));
	snprintf(category, sizeof(category), "%lld", (long long)ValueInt(item, "categoryId"));
	snprintf(canonical, sizeof(canonical), "/plugin/%s/detail?id=%s", Seo.xid, id);
	const char* slug = Seo_Text(item, "slug");
	if (!*slug) slug = Seo_Text(data, "slug");
	char* pretty = NULL;
#ifdef XADMIN_CAP_CONTENT_SLUG
	if (*slug && !(pretty = Slug_PublicUrl(slug))) return false;
#endif
	const char* defaultCanonical = pretty ? pretty : canonical;
	const char* summary = Seo_Text(data, "summary");
	const char* fields[] = {Seo_Blank(supplied[SEO_TITLE]) ? Seo_Text(item, "title") : supplied[SEO_TITLE],
		supplied[SEO_KEYWORDS], Seo_Blank(supplied[SEO_DESCRIPTION]) ? summary : supplied[SEO_DESCRIPTION], defaultCanonical};
	const char* variables[TOKEN_COUNT] = {
		[TOKEN_ID] = id, [TOKEN_CONTENT_ID] = id, [TOKEN_TITLE] = fields[SEO_TITLE],
		[TOKEN_KEYWORDS] = fields[SEO_KEYWORDS], [TOKEN_DESCRIPTION] = fields[SEO_DESCRIPTION],
		[TOKEN_SUMMARY] = summary, [TOKEN_SLUG] = slug, [TOKEN_CANONICAL] = defaultCanonical,
		[TOKEN_CATEGORY_ID] = category, [TOKEN_SITE_NAME] = Content_SiteTitle(), [TOKEN_PLUGIN_XID] = Seo.xid,
		[TOKEN_SEO_TITLE] = supplied[SEO_TITLE], [TOKEN_SEO_KEYWORDS] = supplied[SEO_KEYWORDS],
		[TOKEN_SEO_DESCRIPTION] = supplied[SEO_DESCRIPTION]
	};
	bool ok = Seo_AppendMeta(item, "seoMeta", Seo.content, overrides, supplied, fields, variables, false);
	xrtFree(pretty);
	return ok;
}

bool Seo_CategoryFields(xvalue* category)
{
	const char* title = Seo_Text(category, "title");
	const char* description = Seo_Text(category, "description");
	const char* supplied[] = {Seo_Text(category, "seoTitle"), Seo_Text(category, "seoKeywords"),
		Seo_Text(category, "seoDescription"), ""};
	const char* fields[] = {Seo_Blank(supplied[SEO_TITLE]) ? title : supplied[SEO_TITLE], supplied[SEO_KEYWORDS],
		Seo_Blank(supplied[SEO_DESCRIPTION]) ? description : supplied[SEO_DESCRIPTION], ""};
	char id[32];
	snprintf(id, sizeof(id), "%lld", (long long)ValueInt(category, "id"));
	const char* variables[TOKEN_COUNT] = {
		[TOKEN_CATEGORY_ID] = id, [TOKEN_SITE_NAME] = Content_SiteTitle(), [TOKEN_PLUGIN_XID] = Seo.xid,
		[TOKEN_CATEGORY_TITLE] = title, [TOKEN_CATEGORY_SLUG] = Seo_Text(category, "slug"),
		[TOKEN_CATEGORY_PATH] = Seo_Text(category, "path"), [TOKEN_CATEGORY_DESCRIPTION] = description,
		[TOKEN_PLUGIN_TITLE] = Content_SiteTitle()
	};
	return Seo_AppendMeta(category, "seo", Seo.category, NULL, supplied, fields, variables, true);
}

bool Seo_DetailPage(xvalue* page, XS_RequestObject request, xvalue* session)
{
	(void)request; (void)session;
	const xvalue* meta = ValueGet(ValueGet(page, "content"), "seoMeta");
	const xvalue* title = ValueGet(meta, "title");
	return !title || ValueSetRef(page, "documentTitle", title);
}
