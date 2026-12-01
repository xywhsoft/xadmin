#include "search_internal.h"

static size_t Search_CharWidth(unsigned char ch)
{
	return ch < 0x80 ? 1 : ch < 0xe0 ? 2 : ch < 0xf0 ? 3 : 4;
}

static bool Search_Cjk(const char* text, size_t width)
{
	if (width != 3) return false;
	const unsigned char* p = (const unsigned char*)text;
	unsigned point = ((p[0] & 15u) << 12) | ((p[1] & 63u) << 6) | (p[2] & 63u);
	return point >= 0x4e00 && point <= 0x9fff;
}

static bool Search_Delimiter(const char* text, size_t width)
{
	const unsigned char* p = (const unsigned char*)text;
	if (width == 1) return strchr(" \t\r\n,;|/\\+-()[]", p[0]) != NULL;
	if (width != 3) return false;
	if (p[0] == 0xe3 && p[1] == 0x80) return p[2] == 0x80 || p[2] == 0x81 || p[2] == 0x90 || p[2] == 0x91;
	return p[0] == 0xef && p[1] == 0xbc && (p[2] == 0x88 || p[2] == 0x89 || p[2] == 0x8c ||
		p[2] == 0x9b || p[2] == 0xbb || p[2] == 0xbd);
}

static size_t Search_Normalize(const char* input, size_t size, char* output)
{
	size_t length = 0;
	bool separator = false;
	for (size_t i = 0; i < size;) {
		size_t width = Search_CharWidth((unsigned char)input[i]);
		if (Search_Delimiter(input + i, width)) separator = length > 0;
		else {
			if (separator) output[length++] = ' ';
			memcpy(output + length, input + i, width);
			length += width;
			separator = false;
		}
		i += width;
	}
	output[length] = '\0';
	return length;
}

static void Search_Anchor(SearchTerms* terms, const char* literal, size_t size, size_t* longest)
{
	terms->segments[terms->segmentCount++] = xrtStrViewN(literal, size);
	if (size < 3) return;
	int last = (int)Search_Gram(literal + size - 3);
	int first = (int)Search_Gram(literal);
	if (size >= *longest && last != terms->primaryGram) {
		terms->secondaryGram = first != last ? first : terms->primaryGram;
		terms->primaryGram = last;
		*longest = size;
	} else if (terms->secondaryGram < 0 || terms->secondaryGram == terms->primaryGram) {
		if (first != terms->primaryGram) terms->secondaryGram = first;
	}
}

bool Search_ParseTerms(const char* input, size_t size, SearchTerms* terms)
{
	if (size >= SEARCH_QUERY_CAPACITY || (size && (memchr(input, 0, size) || !xrtUtf8Valid(xrtStrViewN(input, size), NULL)))) return false;
	memset(terms, 0, sizeof(*terms));
	terms->primaryGram = terms->secondaryGram = -1;
	size_t length = Search_Normalize(input, size, terms->normalized);
	if (!length) return true;
	size_t term = 0, run = 0, longest = 0;
	bool priorCjk = false;
	const char* text = terms->normalized;
	for (size_t i = 0; i < length;) {
		size_t width = Search_CharWidth((unsigned char)text[i]);
		bool cjk = Search_Cjk(text + i, width);
		terms->cjk |= cjk;
		if (text[i] == ' ' || (cjk && priorCjk)) {
			Search_Anchor(terms, text + run, i - run, &longest);
			run = i + (text[i] == ' ');
		}
		if (text[i] == ' ') {
			terms->terms[terms->termCount++] = xrtStrViewN(text + term, i - term);
			term = i + 1;
		} else if (cjk && priorCjk) terms->bigrams[terms->bigramCount++] = xrtStrViewN(text + i - 3, 6);
		priorCjk = cjk;
		i += width;
	}
	Search_Anchor(terms, text + run, length - run, &longest);
	terms->terms[terms->termCount++] = xrtStrViewN(text + term, length - term);
	if (terms->secondaryGram < 0) terms->secondaryGram = terms->primaryGram;
	return true;
}

static bool Search_EqualFolded(const char* left, const char* right, size_t size)
{
	for (size_t i = 0; i < size; i++)
		if (Search_Fold(left[i]) != Search_Fold(right[i])) return false;
	return true;
}

static const char* Search_Find(xstrview text, xstrview needle)
{
	if (!needle.Size || needle.Size > text.Size) return NULL;
	unsigned char first = Search_Fold(needle.Data[0]);
	unsigned char alternate = first >= 'a' && first <= 'z' ? first - ('a' - 'A') : first;
	for (size_t i = 0; i <= text.Size - needle.Size; i++)
		if (((unsigned char)text.Data[i] == first || (unsigned char)text.Data[i] == alternate) &&
			Search_EqualFolded(text.Data + i + 1, needle.Data + 1, needle.Size - 1))
			return text.Data + i;
	return NULL;
}

/* Every gap is unrestricted. Taking the earliest occurrence of each literal
 * leaves the largest possible suffix and avoids wildcard backtracking. */
static bool Search_Matches(const SearchTerms* terms, xstrview field)
{
	for (size_t i = 0; i < terms->segmentCount; i++) {
		xstrview literal = terms->segments[i];
		const char* hit = Search_Find(field, literal);
		if (!hit) return false;
		size_t used = (size_t)(hit - field.Data) + literal.Size;
		field = xrtStrViewN(field.Data + used, field.Size - used);
	}
	return true;
}

