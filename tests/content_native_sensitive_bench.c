/* Appended to sensitive_match.c in the disposable plugin. The handwritten
 * scanner takes the same packed dictionary and emits the same ranked hits. */
static bool SensitiveBench_Manual(const xvalue* input)
{
	xstrview text;
	if (!xrtValueGetString(ValueGet(input, "title"), &text)) return false;
	SensitiveDictionary* dictionary = Sensitive.dictionary;
	SensitiveNode* nodes = (SensitiveNode*)dictionary->nodes.Data;
	const SensitiveEdge* edges = (const SensitiveEdge*)dictionary->edges.Data;
	SensitiveRule* rules = (SensitiveRule*)dictionary->rules.Data;
	uint32 epoch = Sensitive_NextEpoch(), state = 0;
	Sensitive.hitCount = 0;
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
		uint32 terminal = nodes[state].rule ? state : nodes[state].suffix;
		while (terminal && nodes[terminal].visited != epoch) {
			SensitiveNode* node = &nodes[terminal];
			node->visited = epoch;
			for (uint32 r = node->rule; r; r = rules[r].next)
				if (rules[r].scope & SENSITIVE_CHECK) Sensitive_KeepHit((SensitiveHit){r, 0});
			terminal = node->suffix;
		}
	}
	if (Sensitive.hitCount > 1) qsort(Sensitive.hits, Sensitive.hitCount, sizeof(*Sensitive.hits), Sensitive_HitOrder);
	return true;
}

void SensitiveBench_Scan(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	char text[65536];
	const char words[] = "Archived item-archive-x shows ordinary material with notes. ";
	for (size_t i = 0; i < sizeof(text); i++) text[i] = words[i % (sizeof(words) - 1)];
	bool withHits = Pack_Query(req, "hit", 0) == 1;
	if (withHits) {
		memcpy(text + 100, "archive-01234", 13);
		memcpy(text + 1400, "archive-08000", 13);
		memcpy(text + 19000, "archive-19999", 13);
	}
	xvalue* input = ValueObject();
	bool ok = input && ValueSetOwn(input, "title", xrtValueString(xrtStrViewN(text, sizeof(text)))) &&
		Sensitive.mode == SENSITIVE_SUBSTRING && Sensitive.fields.Count == 1 && Sensitive.dictionary->rules.Count == 20001 &&
		Sensitive_Scan(input, SENSITIVE_CHECK) && Sensitive.hitCount == (withHits ? 3u : 0u);
	SensitiveHit expected[3] = {0};
	size_t size = Sensitive.hitCount;
	if (ok && size) memcpy(expected, Sensitive.hits, size * sizeof(*expected));
	ok = ok && SensitiveBench_Manual(input) && Sensitive.hitCount == size &&
		(!size || !memcmp(expected, Sensitive.hits, size * sizeof(*expected)));

	const int scans = 160;
	int first = (int)(Pack_Query(req, "sample", 0) & 1);
	int64 elapsed[2] = {0};
	sqlite3_stmt* load = Sensitive.stmt[SENSITIVE_RULES];
	int steps = sqlite3_stmt_status(load, SQLITE_STMTSTATUS_VM_STEP, 0);
	int64 writes = sqlite3_total_changes64(Sensitive.db);
	for (int pass = 0; ok && pass < 2; pass++) {
		int mode = (first + pass) & 1;
		uint64 start = XAdmin_MonotonicUs();
		for (int i = 0; ok && i < scans; i++)
			ok = (mode ? SensitiveBench_Manual(input) : Sensitive_Scan(input, SENSITIVE_CHECK)) && Sensitive.hitCount == size;
		elapsed[mode] = (int64)(XAdmin_MonotonicUs() - start);
	}
	xrtValueRelease(input);
	ok = ok && sqlite3_stmt_status(load, SQLITE_STMTSTATUS_VM_STEP, 0) == steps && sqlite3_total_changes64(Sensitive.db) == writes;
	xvalue* reply = ValueObject();
	ok = ok && reply && ValueSetInt(reply, "scans", scans) && ValueSetInt(reply, "bytes", sizeof(text)) &&
		ValueSetInt(reply, "hits", size) && ValueSetInt(reply, "generatedUs", elapsed[0]) && ValueSetInt(reply, "handwrittenUs", elapsed[1]);
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : "sensitive scanner differs from handwritten output");
}
