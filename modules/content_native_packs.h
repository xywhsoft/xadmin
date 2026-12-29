/* Native package declarations are consumed by the generator only. */
enum ContentNativeSlot {
	CONTENT_NATIVE_INCLUDES, CONTENT_NATIVE_STATE, CONTENT_NATIVE_ROUTES,
	CONTENT_NATIVE_START, CONTENT_NATIVE_STOP, CONTENT_NATIVE_MIGRATIONS, CONTENT_NATIVE_WRITES,
	CONTENT_NATIVE_EMBEDDED, CONTENT_NATIVE_INDEX, CONTENT_NATIVE_DETAIL, CONTENT_NATIVE_NAMED_ROUTES,
	CONTENT_NATIVE_DETAIL_FIELDS, CONTENT_NATIVE_DETAIL_MISSING, CONTENT_NATIVE_CATALOG,
	CONTENT_NATIVE_READY, CONTENT_NATIVE_SLOT_COUNT
};

static const char* const CONTENT_NATIVE_MARKERS[] = {
	"{{CORE_INCLUDES}}", "{{CORE_PACK_STATE}}", "{{CORE_ROUTES}}", "{{CORE_START}}", "{{CORE_STOP}}",
	"{{CORE_PACK_MIGRATIONS}}", "{{CORE_PACK_WRITES}}", "{{CORE_PACK_ASSETS}}", "{{CORE_INDEX_DATA}}", "{{CORE_DETAIL_DATA}}",
	"{{CORE_PACK_NAMED_ROUTES}}", "{{CORE_PACK_DETAIL_FIELDS}}", "{{CORE_PACK_DETAIL_MISSING}}", "{{CORE_PACK_CATALOG}}",
	"{{CORE_READY}}"
};

static bool ContentCore_Literal(xstrbuf* out, const char* text);

typedef struct ContentNativePack {
	xvalue* manifest;
	xvalue* detail;
	const xvalue* configured;
	const char* id;
	int64 order;
} ContentNativePack;

typedef struct ContentNativeListFilter {
	const char* parameter;
	const char* predicate;
} ContentNativeListFilter;

typedef struct ContentNativeDetailKey {
	const char* field;
	const char* role;
	const char* legacyColumn;
	const char* parameter;
} ContentNativeDetailKey;

typedef struct ContentNativePlan {
	xarray packs;
	xvalue* sourceGroups;
	xarray files;
	xstrbuf slots[CONTENT_NATIVE_SLOT_COUNT];
	xstrbuf migrations;
	xstrbuf embedded;
	xstrbuf indexHead;
	xstrbuf indexBody;
	xstrbuf detailHead;
	xstrbuf detailBody;
	xstrbuf readColumns;
	xstrbuf readJoins;
	xstrbuf readFields;
	size_t readColumnCount;
	xarray listFilters;
	ContentNativeDetailKey detailKey;
	xstrbuf namedRoutes;
	xstrbuf writes[4];
	bool preview;
	bool snapshots;
	bool beforeSnapshots;
	bool stateWrites;
	bool completedTasks;
	bool backgroundTasks;
	bool sharedRouteRules;
	bool categoryProvider;
	bool publicReadProvider;
	bool requiresHostReader;
	bool hasLegacy;
	bool hasNativeOnly;
} ContentNativePlan;

static void ContentNative_Release(ContentNativePlan* plan)
{
	for (size_t i = 0; i < plan->packs.Count; i++) {
		ContentNativePack* pack = xrtArrayGet(&plan->packs, i);
		xrtValueRelease(pack->manifest);
		xrtValueRelease(pack->detail);
	}
	for (size_t i = 0; i < plan->files.Count; i++) {
		XAdminGeneratedFile* file = xrtArrayGet(&plan->files, i);
		xrtFree((void*)file->relative_path);
		xrtFree((void*)file->data);
	}
	xrtValueRelease(plan->sourceGroups);
	xrtArrayUnit(&plan->packs);
	xrtArrayUnit(&plan->files);
	xrtArrayUnit(&plan->listFilters);
	for (size_t i = 0; i < CONTENT_NATIVE_SLOT_COUNT; i++) xrtStrBufFree(&plan->slots[i]);
	xrtStrBufFree(&plan->migrations);
	xrtStrBufFree(&plan->embedded);
	xrtStrBufFree(&plan->indexHead);
	xrtStrBufFree(&plan->indexBody);
	xrtStrBufFree(&plan->detailHead);
	xrtStrBufFree(&plan->detailBody);
	xrtStrBufFree(&plan->readColumns);
	xrtStrBufFree(&plan->readJoins);
	xrtStrBufFree(&plan->readFields);
	xrtStrBufFree(&plan->namedRoutes);
	for (size_t i = 0; i < sizeof(plan->writes) / sizeof(*plan->writes); i++) xrtStrBufFree(&plan->writes[i]);
}

static bool ContentNative_Error(char** error, const char* id, const char* key, const char* message)
{
	*error = xrtFormat("capability %s native.%s: %s", id, key, message);
	return false;
}

static int ContentNative_Order(const void* left, const void* right)
{
	const ContentNativePack* a = left;
	const ContentNativePack* b = right;
	if (a->order < b->order) return -1;
	if (a->order > b->order) return 1;
	return strcmp(a->id, b->id);
}

