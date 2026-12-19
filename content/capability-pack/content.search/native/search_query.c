#include "search_internal.h"

#define SEARCH_PUBLIC_KEYWORDS "coalesce(idx.public_keywords,idx.keywords)"
#define SEARCH_PUBLIC_SUMMARY "coalesce(idx.public_summary,idx.summary)"
#define SEARCH_PUBLIC_BODY "coalesce(idx.public_body,idx.body)"
#define SEARCH_JOIN_INDEX " JOIN content_search_index AS idx ON idx.content_id=content_item.id"

static const char* Search_From(bool indexed)
{
	/* Drive the indexed path from exactly one posting list. */
	return indexed ? " FROM content_search_gram AS g CROSS JOIN content_search_index AS idx ON idx.content_id=g.content_id"
		" CROSS JOIN content_item ON content_item.id=g.content_id" :
		" FROM content_search_index AS idx CROSS JOIN content_item ON content_item.id=idx.content_id";
}

static void Search_QueryParameters(SearchPrepared* prepared)
{
	sqlite3_stmt* stmt = prepared->query.statement;
	prepared->context = sqlite3_bind_parameter_index(stmt, ":terms");
	prepared->category = sqlite3_bind_parameter_index(stmt, ":category");
	prepared->primary = sqlite3_bind_parameter_index(stmt, ":primary");
	prepared->secondary = sqlite3_bind_parameter_index(stmt, ":secondary");
	prepared->limit = sqlite3_bind_parameter_index(stmt, ":limit");
	prepared->offset = sqlite3_bind_parameter_index(stmt, ":offset");
}

static bool Search_PreparePair(SearchQueryPair* pair, bool admin, bool indexed)
{
	const char* k = admin ? "idx.keywords" : SEARCH_PUBLIC_KEYWORDS;
	const char* s = admin ? "idx.summary" : SEARCH_PUBLIC_SUMMARY;
	const char* b = admin ? "idx.body" : SEARCH_PUBLIC_BODY;
	const char* from = Search_From(indexed);
	const char* postings = indexed ?
		" AND g.gram=:primary AND (:secondary=:primary OR EXISTS(SELECT 1 FROM content_search_gram AS g2 "
		"WHERE g2.gram=:secondary AND g2.content_id=g.content_id" : "";
	const char* postingClose = !indexed ? "" : admin ? "))" : " AND g2.is_public=1)) AND g.is_public=1";
#ifdef XADMIN_CAP_CONTENT_CATEGORY
	const char* category = " AND (:category<=0 OR content_item.category_id=:category)";
#else
	const char* category = "";
#endif
	char* count = xrtFormat("SELECT count(*)%s", from);
	char* filter = xrtFormat(" AND idx.postings_dirty=0 AND idx.status>=%d%s%s%s AND content_search_matches(:terms,idx.title,%s,%s,%s)",
		admin ? 0 : Content_PublicStatus(), postings, postingClose, category, k, s, b);
	char* projection = xrtFormat(",idx.title,%s,%s,%s,selected.updated,selected.score", k, s, b);
	char* ranked = xrtFormat("SELECT content_item.id,content_item.update_time AS updated,"
		"content_search_weighted_score(:terms,idx.title,%s,%s,%s,content_item.update_time) AS score%s", k, s, b, from);
	bool ok = count && filter && projection && ranked;
	if (ok && admin) {
		char* sql = xrtFormat("%s WHERE content_item.delete_time=0%s", count, filter);
		ok = sql && (pair->count.query.statement = XP_SQL(Search.db, sql));
		xrtFree(sql);
	} else if (ok) ok = Content_PreparePublicQuery(&pair->count.query, count, filter);
	ok = ok && Content_PrepareRankedItems(&pair->list.query, ranked, filter, projection, SEARCH_JOIN_INDEX, admin);
	if (ok) {
		Search_QueryParameters(&pair->count);
		Search_QueryParameters(&pair->list);
		ok = pair->count.context && pair->list.context && pair->list.limit && pair->list.offset &&
			(!indexed || (pair->count.primary && pair->count.secondary && pair->list.primary && pair->list.secondary));
	}
	xrtFree(ranked);
	xrtFree(projection);
	xrtFree(filter);
	xrtFree(count);
	return ok;
}

