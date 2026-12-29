/* The operator stages digest-addressed packages with tools/content_pack.py.
 * Requests only reference approved rows. No request supplies a URL or file path. */
static xvalue* ContentCatalog_Read(void)
{
	char* path = AppDataPath("content-store/catalog.json");
	if (!path) return NULL;
	size_t size = 0;
	char* text = (char*)xrtFileReadAll(path, &size);
	bool missing = !text && xrtErrorKind(xrtGetError()) == XERR_NOT_FOUND;
	xrtFree(path);
	if (missing) return JsonParseN("{\"formatVersion\":1,\"packs\":[]}", 0);
	xvalue* catalog = text && size <= 1048576 ? JsonParseN(text, size) : NULL;
	xrtFree(text);
	xvalue* rows = ValueGet(catalog, "packs");
	if (ValueInt(catalog, "formatVersion") == 1 && rows && xrtValueType(rows) == XVALUE_ARRAY) return catalog;
	xrtValueRelease(catalog);
	return NULL;
}

static char* ContentCatalog_Path(const char* digest)
{
	if (!digest || strlen(digest) != 64 || strspn(digest, "0123456789abcdef") != 64) return NULL;
	char* cache = AppDataPath("content-store/cache");
	char* path = cache ? xrtPathJoin(cache, digest) : NULL;
	xrtFree(cache);
	return path;
}

static bool ContentCatalog_Register(xvalue* body)
{
	const char* key = ValueText(body, "packId");
	const char* hash = ValueText(body, "sha256");
	const char* previous = ValueText(body, "expectedSha256");
	if (!key || !hash || !previous) return false;
	xvalue* catalog = ContentCatalog_Read();
	xvalue* rows = ValueGet(catalog, "packs");
	const char* version = NULL;
	for (size_t i = 0; i < ValueCount(rows); ++i) {
		xvalue* row = xrtValueArrayGet(rows, i);
		if (!strcmp(key, ContentPack_TextOr(ValueText(row, "packId"), "")) &&
			!strcmp(hash, ContentPack_TextOr(ValueText(row, "sha256"), ""))) {
			version = ValueText(row, "version");
			break;
		}
	}
	char* path = version ? ContentCatalog_Path(hash) : NULL;
	char* raw = path ? ContentPack_ReadTextOrDefault(path, "pack.json", "{}") : NULL;
	xvalue* manifest = raw ? JsonParseN(raw, 0) : NULL;
	xrtFree(raw);
	bool ok = path && manifest && !strcmp(key, ContentPack_TextOr(ValueText(manifest, "packId"), "")) &&
		!strcmp(version, ContentPack_TextOr(ValueText(manifest, "version"), "")) &&
		ValueInt(ValueGet(manifest, "native"), "version") == 1 &&
		ValueSetText(manifest, "storeSha256", hash) && ValueSetText(manifest, "source", "catalog") &&
		ValueSetText(manifest, "installType", "catalog") && DB_BeginWrite();
	if (ok) {
		size_t remaining = (size_t)-1;
		xvalue* current;
		if (!ContentPack_ReadDetail(key, &remaining, &current)) ok = false;
		else if (current) {
			/* Only a previously staged version can be replaced. */
			char* expected = ContentCatalog_Path(previous);
			ok = expected && !strcmp(expected, ContentPack_TextOr(ValueText(current, "path"), "")) &&
				!strcmp("catalog", ContentPack_TextOr(ValueText(current, "installType"), "")) &&
				!ValueBool(current, "system") && !ValueBool(current, "readonly");
			xrtFree(expected);
		} else ok = !*previous;
		xrtValueRelease(current);
		xvalue* deps = ValueGet(ValueGet(manifest, "requires"), "packs");
		for (size_t i = 0; ok && i < ValueCount(deps); ++i) {
			xvalue* required = ContentPack_GetDetail(ValueTextOf(xrtValueArrayGet(deps, i)));
			ok = required && !strcmp("active", ContentPack_TextOr(ValueText(required, "status"), ""));
			xrtValueRelease(required);
		}
		ok = DB_EndWrite(ok && ContentPack_UpsertManifest(manifest, path));
	}
	xrtValueRelease(manifest);
	xrtFree(path);
	xrtValueRelease(catalog);
	return ok;
}

static bool ContentPack_CheckLock(const char* key, xvalue* cap, xvalue* capabilities, char** error)
{
	sqlite3_stmt* stmt = NULL;
	const char* issue = NULL;
	xvalue* manifest = NULL;
	const char* need = NULL;
	if (sqlite3_prepare_v2(G_DB, "SELECT version,manifest_json,install_type FROM content_pack WHERE pack_id=? AND status='active' LIMIT 1",
			-1, &stmt, NULL) != SQLITE_OK) return false;
	Plugin_BindText(stmt, 1, key);
	if (sqlite3_step(stmt) != SQLITE_ROW) issue = "unknown capability";
	else if (!ValueHas(cap, "enabled") || ValueBool(cap, "enabled")) {
		bool managed = !strcmp((const char*)sqlite3_column_text(stmt, 2), "catalog");
		const char* version = (const char*)sqlite3_column_text(stmt, 0);
		const char* lock = ValueText(cap, "packVersion");
		if (managed || ValueHas(cap, "packVersion") || ValueHas(cap, "packSha256")) {
			manifest = JsonParseN((const char*)sqlite3_column_text(stmt, 1), 0);
			const char* digest = ValueText(manifest, "storeSha256");
			const char* pinned = ValueText(cap, "packSha256");
			if (!manifest || !lock || !*lock || !version || strcmp(lock, version)) issue = "packVersion mismatch";
			else if ((managed || ValueHas(cap, "packSha256")) && (!digest || !pinned || strcmp(digest, pinned)))
				issue = "packSha256 mismatch";
			xvalue* deps = ValueGet(ValueGet(manifest, "requires"), "packs");
			for (size_t i = 0; !issue && i < ValueCount(deps); ++i) {
				const char* id = ValueTextOf(xrtValueArrayGet(deps, i));
				bool found = false;
				for (size_t j = 0; id && j < ValueCount(capabilities); ++j) {
					xvalue* entry = xrtValueArrayGet(capabilities, j);
					const char* other = ContentPack_NormalizeId(ValueText(entry, "key"));
					if (other && !strcmp(id, other) && (!ValueHas(entry, "enabled") || ValueBool(entry, "enabled"))) {
						found = true;
						break;
					}
				}
				if (!found) { issue = "requires native package"; need = id; }
			}
		}
	}
	if (issue && error) *error = xrtFormat("capability %s: %s %s", key, issue, need ? need : "");
	sqlite3_finalize(stmt);
	xrtValueRelease(manifest);
	return !issue;
}