/* Keep all database inputs in the plan. Preview assembly only uses owned data and package files. */
static xvalue* ContentNative_ReadPack(const char* id)
{
	sqlite3_stmt* stmt = XA_SQL("SELECT p.manifest_json,p.path,p.global_form_json,p.instance_form_json,p.contracts_json,"
		"o.options_json,o.pack_id FROM content_pack p LEFT JOIN content_pack_option o ON o.pack_id=p.pack_id WHERE p.pack_id=?");
	xvalue* detail = ValueObject();
	size_t remaining = (size_t)-1;
	bool ok = stmt && id && *id && detail && sqlite3_bind_text(stmt, 1, id, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_step(stmt) == SQLITE_ROW &&
		DB_SetColumnText(detail, "manifestJson", stmt, 0, &remaining) &&
		DB_SetColumnText(detail, "path", stmt, 1, &remaining) &&
		DB_SetColumnText(detail, "globalFormJson", stmt, 2, &remaining) &&
		DB_SetColumnText(detail, "instanceFormJson", stmt, 3, &remaining) &&
		DB_SetColumnText(detail, "contractsJson", stmt, 4, &remaining) &&
		(sqlite3_column_type(stmt, 6) == SQLITE_NULL || DB_SetColumnText(detail, "optionsJson", stmt, 5, &remaining));
	sqlite3_finalize(stmt);
	if (!ok) { xrtValueRelease(detail); return NULL; }
	return detail;
}

static bool ContentNative_Collect(ContentNativePlan* plan, xvalue* capabilities, char** error)
{
	if (!xrtArrayInit(&plan->packs, sizeof(ContentNativePack)) ||
		!xrtArrayInit(&plan->files, sizeof(XAdminGeneratedFile)) ||
		!xrtArrayInit(&plan->listFilters, sizeof(ContentNativeListFilter))) return false;
	for (size_t i = 0; i < ValueCount(capabilities); i++) {
		xvalue* entry = xrtValueArrayGet(capabilities, i);
		if (!Content_CapabilityEnabled(entry)) continue;
		const char* id = ValueText(entry, "key");
		xvalue* detail = ContentNative_ReadPack(id);
		const char* text = ValueText(detail, "manifestJson");
		xvalue* manifest = text ? JsonParseN(text, 0) : NULL;
		xvalue* native = ValueGet(manifest, "native");
		const char* problem = NULL;
		if (!manifest) problem = "manifest unavailable";
		else if (!native) plan->hasLegacy = true;
		else if (xrtValueType(native) != XVALUE_OBJECT || ValueInt(native, "version") != 1)
			problem = "expected a version 1 declaration";
		else if (ValueHas(native, "order") && xrtValueType(ValueGet(native, "order")) != XVALUE_INT)
			problem = "order must be an integer";
		else if (ValueHas(native, "unityBuild") && xrtValueType(ValueGet(native, "unityBuild")) != XVALUE_BOOL)
			problem = "unityBuild must be a boolean";
		else {
			ContentNativePack pack = {manifest, detail, ValueGet(entry, "config"), id,
				ValueHas(native, "order") ? ValueInt(native, "order") : ValueInt(manifest, "sort")};
			if (xrtArrayPush(&plan->packs, &pack)) {
				if (!ValueBool(native, "legacyCompatible")) plan->hasNativeOnly = true;
				continue;
			}
			problem = "could not record the package";
		}
		xrtValueRelease(manifest);
		xrtValueRelease(detail);
		if (problem) return ContentNative_Error(error, id, "version", problem);
	}
	if (plan->packs.Count > 1 && !xrtArraySort(&plan->packs, ContentNative_Order)) return false;
	return true;
}

static bool ContentNative_CheckDependencies(ContentNativePlan* plan, char** error)
{
	for (size_t i = 0; i < plan->packs.Count; i++) {
		const ContentNativePack* pack = xrtArrayGet(&plan->packs, i);
		xvalue* dependencies = ValueGet(ValueGet(pack->manifest, "requires"), "packs");
		if (dependencies && xrtValueType(dependencies) != XVALUE_ARRAY)
			return ContentNative_Error(error, pack->id, "requires", "requires.packs must be an array");
		for (size_t j = 0; j < ValueCount(dependencies); j++) {
			const char* id = ValueTextOf(xrtValueArrayGet(dependencies, j));
			if (!Content_SpecIsValidIdent(id, true))
				return ContentNative_Error(error, pack->id, "requires", "expected a package ID");
			size_t found = 0;
			for (; found < plan->packs.Count; found++) {
				const ContentNativePack* dependency = xrtArrayGet(&plan->packs, found);
				if (!strcmp(dependency->id, id)) break;
			}
			if (found == plan->packs.Count) {
				*error = xrtFormat("capability %s requires native package %s", pack->id, id);
				return false;
			}
			if (found >= i) {
				*error = xrtFormat("capability %s must sort after dependency %s", pack->id, id);
				return false;
			}
		}
	}
	return true;
}

static bool ContentNative_AddReadKey(xvalue* names, const ContentNativePack* pack, const char* name, char** error);

static bool ContentNative_CollectDetailKey(ContentNativePlan* plan, const ContentNativePack* pack, xvalue* names, char** error)
{
	xvalue* key = ValueGet(ValueGet(pack->manifest, "native"), "detailKey");
	if (!key) return true;
	ContentNativeDetailKey definition = {ValueText(key, "field"), ValueText(key, "role"),
		ValueText(key, "legacyColumn"), ValueText(key, "parameter")};
	if (plan->detailKey.field || !Content_SpecIsValidIdent(definition.field, false) ||
		!Content_SpecIsValidIdent(definition.role, false) ||
		(ValueHas(key, "legacyColumn") && !Content_SpecIsValidIdent(definition.legacyColumn, false)) ||
		!Content_SpecIsValidIdent(definition.parameter, false) || !strcmp(definition.parameter, "id"))
		return ContentNative_Error(error, pack->id, "detailKey", "expected one mapped text key with a separate request parameter");
	static const char* const reserved[] = {"id", "title", "status", "payload_json", "category_id", "is_draft",
		"create_time", "update_time", "delete_time", "publish_time"};
	if (definition.legacyColumn) {
		for (size_t i = 0; i < sizeof(reserved) / sizeof(*reserved); i++)
			if (xrtStrCaseEqual(xrtStrView(definition.legacyColumn), xrtStrView(reserved[i])))
				return ContentNative_Error(error, pack->id, "detailKey", "legacy column collides with a core column");
		if (!strncmp(definition.legacyColumn, "f_", 2) || !strncmp(definition.legacyColumn, "F_", 2))
			return ContentNative_Error(error, pack->id, "detailKey", "legacy column collides with model storage");
	}
	if (!ContentNative_AddReadKey(names, pack, definition.parameter, error)) return false;
	plan->detailKey = definition;
	return true;
}

static bool ContentNative_AppendFields(const ContentNativePlan* plan, xvalue* spec, char** error)
{
	xvalue* fields = ValueGet(spec, "fields");
	for (size_t i = 0; i < plan->packs.Count; i++) {
		const ContentNativePack* pack = xrtArrayConstGet(&plan->packs, i);
		xvalue* added = ValueGet(ValueGet(pack->manifest, "native"), "fields");
		if (added && xrtValueType(added) != XVALUE_ARRAY)
			return ContentNative_Error(error, pack->id, "fields", "expected an array of model fields");
		for (size_t j = 0; j < ValueCount(added); j++) {
			xvalue* declared = xrtValueArrayGet(added, j);
			const char* name = ValueText(declared, "name");
			const char* role = ValueText(ValueGet(declared, "semantic"), "role");
			bool exists = false;
			if (name && ValueBool(declared, "allowExisting")) {
				for (size_t k = 0; k < ValueCount(fields); k++) {
					xvalue* current = xrtValueArrayGet(fields, k);
					const char* currentName = ValueText(current, "name");
					const char* currentRole = ValueText(ValueGet(current, "semantic"), "role");
					if (currentName && (!strcmp(name, currentName) || (role && currentRole && !strcmp(role, currentRole))) &&
						!ValueHas(current, "provider")) {
						exists = true;
						break;
					}
				}
			}
			if (exists) continue;
			xvalue* field = xrtValueDeepClone(declared);
			xrtValueObjectRemove(field, XRT_STR_LITERAL("allowExisting"));
			bool ok = field && xrtValueType(field) == XVALUE_OBJECT &&
				ValueSetText(field, "provider", pack->id) && ValueArrayRef(fields, field);
			xrtValueRelease(field);
			if (!ok) return ContentNative_Error(error, pack->id, "fields", "could not add model field");
		}
	}
	return true;
}

static bool ContentNative_FilePath(const char* path)
{
	if (!Content_GeneratedRelativePathSafe(path)) return false;
	const char* component = path;
	for (;; path++) {
		char ch = *path;
		if (ch == '/' || !ch) {
			if (path == component || (path == component + 1 && *component == '.') || path[-1] == '.') return false;
			if (!ch) return true;
			component = path + 1;
		} else if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
			(ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.')) return false;
	}
}

static XAdminGeneratedFile* ContentNative_CopyFile(ContentNativePlan* plan, const ContentNativePack* pack,
	xroot root, const char* prefix, const char* relative, char** error)
{
	char* target = xrtFormat("%s/%s/%s", prefix, pack->id, relative);
	if (!target) return NULL;
	for (size_t i = 0; i < plan->files.Count; i++) {
		const XAdminGeneratedFile* previous = xrtArrayGet(&plan->files, i);
		if (xrtStrCaseEqual(xrtStrView(previous->relative_path), xrtStrView(target))) {
			*error = xrtFormat("capability %s declares duplicate output %s", pack->id, target);
			xrtFree(target);
			return NULL;
		}
	}
	size_t size = 0;
	bytes data = RootFileReadAll(root, relative, &size);
	XAdminGeneratedFile file = {0};
	Content_SetGeneratedFileBinary(&file, target, data, size);
	if (data && xrtArrayPush(&plan->files, &file)) return xrtArrayGet(&plan->files, plan->files.Count - 1);
	*error = xrtFormat("capability %s could not copy %s", pack->id, relative);
	xrtFree(target);
	xrtFree(data);
	return NULL;
}

static bool ContentNative_CopyFiles(ContentNativePlan* plan, const ContentNativePack* pack, xroot root,
	const char* key, xvalue* sources, char** error)
{
	const xvalue* native = ValueGet(pack->manifest, "native");
	xvalue* entries = ValueGet(native, key);
	if (!entries) return true;
	if (xrtValueType(entries) != XVALUE_ARRAY) return ContentNative_Error(error, pack->id, key, "expected an array of paths");
	bool header = !strcmp(key, "headers"), source = !strcmp(key, "sources");
	bool group = source && ValueCount(entries) > 1 && ValueBool(native, "unityBuild");
	if (group && !plan->sourceGroups) {
		plan->sourceGroups = ValueObject();
		if (!plan->sourceGroups) return false;
	}
	const char* prefix = !strcmp(key, "publicFiles") ? "static/content-packs" :
		!strcmp(key, "pageFiles") ? "page/content-packs" : "generated/packs";
	for (size_t i = 0; i < ValueCount(entries); i++) {
		const char* relative = ValueTextOf(xrtValueArrayGet(entries, i));
		if (!ContentNative_FilePath(relative)) return ContentNative_Error(error, pack->id, key, "invalid relative path");
		const char* extension = strrchr(relative, '.');
		if ((header && (!extension || strcmp(extension, ".h"))) ||
			(source && (!extension || strcmp(extension, ".c"))))
			return ContentNative_Error(error, pack->id, key, "expected a C header or C source respectively");
		XAdminGeneratedFile* file = ContentNative_CopyFile(plan, pack, root, prefix, relative, error);
		if (!file) return false;
		/* Preview verifies readability and duplicate paths, but will never publish these bytes. */
		if (plan->preview) {
			xrtFree((void*)file->data);
			file->data = NULL;
			file->size = 0;
		}
		if (source && !ValueArrayOwn(sources, xrtValueString(xrtStrView(file->relative_path)))) return false;
		if (group && !ValueSetText(plan->sourceGroups, file->relative_path, pack->id)) return false;
		if (header && !xrtStrBufAppendFormat(&plan->slots[CONTENT_NATIVE_INCLUDES],
			"#include \"packs/%s/%s\"\n", pack->id, relative)) return false;
	}
	return true;
}

static bool ContentNative_EmitMigrations(ContentNativePlan* plan, const ContentNativePack* pack, xroot root, char** error)
{
	xvalue* entries = ValueGet(ValueGet(pack->manifest, "native"), "migrations");
	if (entries && xrtValueType(entries) != XVALUE_ARRAY)
		return ContentNative_Error(error, pack->id, "migrations", "expected an array of versioned SQL files");
	int64 preceding = 0;
	for (size_t i = 0; i < ValueCount(entries); i++) {
		xvalue* entry = xrtValueArrayGet(entries, i);
		const char* path = ValueText(entry, "file");
		int64 version = ValueInt(entry, "version");
		if (version <= preceding || !ContentNative_FilePath(path) || !strrchr(path, '.') || strcmp(strrchr(path, '.'), ".sql"))
			return ContentNative_Error(error, pack->id, "migrations", "expected increasing positive versions and .sql paths");
		preceding = version;
		const XAdminGeneratedFile* file = ContentNative_CopyFile(plan, pack, root, "generated/packs", path, error);
		if (!file) return false;
		if (memchr(file->data, 0, file->size)) return ContentNative_Error(error, pack->id, "migrations", "SQL contains a NUL byte");
		char* sql = Content_StringReplaceAll(file->data, "\r\n", "\n");
		char* digest = sql ? Content_SpecHashText(sql) : NULL;
		bool ok = digest && xrtStrBufAppendFormat(&plan->migrations, "\t{\"%s\", %lldLL, \"%s\", ", pack->id,
			(long long)version, digest) && ContentCore_Literal(&plan->migrations, sql) &&
			xrtStrBufAppend(&plan->migrations, xrtStrView("},\n"));
		xrtFree(digest);
		xrtFree(sql);
		if (!ok) return false;
	}
	return true;
}

static bool ContentNative_WriteMigrations(ContentNativePlan* plan)
{
	if (!plan->migrations.Size) return true;
	char* path = xrtStrDup("generated/packs/migrations.inc");
	char* data = xrtFormat("static const ContentPackMigration CONTENT_PACK_MIGRATIONS[] = {\n%s\t{0}\n};\n", plan->migrations.Data);
	XAdminGeneratedFile file = {path, data, data ? strlen(data) : 0};
	if (!path || !data || !xrtArrayPush(&plan->files, &file)) {
		xrtFree(path);
		xrtFree(data);
		return false;
	}
	return xrtStrBufAppend(&plan->slots[CONTENT_NATIVE_MIGRATIONS],
		xrtStrView("#define CONTENT_PACK_MIGRATIONS_ENABLED 1\n#include \"packs/migrations.inc\"\n"));
}

static bool ContentNative_Symbol(const char* name)
{
	if (!name || !*name || (*name >= '0' && *name <= '9')) return false;
	for (; *name; name++)
		if (!((*name >= 'a' && *name <= 'z') || (*name >= 'A' && *name <= 'Z') ||
			(*name >= '0' && *name <= '9') || *name == '_')) return false;
	return true;
}

static bool ContentNative_EmitEmbedded(ContentNativePlan* plan, const ContentNativePack* pack, xroot root,
	const char* plugin, xvalue* symbols, char** error)
{
	xvalue* entries = ValueGet(ValueGet(pack->manifest, "native"), "embed");
	if (entries && xrtValueType(entries) != XVALUE_ARRAY)
		return ContentNative_Error(error, pack->id, "embed", "expected an array of text files and C symbols");
	for (size_t i = 0; i < ValueCount(entries); i++) {
		const xvalue* entry = xrtValueArrayGet(entries, i);
		const char* path = ValueText(entry, "file"), *symbol = ValueText(entry, "symbol");
		const char* suffix = ValueText(entry, "domSuffix");
		if (!ContentNative_FilePath(path) || !ContentNative_Symbol(symbol) || Content_ValueArrayTextContains(symbols, symbol))
			return ContentNative_Error(error, pack->id, "embed", "expected a valid file path and unique C symbol");
		const XAdminGeneratedFile* file = ContentNative_CopyFile(plan, pack, root, "generated/packs", path, error);
		if (!file) return false;
		if (memchr(file->data, 0, file->size)) return ContentNative_Error(error, pack->id, "embed", "file contains a NUL byte");
		if (ValueHas(entry, "domSuffix") && !ContentNative_Symbol(suffix))
			return ContentNative_Error(error, pack->id, "embed", "invalid page DOM suffix");
		char* page = suffix ? Content_FillPluginPageTokens(xrtStrDup(file->data), plugin, suffix) : NULL;
		bool ok = (!suffix || page) && ValueArrayOwn(symbols, xrtValueString(xrtStrView(symbol))) &&
			xrtStrBufAppendFormat(&plan->embedded, "const char %s[] =\n", symbol) &&
			ContentCore_Literal(&plan->embedded, page ? page : file->data) && xrtStrBufAppend(&plan->embedded, xrtStrView(";\n"));
		xrtFree(page);
		if (!ok) return false;
	}
	return true;
}

static bool ContentNative_WriteEmbedded(ContentNativePlan* plan)
{
	if (!plan->embedded.Size) return true;
	char* path = xrtStrDup("generated/packs/assets.inc");
	char* data = xrtStrBufTake(&plan->embedded);
	XAdminGeneratedFile file = {path, data, data ? strlen(data) : 0};
	if (!path || !data || !xrtArrayPush(&plan->files, &file)) {
		xrtFree(path);
		xrtFree(data);
		return false;
	}
	return xrtStrBufAppend(&plan->slots[CONTENT_NATIVE_EMBEDDED], xrtStrView("#include \"packs/assets.inc\"\n"));
}

static bool ContentNative_EmitPage(ContentNativePlan* plan, const ContentNativePack* pack, xroot root, bool detail, char** error)
{
	const char* key = detail ? "detail" : "index";
	xvalue* page = ValueGet(ValueGet(pack->manifest, "native"), key);
	if (!page) return true;
	if (xrtValueType(page) != XVALUE_OBJECT) return ContentNative_Error(error, pack->id, key, "expected a page contribution");
	const char* keys[] = {"head", "body"};
	xstrbuf* sections[] = {detail ? &plan->detailHead : &plan->indexHead, detail ? &plan->detailBody : &plan->indexBody};
	for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); i++) {
		if (!ValueHas(page, keys[i])) continue;
		const char* path = ValueText(page, keys[i]);
		if (!ContentNative_FilePath(path)) return ContentNative_Error(error, pack->id, key, "invalid fragment path");
		const XAdminGeneratedFile* file = ContentNative_CopyFile(plan, pack, root, "generated/packs", path, error);
		if (!file) return false;
		if (memchr(file->data, 0, file->size)) return ContentNative_Error(error, pack->id, key, "fragment contains a NUL byte");
		if (!xrtStrBufAppend(sections[i], xrtStrViewN(file->data, file->size))) return false;
	}
	if (!ValueHas(page, "data")) return true;
	const char* name = ValueText(page, "data");
	if (!ContentNative_Symbol(name)) return ContentNative_Error(error, pack->id, key, "expected a C data provider");
	return detail ? xrtStrBufAppendFormat(&plan->slots[CONTENT_NATIVE_DETAIL], "\t\tif (ready) ready = %s(variables, req, session);\n", name) :
		xrtStrBufAppendFormat(&plan->slots[CONTENT_NATIVE_INDEX], "\t\tif (ready) ready = %s(page);\n", name);
}