bool Search_PrepareQueries(void)
{
	for (size_t scope = 0; scope < SEARCH_SCOPE_COUNT; scope++)
		for (size_t variant = 0; variant < SEARCH_QUERY_VARIANTS; variant++)
			if (!Search_PreparePair(&Search.reads[scope][variant], scope != 0, variant != 0)) return false;
	return true;
}

typedef struct SearchRequest {
	SearchTerms* terms;
	SearchQueryPair* pair;
	XS_RequestObject req;
	xvalue* session;
	xvalue* results;
	int64 category, offset, count;
	int limit;
	bool admin, suggest;
} SearchRequest;

static bool Search_Bind(const SearchPrepared* prepared, const SearchRequest* request)
{
	sqlite3_stmt* stmt = prepared->query.statement;
	SearchTerms* terms = request->terms;
	bool ok = sqlite3_bind_pointer(stmt, prepared->context, terms, SEARCH_CONTEXT_TYPE, NULL) == SQLITE_OK &&
		(!prepared->category || Pack_BindInt(stmt, prepared->category, request->category)) &&
		(!prepared->primary || (Pack_BindInt(stmt, prepared->primary, terms->primaryGram) &&
			Pack_BindInt(stmt, prepared->secondary, terms->secondaryGram)));
	if (ok && prepared->limit)
		ok = Pack_BindInt(stmt, prepared->limit, request->limit) && Pack_BindInt(stmt, prepared->offset, request->offset);
	if (!ok) Pack_Reset(stmt);
	return ok;
}

static bool Search_AppendResult(sqlite3_stmt* stmt, const SearchRequest* request, int extra)
{
	if (request->suggest) {
		xvalue* suggestion = ValueObject();
		bool ok = suggestion && ValueSetInt(suggestion, "id", sqlite3_column_int64(stmt, 0)) &&
			ValueSetText(suggestion, "title", (const char*)sqlite3_column_text(stmt, 1)) &&
			ValueArrayRef(request->results, suggestion);
		xrtValueRelease(suggestion);
		return ok;
	}
	xvalue* item = request->admin ? Content_ReadAdminItem(stmt) : Content_ReadPublicItem(stmt);
	if (!item) return false;
	const char* fields[4];
	for (int i = 0; i < 4; i++) {
		const char* text = (const char*)sqlite3_column_text(stmt, extra + i);
		fields[i] = text ? text : "";
	}
	SearchScores scores;
	Search_Rank(request->terms, fields, sqlite3_column_int64(stmt, extra + 4), &scores);
	xstrview snippet = Search_Snippet(request->terms, fields[2], fields[3]);
	bool ok = ValueSetInt(item, "searchBaseScore", scores.base) && ValueSetInt(item, "exactPhraseScore", scores.phrase) &&
		ValueSetInt(item, "termCoverageScore", scores.coverage) && ValueSetInt(item, "cjkBigramScore", scores.bigram) &&
		ValueSetInt(item, "freshnessScore", scores.freshness) && ValueSetInt(item, "searchScore", sqlite3_column_int(stmt, extra + 5)) &&
		ValueSetText(item, "searchTerm", request->terms->normalized) &&
		ValueSetOwn(item, "searchSnippet", xrtValueString(snippet)) && ValueArrayRef(request->results, item);
	xrtValueRelease(item);
	return ok;
}

static bool Search_ReadResults(sqlite3_stmt* stmt, void* opaque)
{
	const SearchRequest* request = opaque;
	int extra = sqlite3_column_count(stmt) - 6;
	int rc;
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
		if (!Search_AppendResult(stmt, request, extra)) return false;
	return rc == SQLITE_DONE;
}

static bool Search_ReadCount(sqlite3_stmt* stmt, void* opaque)
{
	SearchRequest* request = opaque;
	if (sqlite3_step(stmt) != SQLITE_ROW) return false;
	request->count = sqlite3_column_int64(stmt, 0);
	if (request->offset >= request->count) return true;
	/* Keep the count cursor on the row to pin the same snapshot. */
	SearchPrepared* list = &request->pair->list;
	return Search_Bind(list, request) &&
		Content_RunPublicQuery(&list->query, request->req, request->session, Search_ReadResults, request);
}

