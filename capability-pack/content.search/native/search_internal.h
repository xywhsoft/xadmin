#ifndef XADMIN_NATIVE_SEARCH_INTERNAL_H
#define XADMIN_NATIVE_SEARCH_INTERNAL_H

#include "search.h"
#include "pack_http.h"

#define SEARCH_QUERY_CAPACITY 160
#define SEARCH_SCOPE_COUNT 2
#define SEARCH_QUERY_VARIANTS 2
#define SEARCH_SNIPPET_BYTES 240
#define SEARCH_DAY_US 86400000000LL
#define SEARCH_CONTEXT_TYPE "xadmin.search.terms"

enum SearchWeight {
	SEARCH_TITLE, SEARCH_EXACT_TITLE, SEARCH_PREFIX, SEARCH_KEYWORD, SEARCH_SUMMARY, SEARCH_BODY,
	SEARCH_PHRASE, SEARCH_COVERAGE, SEARCH_BIGRAM, SEARCH_FRESH, SEARCH_WEIGHT_COUNT
};

enum SearchStatement {
	SEARCH_WRITE_DOC, SEARCH_DELETE_DOC, SEARCH_DELETE_GRAMS, SEARCH_INSERT_GRAM, SEARCH_CLEAN_DOC,
	SEARCH_PRUNE, SEARCH_STATS, SEARCH_READ_DOC, SEARCH_READ_BATCH, SEARCH_STATEMENT_COUNT
};

typedef struct SearchTerms {
	char normalized[SEARCH_QUERY_CAPACITY];
	xstrview terms[SEARCH_QUERY_CAPACITY / 2];
	xstrview bigrams[SEARCH_QUERY_CAPACITY / 3];
	xstrview segments[SEARCH_QUERY_CAPACITY / 2];
	size_t termCount;
	size_t bigramCount;
	size_t segmentCount;
	int primaryGram;
	int secondaryGram;
	int64 now;
	bool cjk;
} SearchTerms;

typedef struct SearchScores {
	int base, phrase, coverage, bigram, freshness;
} SearchScores;

typedef struct SearchPrepared {
	ContentPublicQuery query;
	int context, category, primary, secondary, limit, offset;
} SearchPrepared;

typedef struct SearchQueryPair {
	SearchPrepared count;
	SearchPrepared list;
} SearchQueryPair;

extern struct SearchState {
	sqlite3* db;
	sqlite3_stmt* stmt[SEARCH_STATEMENT_COUNT];
	SearchQueryPair reads[SEARCH_SCOPE_COUNT][SEARCH_QUERY_VARIANTS];
	int weights[SEARCH_WEIGHT_COUNT];
	int recentDays;
	int minLength;
	int maxResults;
	int maxRebuild;
	xarray grams;
} Search;

extern const char* const SearchWeightNames[];
extern const char SearchWorkbench[];

static unsigned char Search_Fold(unsigned char ch)
{
	return ch >= 'A' && ch <= 'Z' ? (unsigned char)(ch + ('a' - 'A')) : ch;
}

static unsigned Search_Gram(const char* text)
{
	return (unsigned)Search_Fold(text[0]) << 16 | (unsigned)Search_Fold(text[1]) << 8 | Search_Fold(text[2]);
}

bool Search_ParseTerms(const char* input, size_t size, SearchTerms* terms);
void Search_Rank(const SearchTerms* terms, const char* const text[4], int64 updated, SearchScores* scores);
int Search_Total(const SearchScores* score);
xstrview Search_Snippet(const SearchTerms* terms, const char* summary, const char* body);
void Search_ScoreSql(sqlite3_context* context, int argc, sqlite3_value** argv);
void Search_MatchSql(sqlite3_context* context, int argc, sqlite3_value** argv);
bool Search_PrepareQueries(void);
bool Search_RebuildRows(int limit, int64 offset, bool force, int* indexed, bool* more);

#endif