static char* ContentNative_FillPage(ContentNativePlan* plan, char* page, bool detail)
{
	if (!page) return NULL;
	const char* headKey = detail ? "{{PACK_DETAIL_HEAD}}" : "{{PACK_INDEX_HEAD}}";
	const char* bodyKey = detail ? "{{PACK_DETAIL_BODY}}" : "{{PACK_INDEX_BODY}}";
	bool head = strstr(page, headKey) != NULL, body = strstr(page, bodyKey) != NULL;
	if (!head && !body) xrtStrBufFree(&plan->slots[detail ? CONTENT_NATIVE_DETAIL : CONTENT_NATIVE_INDEX]);
	if (head) page = Content_TemplateSet(page, headKey, Content_TextOr((detail ? &plan->detailHead : &plan->indexHead)->Data, ""));
	if (page && body) page = Content_TemplateSet(page, bodyKey, Content_TextOr((detail ? &plan->detailBody : &plan->indexBody)->Data, ""));
	return page;
}

static bool ContentNative_EmitConfig(ContentNativePlan* plan, const ContentNativePack* pack, xvalue* symbols, char** error)
{
	xvalue* native = ValueGet(pack->manifest, "native");
	xvalue* constants = ValueGet(native, "integerConstants");
	if (!ValueHas(native, "configure") && !constants) return true;
	const char* configure = ValueText(native, "configure");
	if (ValueHas(native, "configure") && !ContentNative_Symbol(configure))
		return ContentNative_Error(error, pack->id, "configure", "expected a C symbol");
	const char* text = ValueText(pack->detail, "globalFormJson");
	xvalue* globalForm = text ? JsonParseN(text, 0) : NULL;
	text = ValueText(pack->detail, "instanceFormJson");
	xvalue* instanceForm = text ? JsonParseN(text, 0) : NULL;
	const char* saved = ValueText(pack->detail, "optionsJson");
	xvalue* global = JsonParseN(saved, 0);
	xvalue* options = globalForm ? ContentPack_FormDefaults(globalForm) : NULL;
	xvalue* defaults = instanceForm ? ContentPack_FormDefaults(instanceForm) : NULL;
	bool ok = options && defaults && xrtValueObjectMerge(options, defaults, XVALUE_MERGE_REPLACE) &&
		(!saved || (global && xrtValueObjectMerge(options, global, XVALUE_MERGE_REPLACE))) &&
		(!pack->configured || xrtValueObjectMerge(options, pack->configured, XVALUE_MERGE_REPLACE)) &&
		Form_ValidateSubmitData(globalForm, options, error) && Form_ValidateSubmitData(instanceForm, options, error);
	if (ok && constants && xrtValueType(constants) != XVALUE_ARRAY) ok = ContentNative_Error(error, pack->id, "integerConstants", "expected an array");
	for (size_t i = 0; ok && i < ValueCount(constants); i++) {
		xvalue* constant = xrtValueArrayGet(constants, i);
		const char* option = ValueText(constant, "option"), *symbol = ValueText(constant, "symbol");
		int64 value;
		ok = ContentNative_Symbol(option) && ContentNative_Symbol(symbol) && !Content_ValueArrayTextContains(symbols, symbol) &&
			xrtValueGetInt(ValueGet(options, option), &value);
		if (!ok) ContentNative_Error(error, pack->id, "integerConstants", "expected an integer option and unique C macro");
		else ok = ValueArrayOwn(symbols, xrtValueString(xrtStrView(symbol))) &&
			xrtStrBufAppendFormat(&plan->slots[CONTENT_NATIVE_INCLUDES], "#define %s \"%lld\"\n", symbol, (long long)value);
	}
	char* json = ok && configure ? Content_StringifyJson(options, false) : NULL;
	xstrbuf* start = &plan->slots[CONTENT_NATIVE_START];
	if (ok && configure) ok = json && xrtStrBufAppend(start, xrtStrView("\t{ xvalue* options = xrtJsonParse(xrtStrView(\n")) &&
		ContentCore_Literal(start, json) && xrtStrBufAppendFormat(start, "\t));\n"
			"\t  bool configured = options && %s(options);\n"
			"\t  xrtValueRelease(options);\n\t  if (!configured) goto failed; }\n", configure);
	xrtFree(json);
	xrtValueRelease(global);
	xrtValueRelease(defaults);
	xrtValueRelease(options);
	xrtValueRelease(instanceForm);
	xrtValueRelease(globalForm);
	if (ok) return true;
	return *error ? false : ContentNative_Error(error, pack->id, "configure", "could not resolve package options");
}

