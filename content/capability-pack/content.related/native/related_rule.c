#include "related_internal.h"

typedef struct RelatedSource {
	int64 category;
	bool published;
} RelatedSource;

static bool Related_ReadSource(int64 id, RelatedSource* source, xvalue* preview)
{
	sqlite3_stmt* stmt = Related.stmt[RELATED_SOURCE];
	int rc = Pack_BindInt(stmt, 1, id) ? sqlite3_step(stmt) : SQLITE_ERROR;
	bool ok = rc == SQLITE_DONE || rc == SQLITE_ROW;
	if (rc == SQLITE_ROW) {
		source->category = sqlite3_column_int64(stmt, 1);
		source->published = sqlite3_column_int(stmt, 2) == 0 && sqlite3_column_int(stmt, 3) >= Content_PublicStatus();
		if (preview && source->published) ok = ValueSetText(preview, "sourceTitle", (const char*)sqlite3_column_text(stmt, 0));
	}
	Pack_Reset(stmt);
	return ok;
}

static bool Related_Retire(enum RelatedStatement update, enum RelatedStatement remaining, int64 id, int64 now)
{
	sqlite3_stmt* stmt = Related.stmt[update];
	if (!Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindInt(stmt, 2, now))) return false;
	stmt = Related.stmt[remaining];
	bool ok = Pack_BindInt(stmt, 1, id) && sqlite3_step(stmt) == SQLITE_DONE;
	Pack_Reset(stmt);
	return ok;
}

static bool Related_RetireSource(int64 id, int64 now)
{
	return Related_Retire(RELATED_RETIRE_SOURCE, RELATED_SOURCE_RULE, id, now);
}

#ifdef XADMIN_CAP_CONTENT_CATEGORY
typedef struct RelatedScore {
	int64 id, category, tags, topics, tagScore, topicScore, total;
} RelatedScore;

static bool Related_BindCandidates(sqlite3_stmt* stmt, int64 source, int64 category, int limit)
{
	return Pack_BindInt(stmt, 1, source) && Pack_BindInt(stmt, 2, category) && Pack_BindInt(stmt, 3, Content_PublicStatus()) &&
		Pack_BindInt(stmt, 4, limit);
}

static RelatedScore Related_Score(sqlite3_stmt* stmt, int limit, int rank)
{
	RelatedScore score = {.id = sqlite3_column_int64(stmt, 0), .category = (limit - rank) * Related.categoryWeight,
		.tags = sqlite3_column_int64(stmt, 2), .topics = sqlite3_column_int64(stmt, 3)};
	score.tagScore = score.tags * Related.tagWeight;
	score.topicScore = score.topics * Related.topicWeight;
	score.total = score.category + score.tagScore + score.topicScore;
	return score;
}

static bool Related_WriteCandidates(int64 source, int64 category, int limit, int64 now, bool reverse, int64* created)
{
	/* The candidate cursor reads manual relations. Finish it before any rule writes. */
	RelatedScore picks[RELATED_RULE_MAX];
	int count = 0;
	sqlite3_stmt* stmt = Related.stmt[reverse ? RELATED_REVERSE : RELATED_CANDIDATES];
	bool ok = Related_BindCandidates(stmt, source, category, limit);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		picks[count] = Related_Score(stmt, limit, count);
		count++;
	}
	Pack_Reset(stmt);
	stmt = Related.stmt[RELATED_STORE_RULE];
	ok = ok && rc == SQLITE_DONE;
	for (int i = 0; ok && i < count; i++) {
		const RelatedScore* pick = &picks[i];
		ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, reverse ? pick->id : source) && Pack_BindInt(stmt, 2, reverse ? source : pick->id) &&
			Pack_BindInt(stmt, 3, pick->total) && Pack_BindInt(stmt, 4, now)) && sqlite3_changes(Related.db) == 1;
	}
	if (ok) *created += count;
	return ok;
}

static bool Related_RefreshPeers(int64 source, int64 category, int64 now)
{
	int64 peers[RELATED_PEERS_MAX];
	int count = 0;
	int rc = SQLITE_ERROR;
	sqlite3_stmt* stmt = Related.stmt[RELATED_RECENT];
	bool ok = Related_BindCandidates(stmt, source, category, Related.publishLimit);
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) peers[count++] = sqlite3_column_int64(stmt, 0);
	Pack_Reset(stmt);
	ok = ok && rc == SQLITE_DONE;
	int64 created = 0;
	for (int i = 0; ok && i < count; i++)
		ok = Related_RetireSource(peers[i], now) && Related_WriteCandidates(peers[i], category, Related.ruleLimit, now, false, &created);
	return ok;
}

