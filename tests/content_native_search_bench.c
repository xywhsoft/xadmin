/* Appended to search_query.c in the disposable plugin. */
#define BENCH_FROM " FROM content_search_gram g CROSS JOIN content_search_index idx ON idx.content_id=g.content_id " \
	"CROSS JOIN content_item ON content_item.id=g.content_id"
#define BENCH_SCOPE " WHERE content_item.delete_time=0 AND content_item.is_draft=0 AND content_item.status>=1" \
	" AND idx.postings_dirty=0 AND idx.status>=1"
#define BENCH_KEYWORDS "coalesce(idx.public_keywords,idx.keywords)"
#define BENCH_SUMMARY "coalesce(idx.public_summary,idx.summary)"
#define BENCH_BODY "coalesce(idx.public_body,idx.body)"
#define BENCH_FILTER(a,b,q) " AND g.gram=" a " AND (" b "=" a " OR EXISTS(SELECT 1 FROM content_search_gram g2 " \
	"WHERE g2.gram=" b " AND g2.content_id=g.content_id AND g2.is_public=1)) AND g.is_public=1 " \
	"AND content_search_matches(" q ",idx.title," BENCH_KEYWORDS "," BENCH_SUMMARY "," BENCH_BODY ")"

typedef struct SearchBenchPlan {
	sqlite3_stmt* count;
	sqlite3_stmt* page;
} SearchBenchPlan;

static SearchBenchPlan SearchBench_Prepare(void)
{
	static const char count[] = "SELECT count(*)" BENCH_FROM BENCH_SCOPE BENCH_FILTER("?1", "?2", "?3");
	static const char page[] =
		"WITH selected AS MATERIALIZED(SELECT content_item.id,content_item.update_time AS updated,"
		"content_search_weighted_score(?1,idx.title," BENCH_KEYWORDS "," BENCH_SUMMARY "," BENCH_BODY ",content_item.update_time) AS score"
		BENCH_FROM BENCH_SCOPE BENCH_FILTER("?2", "?3", "?1")
		" ORDER BY score DESC,updated DESC,content_item.id DESC LIMIT ?4 OFFSET ?5) "
		"SELECT content_item.id,content_item.title,content_item.status,content_item.is_draft,content_item.create_time,"
		"content_item.update_time,content_item.category_id,content_item.publish_time,idx.title,"
		BENCH_KEYWORDS "," BENCH_SUMMARY "," BENCH_BODY ",selected.updated,selected.score "
		"FROM selected JOIN content_item ON content_item.id=selected.id JOIN content_search_index idx ON idx.content_id=content_item.id "
		"ORDER BY selected.score DESC,selected.updated DESC,selected.id DESC";
	return (SearchBenchPlan){XP_SQL(Search.db, count), XP_SQL(Search.db, page)};
}

static bool SearchBench_Manual(const SearchBenchPlan* plan, SearchRequest* request)
{
	SearchTerms* term = request->terms;
	sqlite3_stmt* stmt = plan->count;
	bool ok = sqlite3_bind_int(stmt, 1, term->primaryGram) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 2, term->secondaryGram) == SQLITE_OK &&
		sqlite3_bind_pointer(stmt, 3, term, SEARCH_CONTEXT_TYPE, NULL) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW;
	if (ok) {
		request->count = sqlite3_column_int64(stmt, 0);
		sqlite3_stmt* page = plan->page;
		ok = sqlite3_bind_pointer(page, 1, term, SEARCH_CONTEXT_TYPE, NULL) == SQLITE_OK &&
			sqlite3_bind_int(page, 2, term->primaryGram) == SQLITE_OK && sqlite3_bind_int(page, 3, term->secondaryGram) == SQLITE_OK &&
			sqlite3_bind_int(page, 4, request->limit) == SQLITE_OK && sqlite3_bind_int64(page, 5, request->offset) == SQLITE_OK &&
			Search_ReadResults(page, request);
		Pack_Reset(page);
	}
	Pack_Reset(stmt);
	return ok;
}

static int SearchBench_Status(SearchBenchPlan plan, int status, bool reset)
{
	return sqlite3_stmt_status(plan.count, status, reset) + sqlite3_stmt_status(plan.page, status, reset);
}