static bool ContentNative_EmitLifecycle(ContentNativePlan* plan, const ContentNativePack* pack,
	size_t index, bool stopping, char** error)
{
	xvalue* native = ValueGet(pack->manifest, "native");
	const char* start = ValueText(native, "start"), *stop = ValueText(native, "stop");
	const char* ready = ValueText(native, "ready");
	if ((ValueHas(native, "start") && !ContentNative_Symbol(start)) ||
		(ValueHas(native, "stop") && (!start || !ContentNative_Symbol(stop))))
		return ContentNative_Error(error, pack->id, "start/stop", "expected C symbols and a start function for cleanup");
	if (stopping) return !stop || xrtStrBufAppendFormat(&plan->slots[CONTENT_NATIVE_STOP],
		"\tif (G_ContentPackStarted%zu) { %s(); G_ContentPackStarted%zu = false; }\n", index, stop, index);
	if (ValueHas(native, "ready") && (!start || !ContentNative_Symbol(ready)))
		return ContentNative_Error(error, pack->id, "ready", "expected a C symbol and a start function");
	if (ready && !xrtStrBufAppendFormat(&plan->slots[CONTENT_NATIVE_READY], "\t%s();\n", ready)) return false;
	if (!start) return true;
	if (stop && (!xrtStrBufAppendFormat(&plan->slots[CONTENT_NATIVE_STATE], "static bool G_ContentPackStarted%zu;\n", index) ||
		!xrtStrBufAppendFormat(&plan->slots[CONTENT_NATIVE_START], "\tG_ContentPackStarted%zu = true;\n", index))) return false;
	return xrtStrBufAppendFormat(&plan->slots[CONTENT_NATIVE_START],
		"\tif (!%s(G_Content.db, handle, CONTENT_XID)) goto failed;\n", start);
}

