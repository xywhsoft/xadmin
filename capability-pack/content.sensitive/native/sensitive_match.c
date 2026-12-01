#include "sensitive_internal.h"
#include <stdlib.h>

/* Sparse Aho–Corasick transitions. The root has a direct byte table. Suffix
 * links point to the next terminal node, so no rule lists are copied. */
typedef struct SensitiveNode {
	uint32 edge;
	uint32 fail;
	uint32 suffix;
	uint32 rule;
	uint32 visited;
} SensitiveNode;

typedef struct SensitiveEdge {
	uint32 next;
	uint32 target;
	unsigned char byte;
} SensitiveEdge;

const char* const SensitiveModeNames[] = {"substring", "asciiWord", "cjkLoose"};

size_t Sensitive_SkipLoose(xstrview text, size_t offset)
{
	const unsigned char* p = (const unsigned char*)text.Data + offset;
	unsigned char ch = *p;
	if (ch <= 32 || (ch < 127 && strchr(",.;:!?-_/\\|\"'()[]{}", ch))) return 1;
	if (text.Size - offset < 3) return 0;
	if (ch == 0xe2 && ((p[1] == 0x80 && ((p[2] >= 0x8b && p[2] <= 0x8f) || (p[2] >= 0xa8 && p[2] <= 0xaf))) ||
		(p[1] == 0x81 && p[2] == 0xa0))) return 3;
	if (ch == 0xe3 && p[1] == 0x80 && p[2] >= 0x80 && p[2] <= 0xbf) return 3;
	if (ch == 0xef && ((p[1] == 0xbb && p[2] == 0xbf) || ((p[1] == 0xbc || p[1] == 0xbd) && p[2] >= 0x80))) return 3;
	return 0;
}

static uint32 Sensitive_Child(const SensitiveEdge* edges, uint32 first, unsigned char byte)
{
	for (uint32 i = first; i; i = edges[i].next)
		if (edges[i].byte == byte) return edges[i].target;
	return 0;
}

static uint32 Sensitive_Transition(const SensitiveDictionary* dictionary, uint32 state, unsigned char byte)
{
	if (!state) return dictionary->root[byte];
	const SensitiveNode* nodes = (const SensitiveNode*)dictionary->nodes.Data;
	return Sensitive_Child((const SensitiveEdge*)dictionary->edges.Data, nodes[state].edge, byte);
}

static uint32 Sensitive_AddTransition(SensitiveDictionary* dictionary, uint32 state, unsigned char byte)
{
	uint32 target = Sensitive_Transition(dictionary, state, byte);
	if (target) return target;
	if (dictionary->nodes.Count >= UINT32_MAX || dictionary->edges.Count >= UINT32_MAX) return 0;
	target = (uint32)dictionary->nodes.Count;
	if (!xrtArrayPush(&dictionary->nodes, &(SensitiveNode){0})) return 0;
	SensitiveNode* node = xrtArrayGet(&dictionary->nodes, state);
	SensitiveEdge edge = {.next = node->edge, .target = target, .byte = byte};
	uint32 index = (uint32)dictionary->edges.Count;
	if (!xrtArrayPush(&dictionary->edges, &edge)) return 0;
	node->edge = index;
	if (!state) dictionary->root[byte] = target;
	return target;
}

static bool Sensitive_AddRule(SensitiveDictionary* dictionary, sqlite3_stmt* stmt)
{
	const char* word = (const char*)sqlite3_column_text(stmt, 1);
	const char* replacement = (const char*)sqlite3_column_text(stmt, 3);
	xstrview text = xrtStrView(word);
	unsigned scope = Sensitive_Scope((const char*)sqlite3_column_text(stmt, 4));
	if (!scope || !text.Size || strspn(word, " \t\r\n") == text.Size) return true;
	uint32 state = 0, length = 0;
	for (size_t i = 0; i < text.Size;) {
		size_t skip = Sensitive.mode == SENSITIVE_CJK_LOOSE ? Sensitive_SkipLoose(text, i) : 0;
		if (skip) { i += skip; continue; }
		state = Sensitive_AddTransition(dictionary, state, (unsigned char)text.Data[i++]);
		if (!state) return false;
		length++;
	}
	if (!length) return true;
	if (dictionary->rules.Count >= UINT32_MAX) return false;
	SensitiveNode* node = xrtArrayGet(&dictionary->nodes, state);
	SensitiveRule rule = {.id = sqlite3_column_int64(stmt, 0), .level = sqlite3_column_int64(stmt, 2),
		.word = xrtStrDup(word), .replacement = xrtStrDup(replacement ? replacement : ""),
		.length = length, .next = node->rule, .scope = scope};
	if (rule.word && rule.replacement && xrtArrayPush(&dictionary->rules, &rule)) {
		node->rule = (uint32)dictionary->rules.Count - 1;
		return true;
	}
	xrtFree(rule.word);
	xrtFree(rule.replacement);
	return false;
}