static bool Related_RetireIncoming(int64 id, int64 category, int64 now)
{
	sqlite3_stmt* stmt = Related.stmt[RELATED_RETIRE_DIFFERENT];
	if (!Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindInt(stmt, 2, now) && Pack_BindInt(stmt, 3, category))) return false;
	stmt = Related.stmt[RELATED_DIFFERENT_RULE];
	bool ok = Pack_BindInt(stmt, 1, id) && Pack_BindInt(stmt, 3, category) && sqlite3_step(stmt) == SQLITE_DONE;
	Pack_Reset(stmt);
	return ok;
}

static bool Related_BuildPreview(int64 source, int64 category, int limit, xvalue* candidates)
{
	sqlite3_stmt* stmt = Related.stmt[RELATED_CANDIDATES];
	bool ok = Related_BindCandidates(stmt, source, category, limit);
	int rc = SQLITE_ERROR, rank = 0;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		RelatedScore score = Related_Score(stmt, limit, rank++);
		xvalue* candidate = ValueObject();
		char reason[184];
		snprintf(reason, sizeof(reason), "same category score=%lld; shared tags=%lld score=%lld; shared topics=%lld score=%lld",
			(long long)score.category, (long long)score.tags, (long long)score.tagScore, (long long)score.topics, (long long)score.topicScore);
		ok = candidate && ValueSetInt(candidate, "rank", rank) && ValueSetInt(candidate, "relatedContentId", score.id) &&
			ValueSetText(candidate, "relatedTitle", (const char*)sqlite3_column_text(stmt, 1)) &&
			ValueSetInt(candidate, "categoryScore", score.category) && ValueSetInt(candidate, "sharedTagCount", score.tags) &&
			ValueSetInt(candidate, "tagScore", score.tagScore) && ValueSetInt(candidate, "sharedTopicCount", score.topics) &&
			ValueSetInt(candidate, "topicScore", score.topicScore) && ValueSetInt(candidate, "weight", score.total) &&
			ValueSetText(candidate, "reasonText", reason) && ValueArrayRef(candidates, candidate);
		xrtValueRelease(candidate);
	}
	Pack_Reset(stmt);
	return ok && rc == SQLITE_DONE;
}
#endif

const char* Related_BeforeWrite(sqlite3* db, const ContentMutation* mutation)
{
	if (db != Related.db) return "related database unavailable";
	Related.previouslyPublished = false;
	Related.previousCategory = 0;
#ifdef XADMIN_CAP_CONTENT_CATEGORY
	if (mutation->kind == CONTENT_SAVE_ITEM && !mutation->created) {
		RelatedSource previous = {0};
		if (!Related_ReadSource(mutation->id, &previous, NULL)) return "could not read previous recommendation scope";
		Related.previouslyPublished = previous.published;
		Related.previousCategory = previous.category;
	}
#else
	(void)mutation;
#endif
	return NULL;
}

const char* Related_AfterWrite(sqlite3* db, const ContentMutation* mutation)
{
	if (db != Related.db) return "related database unavailable";
	int64 id = mutation->id, now = xrtNow();
	if (mutation->kind == CONTENT_REMOVE_ITEM)
		return Related_Retire(RELATED_RETIRE_ITEM, RELATED_ITEM_RELATION, id, now) ? NULL : "could not retire deleted content relations";
	if (!Related_RetireSource(id, now)) return "could not retire previous related rules";
#ifdef XADMIN_CAP_CONTENT_CATEGORY
	bool published = !mutation->draft && mutation->status >= Content_PublicStatus();
	int64 category = published ? mutation->categoryId : 0;
	if ((!published || Related.previousCategory != category) && !Related_RetireIncoming(id, category, now))
		return "could not retire outdated incoming related rules";
	if (category > 0) {
		int64 created = 0;
		if (!Related_WriteCandidates(id, category, Related.ruleLimit, now, false, &created) ||
			!Related_WriteCandidates(id, category, Related.ruleLimit, now, true, &created) ||
			((!Related.previouslyPublished || Related.previousCategory != category) && !Related_RefreshPeers(id, category, now)))
			return "could not refresh related rules";
	}
#endif
	return NULL;
}