static bool ContentNative_EmitWriteCallbacks(ContentNativePlan* plan, const ContentNativePack* pack, char** error)
{
	static const char* const keys[] = {"beforeWrite", "afterWrite", "afterCommit", "prepareWrite"};
	xvalue* native = ValueGet(pack->manifest, "native");
	if (ValueBool(native, "categoryProvider")) {
		if (plan->categoryProvider) return ContentNative_Error(error, pack->id, "categoryProvider", "another package already provides categories");
		plan->categoryProvider = true;
	}
	const xvalue* snapshots = ValueGet(native, "writeSnapshots");
	const char* snapshotMode = ValueTextOf(snapshots);
	if (snapshotMode && !strcmp(snapshotMode, "after")) plan->snapshots = true;
	else if (xrtValueType(snapshots) == XVALUE_BOOL) {
		if (ValueBoolOf(snapshots)) plan->snapshots = plan->beforeSnapshots = true;
	} else if (snapshots) return ContentNative_Error(error, pack->id, "writeSnapshots", "expected a boolean or after");
	if (ValueHas(native, "stateWrites") && xrtValueType(ValueGet(native, "stateWrites")) != XVALUE_BOOL)
		return ContentNative_Error(error, pack->id, "stateWrites", "expected a boolean");
	if (ValueBool(native, "stateWrites")) plan->stateWrites = true;
	if (ValueBool(native, "completedTasks")) plan->completedTasks = true;
	if (ValueHas(native, "backgroundTasks") && xrtValueType(ValueGet(native, "backgroundTasks")) != XVALUE_BOOL)
		return ContentNative_Error(error, pack->id, "backgroundTasks", "expected a boolean");
	if (ValueBool(native, "backgroundTasks")) plan->completedTasks = plan->backgroundTasks = true;
	for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); i++) {
		if (!ValueHas(native, keys[i])) continue;
		const char* name = ValueText(native, keys[i]);
		if (!ContentNative_Symbol(name)) return ContentNative_Error(error, pack->id, keys[i], "expected a C symbol");
		const char* line = i == 2 ? "\t%s(db, mutation);\n" : "\tif ((error = %s(db, mutation)) != NULL) return error;\n";
		if (!xrtStrBufAppendFormat(&plan->writes[i], line, name)) return false;
	}
	return true;
}