static bool Sensitive_LinkFailures(SensitiveDictionary* dictionary)
{
	size_t count = dictionary->nodes.Count;
	uint32* queue = xrtCalloc(count, sizeof(*queue));
	if (!queue) return false;
	size_t head = 0, tail = 1;
	while (head < tail) {
		uint32 parent = queue[head++];
		const SensitiveNode* node = xrtArrayGet(&dictionary->nodes, parent);
		for (uint32 i = node->edge; i;) {
			const SensitiveEdge* edge = xrtArrayGet(&dictionary->edges, i);
			SensitiveNode* child = xrtArrayGet(&dictionary->nodes, edge->target);
			if (parent) {
				uint32 back = node->fail, next = Sensitive_Transition(dictionary, back, edge->byte);
				while (back && !next) {
					back = ((SensitiveNode*)xrtArrayGet(&dictionary->nodes, back))->fail;
					next = Sensitive_Transition(dictionary, back, edge->byte);
				}
				child->fail = next;
				const SensitiveNode* failed = xrtArrayGet(&dictionary->nodes, next);
				child->suffix = failed->rule ? next : failed->suffix;
			}
			queue[tail++] = edge->target;
			i = edge->next;
		}
	}
	xrtFree(queue);
	return true;
}

SensitiveDictionary* Sensitive_BuildDictionary(void)
{
	SensitiveDictionary* dictionary = xrtCalloc(1, sizeof(*dictionary));
	if (!dictionary) return NULL;
	bool ok = xrtArrayInit(&dictionary->rules, sizeof(SensitiveRule)) && xrtArrayInit(&dictionary->nodes, sizeof(SensitiveNode)) &&
		xrtArrayInit(&dictionary->edges, sizeof(SensitiveEdge)) && xrtArrayPush(&dictionary->rules, &(SensitiveRule){0}) &&
		xrtArrayPush(&dictionary->nodes, &(SensitiveNode){0}) && xrtArrayPush(&dictionary->edges, &(SensitiveEdge){0});
	sqlite3_stmt* stmt = Sensitive.stmt[SENSITIVE_RULES];
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) ok = Sensitive_AddRule(dictionary, stmt);
	Pack_Reset(stmt);
	if (ok && rc == SQLITE_DONE && Sensitive_LinkFailures(dictionary)) return dictionary;
	Sensitive_FreeDictionary(dictionary);
	return NULL;
}

void Sensitive_FreeDictionary(SensitiveDictionary* dictionary)
{
	if (!dictionary) return;
	for (size_t i = 1; i < dictionary->rules.Count; i++) {
		SensitiveRule* rule = xrtArrayGet(&dictionary->rules, i);
		xrtFree(rule->replacement);
		xrtFree(rule->word);
	}
	xrtArrayUnit(&dictionary->edges);
	xrtArrayUnit(&dictionary->nodes);
	xrtArrayUnit(&dictionary->rules);
	xrtFree(dictionary);
}

static bool Sensitive_Asciiletter(unsigned char ch)
{
	return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
}

typedef void (*SensitiveMatch)(SensitiveRule*, uint32, size_t, void*);

static xstrview Sensitive_NormalizeLoose(xstrview input, char* buffer, uint32* positions)
{
	size_t length = 0;
	for (size_t i = 0; i < input.Size;) {
		size_t skip = Sensitive_SkipLoose(input, i);
		if (skip) { i += skip; continue; }
		if (positions) positions[length] = (uint32)i;
		buffer[length++] = input.Data[i++];
	}
	return xrtStrViewN(buffer, length);
}

