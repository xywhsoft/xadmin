#include "sitemap_internal.h"

#define XML_DECL "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
#define URLSET "<urlset xmlns=\"http://www.sitemaps.org/schemas/sitemap/0.9\">\n"
#define INDEX_SET "<sitemapindex xmlns=\"http://www.sitemaps.org/schemas/sitemap/0.9\">\n"

const char* const SitemapFileNames[] = {
	"sitemap.xml", "sitemap-index.xml", "rss.xml", "robots.txt", "cache.json", "dirty.json"
};

static const char* const SitemapTypes[] = {
	"Content-Type: application/xml; charset=utf-8\r\nCache-Control: no-store\r\n",
	"Content-Type: application/xml; charset=utf-8\r\nCache-Control: no-store\r\n",
	"Content-Type: application/rss+xml; charset=utf-8\r\nCache-Control: no-store\r\n",
	"Content-Type: text/plain; charset=utf-8\r\nCache-Control: no-store\r\n"
};

static bool Sitemap_Text(xstrbuf* body, const char* text)
{
	return xrtStrBufAppend(body, xrtStrView(text));
}

static bool Sitemap_Escape(xstrbuf* body, xstrview text)
{
	size_t start = 0;
	for (size_t i = 0; i < text.Size; i++) {
		unsigned char ch = (unsigned char)text.Data[i];
		const char* replacement;
		switch (ch) {
		case '&': replacement = "&amp;"; break;
		case '<': replacement = "&lt;"; break;
		case '>': replacement = "&gt;"; break;
		case '"': replacement = "&quot;"; break;
		case 39: replacement = "&apos;"; break;
		default:
			if (ch >= 32 || ch == '\n' || ch == '\r' || ch == '\t') continue;
			replacement = "";
		}
		if ((i > start && !xrtStrBufAppend(body, xrtStrViewN(text.Data + start, i - start))) ||
			(*replacement && !Sitemap_Text(body, replacement))) return false;
		start = i + 1;
	}
	return start == text.Size || xrtStrBufAppend(body, xrtStrViewN(text.Data + start, text.Size - start));
}

static xstrview Sitemap_Column(sqlite3_stmt* stmt, int column)
{
	const char* text = (const char*)sqlite3_column_text(stmt, column);
	return text ? xrtStrViewN(text, (size_t)sqlite3_column_bytes(stmt, column)) : (xstrview){0};
}

static bool Sitemap_Location(xstrbuf* body, const char* path)
{
	return path && Sitemap_Escape(body, xrtStrView(Sitemap.baseUrl)) && Sitemap_Escape(body, xrtStrView(path));
}

static bool Sitemap_AppendEntry(xstrbuf* body, sqlite3_stmt* stmt, bool rss)
{
	char fallback[128];
	char* path = Sitemap_ItemPath(sqlite3_column_int64(stmt, 0), (const char*)sqlite3_column_text(stmt, 1), fallback);
	bool ok;
	if (rss) {
		xstrview title = Sitemap_Column(stmt, 2), summary = Sitemap_Column(stmt, 3);
		ok = Sitemap_Text(body, "<item><title>") && Sitemap_Escape(body, title) &&
			Sitemap_Text(body, "</title><link>") && Sitemap_Location(body, path) &&
			Sitemap_Text(body, "</link><description>") && Sitemap_Escape(body, summary.Size ? summary : title) &&
			Sitemap_Text(body, "</description></item>\n");
	} else {
		ok = Sitemap_Text(body, "  <url><loc>") && Sitemap_Location(body, path) &&
			Sitemap_Text(body, "</loc><changefreq>weekly</changefreq><priority>0.8</priority></url>\n");
	}
	if (path != fallback) xrtFree(path);
	return ok;
}

static bool Sitemap_WriteRows(sqlite3_stmt* stmt, void* opaque)
{
	xstrbuf* body = opaque;
	bool rss = sqlite3_column_count(stmt) == 4;
	int rc;
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
		if (!Sitemap_AppendEntry(body, stmt, rss)) return false;
	return rc == SQLITE_DONE;
}

static bool Sitemap_PageRows(xstrbuf* body, int64 page)
{
	sqlite3_stmt* stmt = Sitemap.page.statement;
	bool bound = Pack_BindInt(stmt, Sitemap.pageLimit, SITEMAP_PAGE_ROWS) &&
		Pack_BindInt(stmt, Sitemap.pageOffset, (page - 1) * SITEMAP_PAGE_ROWS);
	if (!bound) Pack_Reset(stmt);
	return bound && Content_RunPublicQuery(&Sitemap.page, NULL, NULL, Sitemap_WriteRows, body);
}