static bool ContentNative_WriteCallbacks(ContentNativePlan* plan)
{
	bool transaction = plan->snapshots || plan->writes[0].Size || plan->writes[1].Size;
	bool committed = plan->writes[2].Size != 0;
	xstrbuf* out = &plan->slots[CONTENT_NATIVE_WRITES];
	if (plan->stateWrites && !xrtStrBufAppend(out, xrtStrView("#define CONTENT_PACK_STATE_WRITES 1\n"))) return false;
	if (plan->completedTasks && !xrtStrBufAppend(out, xrtStrView("#define CONTENT_PACK_COMPLETED_TASKS 1\n"))) return false;
	if (plan->backgroundTasks && !xrtStrBufAppend(out, xrtStrView("#define CONTENT_PACK_TASK_MUTATIONS 1\n"))) return false;
	if (plan->writes[3].Size && !xrtStrBufAppendFormat(out, "#define CONTENT_PACK_PREPARE_WRITE 1\n"
		"static const char* Content_PreparePackWrite(sqlite3* db, ContentMutation* mutation)\n{\n"
		"\tconst char* error;\n%s\treturn NULL;\n}\n", plan->writes[3].Data)) return false;
	if (plan->beforeSnapshots && !xrtStrBufAppend(out, xrtStrView("#define CONTENT_PACK_BEFORE_SNAPSHOT 1\n"))) return false;
	if (transaction) {
		const char* names[] = {"Content_BeforePackWrite", "Content_AfterPackWrite"};
		if (!xrtStrBufAppend(out, xrtStrView("#define CONTENT_PACK_TRANSACTION 1\n"))) return false;
		for (size_t i = 0; i < 2; i++) {
			if (!xrtStrBufAppendFormat(out, "static const char* %s(sqlite3* db, const ContentMutation* mutation)\n{\n%s%s\treturn NULL;\n}\n",
				names[i], plan->writes[i].Size ? "\tconst char* error;\n" : "\t(void)db; (void)mutation;\n",
				Content_TextOr(plan->writes[i].Data, ""))) return false;
		}
	}
	return !committed || xrtStrBufAppendFormat(out, "#define CONTENT_PACK_AFTER_COMMIT 1\n"
		"static void Content_AfterPackCommit(sqlite3* db, const ContentMutation* mutation)\n{\n%s}\n", plan->writes[2].Data);
}

static bool ContentNative_EmitPublicRead(ContentNativePlan* plan, const ContentNativePack* pack, char** error)
{
	xvalue* policy = ValueGet(ValueGet(pack->manifest, "native"), "publicRead");
	if (!policy) return true;
	if (plan->publicReadProvider)
		return ContentNative_Error(error, pack->id, "publicRead", "another package already provides public read policy");
	const char* predicate = ValueText(policy, "predicate"), *reader = ValueText(policy, "reader");
	const char* initialize = ValueText(policy, "initialize"), *prepare = ValueText(policy, "prepare");
	const char* describe = ValueText(policy, "describe"), *batch = ValueText(policy, "batch");
	if (!ContentNative_Symbol(predicate) || !ContentNative_Symbol(reader) ||
		!ContentNative_Symbol(initialize) || !ContentNative_Symbol(prepare) ||
		(ValueHas(policy, "batch") && !ContentNative_Symbol(batch)) ||
		(ValueHas(policy, "describe") && !ContentNative_Symbol(describe)))
		return ContentNative_Error(error, pack->id, "publicRead", "expected predicate, reader, initialize, prepare and optional describe C symbols");
	plan->publicReadProvider = true;
	xstrbuf* out = &plan->slots[CONTENT_NATIVE_INCLUDES];
	return xrtStrBufAppendFormat(out, "#define CONTENT_POLICY_ENABLED 1\n"
		"#define CONTENT_POLICY_SQL %s\n#define ContentPolicyReader %s\n"
		"#define ContentPolicy_Init %s\n#define ContentPolicy_Prepare %s\n", predicate, reader, initialize, prepare) &&
		(!batch || xrtStrBufAppendFormat(out, "#define ContentPolicy_Batch %s\n", batch)) &&
		(!describe || xrtStrBufAppendFormat(out, "#define ContentPolicy_Describe %s\n", describe));
}

static bool ContentNative_AddReadKey(xvalue* names, const ContentNativePack* pack, const char* name, char** error)
{
	static const char* const reserved[] = {"id", "title", "status", "isDraft", "createTime", "updateTime", "categoryId", "publishTime",
		"createTimeText", "updateTimeText", "summary", "cover", "access", "data"};
	if (!ContentNative_Symbol(name)) return ContentNative_Error(error, pack->id, "readFields", "invalid projected field name");
	for (size_t j = 0; j < sizeof(reserved) / sizeof(*reserved); j++)
		if (!strcmp(name, reserved[j])) return ContentNative_Error(error, pack->id, "readFields", "field name is reserved by the core");
	if (Content_ValueArrayTextContains(names, name)) return ContentNative_Error(error, pack->id, "readFields", "duplicate projected field");
	return ValueArrayOwn(names, xrtValueString(xrtStrView(name)));
}

static bool ContentNative_EmitReadFields(ContentNativePlan* plan, const ContentNativePack* pack, xvalue* names, char** error)
{
	xvalue* fields = ValueGet(ValueGet(pack->manifest, "native"), "readFields");
	if (fields && xrtValueType(fields) != XVALUE_ARRAY)
		return ContentNative_Error(error, pack->id, "readFields", "expected an array of projected fields");
	/* SQL-only projections can opt into the private read pool. Joins must not
	 * depend on application-defined functions on the primary connection. */
	if (ValueCount(fields) && !ValueBool(ValueGet(pack->manifest, "native"), "parallelProjection"))
		plan->requiresHostReader = true;
	for (size_t i = 0; i < ValueCount(fields); i++) {
		xvalue* field = xrtValueArrayGet(fields, i);
		const char* name = ValueText(field, "name"), *expression = ValueText(field, "expression"), *type = ValueText(field, "type");
		bool object = type && !strcmp(type, "object");
		bool record = type && !strcmp(type, "record");
		const char* read = !type ? NULL : !strcmp(type, "integer") ? "Integer" : !strcmp(type, "boolean") ? "Boolean" :
			!strcmp(type, "text") ? "Text" : !strcmp(type, "real") ? "Real" : NULL;
		if ((!read && !object && !record) || !ContentNative_Symbol(expression))
			return ContentNative_Error(error, pack->id, "readFields", "expected name, type and SQL expression macro");
		const char* join = ValueText(field, "join");
		if (ValueHas(field, "join") && !ContentNative_Symbol(join))
			return ContentNative_Error(error, pack->id, "readFields", "invalid join macro");
		if (join && !xrtStrBufAppendFormat(&plan->readJoins, " %s", join)) return false;
		size_t column = plan->readColumnCount;
		if (!xrtStrBufAppendFormat(&plan->readColumns, " \",\" %s", expression)) return false;
		if (record) {
			plan->requiresHostReader = true;
			const char* provider = ValueText(field, "read");
			int64 width = ValueInt(field, "columns");
			bool scoped = ValueBool(field, "scoped");
			if (!ContentNative_Symbol(provider) || width < 1 || width > 32)
				return ContentNative_Error(error, pack->id, "readFields", "record requires a C reader and 1 to 32 columns");
			plan->readColumnCount += (size_t)width;
			if (!ContentNative_AddReadKey(names, pack, name, error) ||
				!xrtStrBufAppendFormat(&plan->readFields, "\t\t%s(item, stmt, offset + %zu%s) &&\n", provider, column,
					scoped ? ", projection == CONTENT_PROJECT_ADMIN" : "")) return false;
			continue;
		}
		plan->readColumnCount++;
		if (!object) {
			if (!ContentNative_AddReadKey(names, pack, name, error) ||
				!xrtStrBufAppendFormat(&plan->readFields, "\t\tCore_Read%s(item, \"%s\", stmt, offset + %zu) &&\n", read, name, column)) return false;
			continue;
		}
		xvalue* keys = ValueGet(field, "keys");
		if (xrtValueType(keys) != XVALUE_ARRAY || !ValueCount(keys))
			return ContentNative_Error(error, pack->id, "readFields", "object projection requires keys");
		if (!xrtStrBufAppendFormat(&plan->readFields, "\t\tCore_ReadObjectKeys(item, stmt, offset + %zu, (const char* const[]){", column)) return false;
		for (size_t j = 0; j < ValueCount(keys); j++) {
			const char* key = ValueArrayText(keys, j);
			if (!ContentNative_AddReadKey(names, pack, key, error) || !xrtStrBufAppendFormat(&plan->readFields, "\"%s\",", key)) return false;
		}
		if (!xrtStrBufAppendFormat(&plan->readFields, "}, %zu) &&\n", ValueCount(keys))) return false;
	}
	return true;
}