static void Sensitive_Walk(xstrview text, unsigned scope, bool distinct, SensitiveMatch match, void* data)
{
	SensitiveDictionary* dictionary = Sensitive.dictionary;
	SensitiveNode* nodes = (SensitiveNode*)dictionary->nodes.Data;
	const SensitiveEdge* edges = (const SensitiveEdge*)dictionary->edges.Data;
	SensitiveRule* rules = (SensitiveRule*)dictionary->rules.Data;
	uint32 state = 0;
	bool ascii = Sensitive.mode == SENSITIVE_ASCII_WORD;
	uint32 visit = distinct && !ascii ? dictionary->epoch : 0;
	for (size_t i = 0; i < text.Size; i++) {
		unsigned char byte = (unsigned char)text.Data[i];
		uint32 next = 0;
		while (state) {
			for (uint32 edge = nodes[state].edge; edge; edge = edges[edge].next) {
				if (edges[edge].byte == byte) { next = edges[edge].target; break; }
			}
			if (next) break;
			state = nodes[state].fail;
		}
		state = next ? next : dictionary->root[byte];
		if (!state) continue;
		for (uint32 terminal = nodes[state].rule ? state : nodes[state].suffix; terminal;) {
			if (ascii && i + 1 < text.Size && Sensitive_Asciiletter((unsigned char)text.Data[i + 1])) break;
			SensitiveNode* node = &nodes[terminal];
			/* For matching without word boundaries, the entire terminal suffix
			 * chain only has to be inspected once per field. */
			if (visit) {
				if (node->visited == visit) break;
				node->visited = visit;
			}
			for (uint32 r = node->rule; r;) {
				SensitiveRule* rule = &rules[r];
				size_t start = i + 1 - rule->length;
				if ((rule->scope & scope) && (!ascii || !start || !Sensitive_Asciiletter((unsigned char)text.Data[start - 1])))
					match(rule, r, start, data);
				r = rule->next;
			}
			terminal = node->suffix;
		}
	}
}

static uint32 Sensitive_NextEpoch(void)
{
	SensitiveDictionary* dictionary = Sensitive.dictionary;
	if (++dictionary->epoch) return dictionary->epoch;
	for (size_t i = 1; i < dictionary->rules.Count; i++)
		((SensitiveRule*)xrtArrayGet(&dictionary->rules, i))->seen = 0;
	for (size_t i = 1; i < dictionary->nodes.Count; i++)
		((SensitiveNode*)xrtArrayGet(&dictionary->nodes, i))->visited = 0;
	return ++dictionary->epoch;
}

static bool Sensitive_FieldText(const xvalue* input, uint32 field, xstrview* text, char** owned)
{
	const char* name = *(const char**)xrtArrayGet(&Sensitive.fields, field);
	const xvalue* value = ValueGet(input, name);
	*text = (xstrview){0};
	*owned = NULL;
	if (!value || xrtValueGetString(value, text)) return true;
	switch (xrtValueType(value)) {
	case XVALUE_NULL: return true;
	case XVALUE_BOOL: *text = xrtStrView(ValueBoolOf(value) ? "true" : "false"); return true;
	case XVALUE_INT: *owned = xrtFormat("%lld", (long long)ValueIntOf(value)); break;
	case XVALUE_FLOAT: *owned = xrtFormat("%g", ValueFloatOf(value)); break;
	default: *owned = xrtJsonStringify(value, false, NULL); break;
	}
	if (!*owned) return false;
	*text = xrtStrView(*owned);
	return true;
}

static int Sensitive_HitOrder(const void* left, const void* right)
{
	const SensitiveHit* a = left, *b = right;
	if (a->rule != b->rule) return a->rule < b->rule ? -1 : 1;
	return a->field < b->field ? -1 : a->field > b->field;
}

/* Keep the highest-priority distinct hits independent of traversal order. */
static void Sensitive_KeepHit(SensitiveHit hit)
{
	size_t size = Sensitive.hitCount;
	SensitiveHit* heap = Sensitive.hits;
	if (size < (size_t)Sensitive.maxHits) {
		size_t i = Sensitive.hitCount++;
		while (i && Sensitive_HitOrder(&hit, &heap[(i - 1) / 2]) > 0) {
			heap[i] = heap[(i - 1) / 2];
			i = (i - 1) / 2;
		}
		heap[i] = hit;
	} else if (Sensitive_HitOrder(&hit, &heap[0]) < 0) {
		size_t i = 0;
		while (i * 2 + 1 < size) {
			size_t child = i * 2 + 1;
			if (child + 1 < size && Sensitive_HitOrder(&heap[child], &heap[child + 1]) < 0) child++;
			if (Sensitive_HitOrder(&hit, &heap[child]) >= 0) break;
			heap[i] = heap[child];
			i = child;
		}
		heap[i] = hit;
	}
}

static void Sensitive_Capture(SensitiveRule* rule, uint32 index, size_t start, void* data)
{
	(void)start;
	uint32 epoch = Sensitive.dictionary->epoch;
	if (rule->seen == epoch) return;
	rule->seen = epoch;
	Sensitive_KeepHit((SensitiveHit){index, *(uint32*)data});
}