void SearchBench_Query(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	SearchBenchPlan manual = SearchBench_Prepare();
	SearchQueryPair* indexed = &Search.reads[0][1], *scan = &Search.reads[0][0];
	SearchBenchPlan plans[] = {{indexed->count.query.statement, indexed->list.query.statement}, manual,
		{scan->count.query.statement, scan->list.query.statement}};
	SearchTerms terms;
	bool ok = manual.count && manual.page && Search_ParseTerms("quartz interleave", 17, &terms) && terms.primaryGram >= 0;
	terms.now = XAdmin_UnixNowUs();
	xvalue* expected = ValueArray();
	SearchRequest query = {.terms = &terms, .pair = indexed, .results = expected, .limit = 3};
	ok = ok && expected && Search_Execute(&query) && query.count == 5 && ValueCount(expected) == 3;
	for (int mode = 1; ok && mode < 3; mode++) {
		xvalue* rows = ValueArray();
		query.results = rows;
		query.pair = scan;
		ok = rows && (mode == 1 ? SearchBench_Manual(&manual, &query) : Search_Execute(&query)) &&
			query.count == 5 && xrtValueEqual(rows, expected);
		xrtValueRelease(rows);
	}
	xrtValueRelease(expected);
	const int rounds[] = {240, 240, 4};
	int64 elapsed[3] = {0};
	int steps[3] = {0}, scans[3] = {0}, sorts[3] = {0}, reprepares = 0;
	int first = (int)(Pack_Query(req, "sample", 0) & 1);
	for (int pass = 0; ok && pass < 3; pass++) {
		int mode = pass == 2 ? 2 : (first + pass) & 1;
		SearchBenchPlan plan = plans[mode];
		SearchBench_Status(plan, SQLITE_STMTSTATUS_VM_STEP, true);
		SearchBench_Status(plan, SQLITE_STMTSTATUS_FULLSCAN_STEP, true);
		SearchBench_Status(plan, SQLITE_STMTSTATUS_SORT, true);
		SearchBench_Status(plan, SQLITE_STMTSTATUS_REPREPARE, true);
		query.pair = mode == 2 ? scan : indexed;
		uint64 start = XAdmin_MonotonicUs();
		for (int i = 0; ok && i < rounds[mode]; i++) {
			query.results = ValueArray();
			ok = query.results && (mode == 1 ? SearchBench_Manual(&manual, &query) : Search_Execute(&query)) &&
				query.count == 5 && ValueCount(query.results) == 3;
			xrtValueRelease(query.results);
		}
		elapsed[mode] = (int64)(XAdmin_MonotonicUs() - start);
		steps[mode] = SearchBench_Status(plan, SQLITE_STMTSTATUS_VM_STEP, false);
		scans[mode] = SearchBench_Status(plan, SQLITE_STMTSTATUS_FULLSCAN_STEP, false);
		sorts[mode] = SearchBench_Status(plan, SQLITE_STMTSTATUS_SORT, false);
		reprepares += SearchBench_Status(plan, SQLITE_STMTSTATUS_REPREPARE, false);
	}
	sqlite3_finalize(manual.count);
	sqlite3_finalize(manual.page);
	xvalue* reply = ValueObject();
	ok = reply && ValueSetInt(reply, "queryCount", rounds[0]) && ValueSetInt(reply, "fallbackCount", rounds[2]) &&
		ValueSetInt(reply, "generatedUs", elapsed[0]) && ValueSetInt(reply, "handwrittenUs", elapsed[1]) &&
		ValueSetInt(reply, "fallbackUs", elapsed[2]) && ValueSetInt(reply, "vmSteps", steps[0]) &&
		ValueSetInt(reply, "handwrittenVmSteps", steps[1]) && ValueSetInt(reply, "fallbackVmSteps", steps[2]) &&
		ValueSetInt(reply, "scanSteps", scans[0]) && ValueSetInt(reply, "handwrittenScanSteps", scans[1]) &&
		ValueSetInt(reply, "fallbackScanSteps", scans[2]) && ValueSetInt(reply, "sorts", sorts[0]) &&
		ValueSetInt(reply, "handwrittenSorts", sorts[1]) && ValueSetInt(reply, "reprepares", reprepares) &&
		ok && steps[0] == steps[1] && (int64)steps[2] * rounds[0] > 10LL * steps[0] * rounds[2] &&
		scans[0] == scans[1] && sorts[0] == sorts[1] && !reprepares;
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : "search outputs or candidate plans differ");
}