static bool ContentNative_EmitListFilters(ContentNativePlan* plan, const ContentNativePack* pack, char** error)
{
	static const char* const reserved[] = {"categoryId", "page", "limit", "status", "q", "draft", "sortBy", "sortDir"};
	xvalue* entries = ValueGet(ValueGet(pack->manifest, "native"), "listFilters");
	if (entries && xrtValueType(entries) != XVALUE_ARRAY)
		return ContentNative_Error(error, pack->id, "listFilters", "expected an array");
	for (size_t i = 0; i < ValueCount(entries); i++) {
		xvalue* entry = xrtValueArrayGet(entries, i);
		ContentNativeListFilter filter = {ValueText(entry, "parameter"), ValueText(entry, "predicate")};
		if (!ContentNative_Symbol(filter.parameter) || !ContentNative_Symbol(filter.predicate) || !strncmp(filter.parameter, "f_", 2))
			return ContentNative_Error(error, pack->id, "listFilters", "expected an available parameter and predicate macro");
		for (size_t j = 0; j < sizeof(reserved) / sizeof(*reserved); j++)
			if (!strcmp(filter.parameter, reserved[j])) return ContentNative_Error(error, pack->id, "listFilters", "reserved parameter");
		for (size_t j = 0; j < plan->listFilters.Count; j++) {
			const ContentNativeListFilter* other = xrtArrayGet(&plan->listFilters, j);
			if (!strcmp(filter.parameter, other->parameter)) return ContentNative_Error(error, pack->id, "listFilters", "duplicate parameter");
		}
		if (!xrtArrayPush(&plan->listFilters, &filter)) return false;
	}
	return true;
}

static bool ContentNative_EmitDetailFields(ContentNativePlan* plan, const ContentNativePack* pack, char** error)
{
	xvalue* native = ValueGet(pack->manifest, "native");
	if (!ValueHas(native, "detailFields")) return true;
	const char* symbol = ValueText(native, "detailFields");
	if (!ContentNative_Symbol(symbol)) return ContentNative_Error(error, pack->id, "detailFields", "expected a C field provider");
	return xrtStrBufAppendFormat(&plan->slots[CONTENT_NATIVE_DETAIL_FIELDS],
		"\tif (item && !%s(item, req, session, admin)) {\n\t\txrtValueRelease(item);\n\t\titem = NULL;\n\t\tstatus = 500;\n\t}\n", symbol);
}

static bool ContentNative_EmitDetailMissing(ContentNativePlan* plan, const ContentNativePack* pack, char** error)
{
	xvalue* native = ValueGet(pack->manifest, "native");
	if (!ValueHas(native, "detailMissing")) return true;
	const char* symbol = ValueText(native, "detailMissing");
	if (!ContentNative_Symbol(symbol)) return ContentNative_Error(error, pack->id, "detailMissing", "expected a C callback");
	return xrtStrBufAppendFormat(&plan->slots[CONTENT_NATIVE_DETAIL_MISSING],
		"\t\tif (!admin && html && status == 404 && key && %s(key, req, resp, session)) return;\n", symbol);
}

static int ContentNative_PermissionIndex(const xvalue* permissions, const char* name)
{
	for (size_t i = 0; i < ValueCount(permissions); i++)
		if (!strcmp(name, ValueArrayText(permissions, i))) return (int)i;
	return -1;
}

static bool ContentNative_AddPermissions(const ContentNativePack* pack, const char* primary,
	xvalue* permissions, char** error)
{
	const char* text = ValueText(pack->detail, "contractsJson");
	xvalue* contracts = text ? JsonParseN(text, 0) : NULL;
	xvalue* names = ValueGet(contracts, "permissions");
	bool ok = Content_ValueArrayTextContains(names, primary);
	for (size_t i = 0; ok && i < ValueCount(names); i++) {
		const char* name = ValueArrayText(names, i);
		ok = name && *name && strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") == strlen(name);
		if (ok && ContentNative_PermissionIndex(permissions, name) < 0)
			ok = ValueArrayOwn(permissions, xrtValueString(xrtStrView(name)));
	}
	xrtValueRelease(contracts);
	return ok ? true : ContentNative_Error(error, pack->id, "adminPermission", "expected a permission declared in the package contracts");
}

static bool ContentNative_WriteNamedRoutes(ContentNativePlan* plan, const xvalue* permissions)
{
	if (!plan->namedRoutes.Size) return true;
	xstrbuf* out = &plan->slots[CONTENT_NATIVE_NAMED_ROUTES];
	bool ok = xrtStrBufAppend(out, xrtStrView("#define CONTENT_PACK_NAMED_ROUTES 1\n"
		"static const char* const CONTENT_PACK_PERMISSIONS[] = {\n"));
	for (size_t i = 0; ok && i < ValueCount(permissions); i++)
		ok = xrtStrBufAppendFormat(out, "\tCONTENT_XID \".%s\",\n", ValueArrayText(permissions, i));
	return ok && xrtStrBufAppendFormat(out, "};\nstatic const struct { XAdminRouteDecl route; size_t permission; } CONTENT_NAMED_ROUTES[] = {\n%s};\n",
		plan->namedRoutes.Data);
}