static bool Sensitive_ScanLoose(xstrview text, unsigned scope, uint32 field)
{
	char small[4096];
	char* buffer = text.Size <= sizeof(small) ? small : xrtMalloc(text.Size);
	if (!buffer) return false;
	Sensitive_Walk(Sensitive_NormalizeLoose(text, buffer, NULL), scope, true, Sensitive_Capture, &field);
	if (buffer != small) xrtFree(buffer);
	return true;
}

bool Sensitive_Scan(const xvalue* input, unsigned scope)
{
	Sensitive.hitCount = 0;
	if (Sensitive.dictionary->rules.Count <= 1) return true;
	for (uint32 field = 0; field < Sensitive.fields.Count; field++) {
		xstrview text;
		char* owned;
		if (!Sensitive_FieldText(input, field, &text, &owned)) return false;
		bool ok = true;
		if (text.Size) {
			Sensitive_NextEpoch();
			if (Sensitive.mode == SENSITIVE_CJK_LOOSE) ok = Sensitive_ScanLoose(text, scope, field);
			else Sensitive_Walk(text, scope, true, Sensitive_Capture, &field);
		}
		xrtFree(owned);
		if (!ok) return false;
	}
	if (Sensitive.hitCount > 1) qsort(Sensitive.hits, Sensitive.hitCount, sizeof(*Sensitive.hits), Sensitive_HitOrder);
	return true;
}

static void Sensitive_ChooseSpan(SensitiveRule* rule, uint32 index, size_t start, void* data)
{
	uint32* spans = data;
	if (rule->seen == Sensitive.dictionary->epoch && (!spans[start] || index < spans[start])) spans[start] = index;
}

static bool Sensitive_Substitute(xvalue* input, uint32 field, unsigned scope)
{
	xstrview text;
	char* owned;
	if (!Sensitive_FieldText(input, field, &text, &owned)) return false;
	if (!text.Size || text.Size > UINT32_MAX) { xrtFree(owned); return !text.Size; }
	uint32* spans = xrtCalloc(text.Size, sizeof(*spans));
	bool loose = Sensitive.mode == SENSITIVE_CJK_LOOSE;
	uint32* positions = loose ? xrtCalloc(text.Size, sizeof(*positions)) : NULL;
	char* normalized = loose ? xrtMalloc(text.Size) : NULL;
	xstrbuf output = {0};
	bool ok = spans && (!loose || (positions && normalized));
	xstrview matched = ok && loose ? Sensitive_NormalizeLoose(text, normalized, positions) : text;
	if (ok) Sensitive_Walk(matched, scope, false, Sensitive_ChooseSpan, spans);
	size_t cursor = 0, budget = text.Size > 1048576 ? text.Size : 1048576;
	for (size_t i = 0; ok && i < matched.Size;) {
		if (!spans[i]) { i++; continue; }
		const SensitiveRule* rule = xrtArrayGet(&Sensitive.dictionary->rules, spans[i]);
		size_t start = positions ? positions[i] : i;
		size_t end = positions ? (size_t)positions[i + rule->length - 1] + 1 : i + rule->length;
		const char* replacement = rule->replacement[strspn(rule->replacement, " \t\r\n")] ? rule->replacement : Sensitive.defaultReplacement;
		size_t length = strlen(replacement);
		ok = start - cursor <= budget - output.Size && length <= budget - output.Size - (start - cursor) &&
			xrtStrBufAppend(&output, xrtStrViewN(text.Data + cursor, start - cursor)) &&
			xrtStrBufAppend(&output, xrtStrViewN(replacement, length));
		cursor = end;
		i += rule->length;
	}
	if (ok && cursor) {
		const char* name = *(const char**)xrtArrayGet(&Sensitive.fields, field);
		ok = text.Size - cursor <= budget - output.Size &&
			xrtStrBufAppend(&output, xrtStrViewN(text.Data + cursor, text.Size - cursor)) &&
			ValueSetOwn(input, name, xrtValueString(xrtStrViewN(output.Data, output.Size)));
	}
	xrtStrBufFree(&output);
	xrtFree(normalized);
	xrtFree(positions);
	xrtFree(spans);
	xrtFree(owned);
	return ok;
}

bool Sensitive_ReplaceFields(xvalue* edited, unsigned scope)
{
	for (uint32 field = 0; field < Sensitive.fields.Count; field++) {
		uint32 epoch = Sensitive_NextEpoch();
		bool found = false;
		for (size_t i = 0; i < Sensitive.hitCount; i++) {
			SensitiveHit hit = Sensitive.hits[i];
			if (hit.field != field) continue;
			((SensitiveRule*)xrtArrayGet(&Sensitive.dictionary->rules, hit.rule))->seen = epoch;
			found = true;
		}
		if (found && !Sensitive_Substitute(edited, field, scope)) return false;
	}
	return true;
}