static bool Search_Execute(SearchRequest* request)
{
	SearchPrepared* count = &request->pair->count;
	return Search_Bind(count, request) &&
		Content_RunPublicQuery(&count->query, request->req, request->session, Search_ReadCount, request);
}

static bool Search_QueryReply(xvalue* result, const SearchRequest* request, int page, bool tooShort)
{
	bool ok = ValueSetInt(result, "count", request->count) && ValueSetInt(result, "page", tooShort ? 1 : page) &&
		ValueSetInt(result, "pageSize", tooShort ? 0 : request->limit) && ValueSetText(result, "source", "content_search_index") &&
		ValueSetText(result, "normalizedQuery", request->terms->normalized) && ValueSetInt(result, "minQueryLength", Search.minLength) &&
		ValueSetRef(result, "data", request->results);
	if (tooShort) return ok && ValueSetBool(result, "queryTooShort", true);
	for (size_t i = 0; ok && i < SEARCH_WEIGHT_COUNT; i++)
		ok = ValueSetInt(result, SearchWeightNames[i], Search.weights[i]);
	return ok && ValueSetInt(result, "freshnessWindowDays", Search.recentDays) &&
		ValueSetInt(result, "maxResultLimit", Search.maxResults) && ValueSetInt(result, "categoryId", request->category) &&
		ValueSetBool(result, "categoryFilter", request->category > 0) && ValueSetBool(result, "cjkLooseLike", request->terms->cjk);
}

static void Search_Query(XS_RequestObject req, XS_ResponseObject resp, xvalue* session, bool admin, bool suggest)
{
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	char input[SEARCH_QUERY_CAPACITY + 1];
	int length = xsReqQueryValue(req, "q", input, sizeof(input));
	SearchTerms terms;
	if (!Search_ParseTerms(input, length > 0 ? (size_t)length : 0, &terms)) {
		Pack_Reply(resp, 200, NULL, false, "search query is too long or invalid");
		return;
	}
	if (suggest && !terms.termCount) { Pack_Reply(resp, 400, NULL, false, "query required"); return; }
	if (!terms.termCount) { Content_ReplyStandardList(req, resp, session, admin); return; }
	int page = Pack_Limit(Pack_Query(req, "page", 1), 1, INT32_MAX);
	int limit = Pack_Limit(Pack_Query(req, "limit", 20), 20, Search.maxResults);
	if (limit > Search.maxResults) limit = Search.maxResults;
	if (suggest) { page = 1; if (limit > 8) limit = 8; }
	int64 category = 0;
#ifdef XADMIN_CAP_CONTENT_CATEGORY
	category = Pack_Query(req, "categoryId", 0);
	if (category < 0) category = 0;
#endif
	terms.now = xrtNow();
	bool tooShort = strlen(terms.normalized) < (size_t)Search.minLength;
	xvalue* reply = ValueObject(), *results = ValueArray();
	SearchRequest request = {.terms = &terms, .pair = &Search.reads[admin][terms.primaryGram >= 0],
		.req = req, .session = session, .results = results, .category = category, .offset = ((int64)page - 1) * limit,
		.limit = limit, .admin = admin, .suggest = suggest};
	bool ok = reply && results;
	if (suggest) {
		SearchPrepared* list = &request.pair->list;
		ok = ok && (tooShort || (Search_Bind(list, &request) &&
			Content_RunPublicQuery(&list->query, req, session, Search_ReadResults, &request))) && ValueSetRef(reply, "data", results);
	} else ok = ok && (tooShort || Search_Execute(&request)) && Search_QueryReply(reply, &request, page, tooShort);
	xrtValueRelease(results);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, ok ? 200 : 500, reply, ok, ok ? NULL : "content search failed");
}

void Search_PublicQuery(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	Search_Query(req, resp, session, false, false);
}

void Search_AdminQuery(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	Search_Query(req, resp, session, true, false);
}

void Search_Suggest(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	Search_Query(req, resp, session, false, true);
}