static bool Related_RuleInput(XS_RequestObject req, XS_ResponseObject resp, int64* id, int* limit)
{
	xvalue* input = Pack_Body(req, resp, Related.maxBody, "related request body is too large");
	if (!input) return false;
	/* Only an absent contentId or an explicit zero selects a batch rebuild. */
	int64 count = 0;
	*id = 0;
	bool ok = (!ValueHas(input, "contentId") || XP_Int(input, "contentId", 0, INT64_MAX, id)) &&
		(!ValueHas(input, "limit") || xrtValueGetInt(ValueGet(input, "limit"), &count));
	xrtValueRelease(input);
	if (!ok) Pack_Reply(resp, 200, NULL, false, "invalid contentId or limit");
	*limit = Pack_Limit(count, Related.ruleLimit, RELATED_RULE_MAX);
	return ok;
}

void Related_Preview(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	int64 id;
	int limit;
	if (!Related_RuleInput(req, resp, &id, &limit)) return;
	if (id <= 0) { Pack_Reply(resp, 200, NULL, false, "contentId is required"); return; }
	xvalue* result = ValueObject(), *weights = ValueObject(), *candidates = ValueArray();
	RelatedSource source = {0};
	bool ok = result && weights && candidates && Related_ReadSource(id, &source, result);
#ifdef XADMIN_CAP_CONTENT_CATEGORY
	if (ok && source.published && source.category > 0) ok = Related_BuildPreview(id, source.category, limit, candidates);
#endif
	ok = ok && ValueSetInt(result, "contentId", id) && ValueSetInt(result, "categoryId", source.published ? source.category : 0) &&
		ValueSetInt(result, "limit", limit) && Related_Weights(weights) && ValueSetRef(result, "weights", weights) &&
		ValueSetText(result, "ruleFormula", RELATED_FORMULA) && ValueSetText(result, "writeMode", "preview-only") &&
		ValueSetBool(result, "writesData", false) && ValueSetInt(result, "candidateCount", ValueCount(candidates)) &&
		ValueSetRef(result, "candidates", candidates);
	xrtValueRelease(weights);
	xrtValueRelease(candidates);
	Pack_Reply(resp, ok ? 200 : 500, result, ok, ok ? "related rule preview generated" : "could not read related candidates");
}

void Related_Rebuild(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	int64 id, sources = 0, created = 0;
	int limit;
	if (!Related_RuleInput(req, resp, &id, &limit)) return;
	int64 now = xrtNow();
	if (!Pack_Exec(Related.db, "BEGIN IMMEDIATE")) { Pack_Reply(resp, 200, NULL, false, "could not begin related rebuild"); return; }
	bool ok = true;
	if (id > 0) {
		RelatedSource source = {0};
		ok = Related_ReadSource(id, &source, NULL) && Related_RetireSource(id, now);
		sources = ok && source.published;
#ifdef XADMIN_CAP_CONTENT_CATEGORY
		if (ok && source.published && source.category > 0) ok = Related_WriteCandidates(id, source.category, limit, now, false, &created);
	} else {
		sqlite3_stmt* stmt = Related.stmt[RELATED_SOURCES];
		ok = Pack_BindInt(stmt, 1, Content_PublicStatus()) && Pack_BindInt(stmt, 2, Related.maxSources);
		int rc = SQLITE_ERROR;
		while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
			int64 current = sqlite3_column_int64(stmt, 0), category = sqlite3_column_int64(stmt, 1);
			sources++;
			ok = Related_RetireSource(current, now) && Related_WriteCandidates(current, category, limit, now, false, &created);
		}
		Pack_Reset(stmt);
		ok = ok && rc == SQLITE_DONE;
#endif
	}
	xvalue* result = ValueObject();
	ok = ok && result && ValueSetInt(result, "sources", sources) && ValueSetInt(result, "created", created) &&
		ValueSetInt(result, "maxRebuildSources", Related.maxSources);
	ok = Pack_Commit(Related.db, ok && Related_Audit(id, "related.rebuild", "rebuild related rules", req, session));
	if (!ok) { xrtValueRelease(result); result = NULL; }
	Pack_Reply(resp, 200, result, ok, ok ? "rebuilt" : "related rebuild write failed");
}