static bool Sitemap_RssRows(xstrbuf* body)
{
	sqlite3_stmt* stmt = Sitemap.feed.statement;
	bool bound = Pack_BindInt(stmt, Sitemap.feedLimit, Sitemap.maxRss);
	if (!bound) Pack_Reset(stmt);
	return bound && Content_RunPublicQuery(&Sitemap.feed, NULL, NULL, Sitemap_WriteRows, body);
}

bool Sitemap_BuildIndex(int64 total, xstrbuf* body)
{
	if (!Sitemap_Text(body, XML_DECL INDEX_SET)) return false;
	int64 pages = total > 0 ? 1 + (total - 1) / SITEMAP_PAGE_ROWS : 1;
	for (int64 i = 1; i <= pages; i++)
		if (!Sitemap_Text(body, "  <sitemap><loc>") || !Sitemap_Escape(body, xrtStrView(Sitemap.baseUrl)) ||
			!xrtStrBufAppendFormat(body, "/api/plugin/%s/sitemap.xml?page=%lld</loc></sitemap>\n", Sitemap.xid, (long long)i)) return false;
	return Sitemap_Text(body, "</sitemapindex>\n");
}

bool Sitemap_BuildDocument(enum SitemapDocument kind, int64 page, xstrbuf* body)
{
	switch (kind) {
	case SITEMAP_XML:
		return Sitemap_Text(body, XML_DECL URLSET) && Sitemap_PageRows(body, page) && Sitemap_Text(body, "</urlset>\n");
	case SITEMAP_INDEX: {
		int64 total;
		return Sitemap_Count(&total) && Sitemap_BuildIndex(total, body);
	}
	case SITEMAP_RSS:
		return xrtStrBufAppendFormat(body, XML_DECL "<rss version=\"2.0\"><channel><title>%s</title><link>", Sitemap.xid) &&
			Sitemap_Escape(body, xrtStrView(Sitemap.baseUrl)) &&
			xrtStrBufAppendFormat(body, "/plugin/%s</link><description>%s feed</description>\n", Sitemap.xid, Sitemap.xid) &&
			Sitemap_RssRows(body) && Sitemap_Text(body, "</channel></rss>\n");
	case SITEMAP_ROBOTS:
		return xrtStrBufAppendFormat(body, "User-agent: *\nAllow: /\nSitemap: %s/api/plugin/%s/sitemap.xml\n", Sitemap.baseUrl, Sitemap.xid);
	default:
		return false;
	}
}

static void Sitemap_ReplyDocument(enum SitemapDocument kind, XS_RequestObject req, XS_ResponseObject resp)
{
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 page = kind == SITEMAP_XML ? Pack_Limit(Pack_Query(req, "page", 1), 1, INT32_MAX) : 1;
	SitemapMemory* cached = &Sitemap.memory[kind];
	int64 revision = 0;
	bool canCache = page == 1 && (!Sitemap.access || kind == SITEMAP_ROBOTS) && Sitemap_ReadRevision(&revision);
	uint64 now = canCache ? XAdmin_MonotonicUs() : 0;
	bool fresh = canCache && cached->body.Data && cached->revision == revision &&
		(!Sitemap.ttl || now - cached->savedAt < (uint64)Sitemap.ttl * 1000000);
	if (fresh) {
		xsHttpReplyAuto(resp, 200, SitemapTypes[kind], cached->body.Data, cached->body.Size);
		return;
	}
	xstrbuf body = {0};
	if (Sitemap_BuildDocument(kind, page, &body)) {
		xsHttpReplyAuto(resp, 200, SitemapTypes[kind], body.Data, body.Size);
		if (canCache) {
			xrtStrBufFree(&cached->body);
			*cached = (SitemapMemory){.body = body, .revision = revision, .savedAt = now};
			return;
		}
	} else xsHttpReplyAuto(resp, 500, "Content-Type: text/plain; charset=utf-8\r\nCache-Control: no-store\r\n", "could not build sitemap", 0);
	xrtStrBufFree(&body);
}

void Sitemap_Xml(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Sitemap_ReplyDocument(SITEMAP_XML, req, resp);
}

void Sitemap_Index(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Sitemap_ReplyDocument(SITEMAP_INDEX, req, resp);
}

void Sitemap_Rss(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Sitemap_ReplyDocument(SITEMAP_RSS, req, resp);
}

void Sitemap_Robots(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Sitemap_ReplyDocument(SITEMAP_ROBOTS, req, resp);
}