static int Search_Coverage(const xstrview* needles, size_t count, const xstrview fields[4])
{
	int found = 0;
	for (size_t i = 0; i < count && found < 32; i++) {
		for (int j = 0; j < 4; j++) {
			if (Search_Find(fields[j], needles[i])) { found++; break; }
		}
	}
	return found;
}

void Search_Rank(const SearchTerms* terms, const char* const text[4], int64 updated, SearchScores* score)
{
	const int* weights = Search.weights;
	xstrview fields[4] = {xrtStrView(text[0]), xrtStrView(text[1]), xrtStrView(text[2]), xrtStrView(text[3])};
	xstrview normalized = xrtStrView(terms->normalized);
	*score = (SearchScores){0};
	if (fields[0].Size == normalized.Size && Search_EqualFolded(fields[0].Data, normalized.Data, normalized.Size))
		score->base += weights[SEARCH_EXACT_TITLE];
	xstrview prefix = terms->terms[0];
	if (weights[SEARCH_PREFIX] && fields[0].Size >= prefix.Size && Search_EqualFolded(fields[0].Data, prefix.Data, prefix.Size))
		score->base += weights[SEARCH_PREFIX];
	static const enum SearchWeight parts[] = {SEARCH_TITLE, SEARCH_KEYWORD, SEARCH_SUMMARY, SEARCH_BODY};
	for (int i = 0; i < 4; i++) {
		if (weights[parts[i]] && Search_Matches(terms, fields[i])) score->base += weights[parts[i]];
		if (!score->phrase && weights[SEARCH_PHRASE] && Search_Find(fields[i], normalized))
			score->phrase = (i == 0 ? 2 : 1) * weights[SEARCH_PHRASE];
	}
	if (weights[SEARCH_COVERAGE])
		score->coverage = weights[SEARCH_COVERAGE] * Search_Coverage(terms->terms, terms->termCount, fields);
	if (weights[SEARCH_BIGRAM])
		score->bigram = weights[SEARCH_BIGRAM] * Search_Coverage(terms->bigrams, terms->bigramCount, fields);
	if (weights[SEARCH_FRESH] && updated > 0) {
		int64 days = updated >= terms->now ? 0 : (terms->now - updated) / SEARCH_DAY_US;
		if (days < Search.recentDays) score->freshness = (int)((Search.recentDays - days) * weights[SEARCH_FRESH] / Search.recentDays);
	}
}

int Search_Total(const SearchScores* score)
{
	return score->base + score->phrase + score->coverage + score->bigram + score->freshness;
}

xstrview Search_Snippet(const SearchTerms* terms, const char* summary, const char* body)
{
	xstrview text = xrtStrView(summary);
	for (size_t i = 0; i < terms->termCount; i++) {
		if (!Search_Find(text, terms->terms[i])) { text = xrtStrView(body); break; }
	}
	if (text.Size <= SEARCH_SNIPPET_BYTES) return text;
	const char* match = Search_Find(text, xrtStrView(terms->normalized));
	for (size_t i = 0; !match && i < terms->termCount; i++) match = Search_Find(text, terms->terms[i]);
	size_t offset = match ? (size_t)(match - text.Data) : 0;
	size_t start = offset > 80 ? offset - 80 : 0;
	if (start > text.Size - SEARCH_SNIPPET_BYTES) start = text.Size - SEARCH_SNIPPET_BYTES;
	while ((text.Data[start] & 0xc0) == 0x80) start++;
	size_t end = start + SEARCH_SNIPPET_BYTES;
	if (end > text.Size) end = text.Size;
	while (end < text.Size && (text.Data[end] & 0xc0) == 0x80) end--;
	return xrtStrViewN(text.Data + start, end - start);
}

void Search_ScoreSql(sqlite3_context* context, int argc, sqlite3_value** argv)
{
	(void)argc;
	const SearchTerms* terms = sqlite3_value_pointer(argv[0], SEARCH_CONTEXT_TYPE);
	if (!terms) { sqlite3_result_error(context, "search arguments unavailable", -1); return; }
	const char* fields[4];
	for (int i = 0; i < 4; i++) {
		const char* text = (const char*)sqlite3_value_text(argv[i + 1]);
		fields[i] = text ? text : "";
	}
	SearchScores score;
	Search_Rank(terms, fields, sqlite3_value_int64(argv[5]), &score);
	sqlite3_result_int(context, Search_Total(&score));
}

void Search_MatchSql(sqlite3_context* context, int argc, sqlite3_value** argv)
{
	const SearchTerms* terms = sqlite3_value_pointer(argv[0], SEARCH_CONTEXT_TYPE);
	if (!terms) { sqlite3_result_error(context, "search arguments unavailable", -1); return; }
	for (int i = 1; i < argc; i++) {
		const char* text = (const char*)sqlite3_value_text(argv[i]);
		int bytes = sqlite3_value_bytes(argv[i]);
		if (text && bytes > 0 && Search_Matches(terms, xrtStrViewN(text, (size_t)bytes))) {
			sqlite3_result_int(context, 1);
			return;
		}
	}
	sqlite3_result_int(context, 0);
}