static bool ContentNative_EmitRoutes(ContentNativePlan* plan, const ContentNativePack* pack,
	xvalue* routes, xvalue* permissions, char** error)
{
	static const char* const corePublic[] = {"/meta", "/contracts", "/list", "/detail"};
	static const char* const coreAdmin[] = {"/list", "/drafts", "/contracts", "/form-meta", "/pack/meta", "/pack/list", "/get", "/save", "/delete",
		"/task/list", "/task/detail", "/task/create", "/task/cancel", "/task/retry"};
	static const char* const coreView[] = {"/articles", "/drafts", "/editor", "/tasks"};
	xvalue* native = ValueGet(pack->manifest, "native"), *entries = ValueGet(native, "routes");
	if (ValueHas(native, "catalog")) {
		const char* catalog = ValueText(native, "catalog");
		if (!ContentNative_Symbol(catalog)) return ContentNative_Error(error, pack->id, "catalog", "expected a C route handler");
		if (!xrtStrBufAppendFormat(&plan->slots[CONTENT_NATIVE_CATALOG],
			"\tif (!strcmp(pack, \"%s\")) { %s(server, host, req, resp, session); return; }\n", pack->id, catalog)) return false;
	}
	const char* permission = ValueText(native, "adminPermission");
	if (ValueHas(native, "adminPermission") && (!permission || !*permission))
		return ContentNative_Error(error, pack->id, "adminPermission", "expected a permission name");
	if (permission && !ContentNative_AddPermissions(pack, permission, permissions, error)) return false;
	int defaultPermission = permission ? ContentNative_PermissionIndex(permissions, permission) : -1;
	if (entries && xrtValueType(entries) != XVALUE_ARRAY)
		return ContentNative_Error(error, pack->id, "routes", "expected an array of route declarations");
	for (size_t i = 0; i < ValueCount(entries); i++) {
		xvalue* entry = xrtValueArrayGet(entries, i);
		const char* scope = ValueText(entry, "scope"), *path = ValueText(entry, "path"), *handler = ValueText(entry, "handler");
		if (!scope || !path || *path != '/' || !ContentNative_FilePath(path + 1) || !ContentNative_Symbol(handler))
			return ContentNative_Error(error, pack->id, "routes", "expected a scope, path and C handler");
		const char* macro = "CONTENT_RESTRICTED", *prefix;
		const char* const* reserved;
		size_t count;
		if (!strcmp(scope, "public")) {
			macro = "CONTENT_ROUTE"; prefix = "CONTENT_PUBLIC_API"; reserved = corePublic; count = sizeof(corePublic) / sizeof(*corePublic);
		} else if (!strcmp(scope, "admin")) {
			prefix = "CONTENT_ADMIN_API"; reserved = coreAdmin; count = sizeof(coreAdmin) / sizeof(*coreAdmin);
		} else if (!strcmp(scope, "view")) {
			prefix = "CONTENT_ADMIN_VIEW"; reserved = coreView; count = sizeof(coreView) / sizeof(*coreView);
		} else return ContentNative_Error(error, pack->id, "routes", "expected public, admin or view scope");
		int permissionIndex = defaultPermission;
		if (ValueHas(entry, "permission")) {
			const char* routePermission = ValueText(entry, "permission");
			if (!strcmp(scope, "public") || !routePermission || !*routePermission)
				return ContentNative_Error(error, pack->id, "routes", "expected a permission name on a restricted route");
			if (!ContentNative_AddPermissions(pack, routePermission, permissions, error)) return false;
			permissionIndex = ContentNative_PermissionIndex(permissions, routePermission);
		}
		for (size_t j = 0; j < count; j++)
			if (!strcmp(path, reserved[j])) return ContentNative_Error(error, pack->id, "routes", "path is reserved by the core");
		char* key = xrtFormat("%s%s", scope, path);
		if (!key) return false;
		bool unique = !Content_ValueArrayTextContains(routes, key);
		bool ok = unique && ValueArrayOwn(routes, xrtValueString(xrtStrView(key)));
		if (ok && permissionIndex >= 0 && strcmp(scope, "public"))
			ok = xrtStrBufAppendFormat(&plan->namedRoutes, "\t{CONTENT_RESTRICTED(%s \"%s\", %s), %d},\n", prefix, path, handler, permissionIndex);
		else if (ok) ok = xrtStrBufAppendFormat(&plan->slots[CONTENT_NATIVE_ROUTES], "\t%s(%s \"%s\", %s),\n", macro, prefix, path, handler);
		xrtFree(key);
		if (!ok) return ContentNative_Error(error, pack->id, "routes", unique ? "could not emit route" : "duplicate route path");
	}
	return true;
}

static bool ContentNative_Assemble(ContentNativePlan* plan, const char* plugin, xvalue* sources, char** error)
{
	static const char* const keys[] = {"headers", "sources", "files", "pageFiles", "publicFiles"};
	xvalue* routes = ValueArray(), *symbols = ValueArray(), *fields = ValueArray(), *permissions = ValueArray();
	bool ok = routes && symbols && fields && permissions && ContentNative_CheckDependencies(plan, error);
	for (size_t i = 0; ok && i < plan->packs.Count; i++) {
		const ContentNativePack* pack = xrtArrayGet(&plan->packs, i);
		if (!ContentNative_FilePath(pack->id)) { ok = ContentNative_Error(error, pack->id, "files", "invalid package output directory"); break; }
		const char* path = ValueText(pack->detail, "path");
		xroot root = path ? xrtRootOpen(path) : NULL;
		if (!root) { ok = ContentNative_Error(error, pack->id, "files", "could not open package root"); break; }
		for (size_t j = 0; ok && j < sizeof(keys) / sizeof(*keys); j++)
			ok = ContentNative_CopyFiles(plan, pack, root, keys[j], sources, error);
		ok = ok && ContentNative_EmitMigrations(plan, pack, root, error) && ContentNative_EmitEmbedded(plan, pack, root, plugin, symbols, error) &&
			ContentNative_EmitPage(plan, pack, root, false, error) && ContentNative_EmitPage(plan, pack, root, true, error);
		xrtRootClose(root);
		const xvalue* sharedRoutes = ValueGet(ValueGet(pack->manifest, "native"), "sharedRouteRules");
		if (sharedRoutes && xrtValueType(sharedRoutes) != XVALUE_BOOL)
			ok = ContentNative_Error(error, pack->id, "sharedRouteRules", "expected a boolean");
		if (ValueBoolOf(sharedRoutes)) plan->sharedRouteRules = true;
		ok = ok && ContentNative_EmitConfig(plan, pack, symbols, error) && ContentNative_EmitLifecycle(plan, pack, i, false, error) &&
			ContentNative_CollectDetailKey(plan, pack, fields, error) &&
			ContentNative_EmitRoutes(plan, pack, routes, permissions, error) &&
			ContentNative_EmitPublicRead(plan, pack, error) &&
			ContentNative_EmitReadFields(plan, pack, fields, error) &&
			ContentNative_EmitDetailFields(plan, pack, error) &&
			ContentNative_EmitDetailMissing(plan, pack, error) &&
			ContentNative_EmitListFilters(plan, pack, error) &&
			ContentNative_EmitWriteCallbacks(plan, pack, error);
	}
	for (size_t i = plan->packs.Count; ok && i > 0; i--)
		ok = ContentNative_EmitLifecycle(plan, xrtArrayGet(&plan->packs, i - 1), i - 1, true, error);
	ok = ok && ContentNative_WriteNamedRoutes(plan, permissions) &&
		(!plan->sharedRouteRules || (ValueArrayOwn(sources, xrtValueString(XRT_STR_LITERAL("generated/route_rules.c"))) &&
			ValueArrayOwn(sources, xrtValueString(XRT_STR_LITERAL("generated/route_rules_admin.c")))));
	xrtValueRelease(routes);
	xrtValueRelease(symbols);
	xrtValueRelease(fields);
	xrtValueRelease(permissions);
	return ok && ContentNative_WriteMigrations(plan) && ContentNative_WriteEmbedded(plan) && ContentNative_WriteCallbacks(plan);
}
