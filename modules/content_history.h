/* Revision reads return one snapshot at a time. A restore appends a new revision
 * through the regular save path. Restoring a deleted row keeps its original id. */
static xvalue* Content_RevisionSpec(const char* xid, int64 revision, bool deleted)
{
	sqlite3_stmt* q = NULL;
	xvalue* result = NULL;
	if (Content_IsValidXid(xid) && revision > 0 && sqlite3_prepare_v2(G_DB,
		"SELECT r.spec_json FROM content_model m JOIN content_model_revision r ON r.model_id=m.id "
		"WHERE m.xid=? AND r.revision=? AND (m.status='deleted')=? AND (m.status<>'deleted' OR r.revision=m.current_revision)",
		-1, &q, NULL) == SQLITE_OK) {
		Content_BindText(q, 1, xid);
		sqlite3_bind_int64(q, 2, revision);
		sqlite3_bind_int(q, 3, deleted);
		if (sqlite3_step(q) == SQLITE_ROW)
			result = JsonParseN((const char*)sqlite3_column_text(q, 0), sqlite3_column_bytes(q, 0));
	}
	sqlite3_finalize(q);
	return result;
}

static xvalue* Content_DeletedModels(void)
{
	sqlite3_stmt* q = NULL;
	xvalue* rows = ValueArray();
	bool ok = rows && sqlite3_prepare_v2(G_DB,
		"SELECT xid,current_revision FROM content_model WHERE status='deleted' ORDER BY update_time DESC", -1, &q, NULL) == SQLITE_OK;
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(q)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = row && ValueSetText(row, "xid", (const char*)sqlite3_column_text(q, 0)) &&
			ValueSetInt(row, "revision", sqlite3_column_int(q, 1)) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	sqlite3_finalize(q);
	if (!ok || rc != SQLITE_DONE) { xrtValueRelease(rows); return NULL; }
	return rows;
}

static xvalue* Content_Undelete(const char* xid, int64 revision, str* error)
{
	if (!ContentDB_BeginImmediate()) return NULL;
	xvalue* spec = Content_RevisionSpec(xid, revision, true);
	const char* plugin = ValueText(spec, "generatedPluginXid");
	sqlite3_stmt* q = NULL;
	int64 id = 0, now = XAdmin_UnixNowUs();
	bool ok = spec && Content_SpecValidate(spec, error) && Content_TargetAvailable(xid, plugin && *plugin ? plugin : xid) &&
		sqlite3_prepare_v2(G_DB, "UPDATE content_model SET status='active',update_time=? "
			"WHERE xid=? AND status='deleted' AND current_revision=? RETURNING id", -1, &q, NULL) == SQLITE_OK &&
		sqlite3_bind_int64(q, 1, now) == SQLITE_OK && sqlite3_bind_text(q, 2, xid, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_int64(q, 3, revision) == SQLITE_OK && sqlite3_step(q) == SQLITE_ROW;
	if (ok) {
		id = sqlite3_column_int64(q, 0);
		ok = sqlite3_step(q) == SQLITE_DONE;
	}
	sqlite3_finalize(q);
	ok = ok && Content_SyncModelCapabilities(id, spec, now);
	xrtValueRelease(spec);
	/* Read the restored row in this transaction so a failed read also rolls back its pack links. */
	xvalue* model = ok ? Content_GetModelByXid(xid) : NULL;
	if (model && ValueInt(model, "id") == id && ValueInt(model, "currentRevision") == revision &&
		!strcmp(ValueText(model, "status"), "active") && ContentDB_Commit()) return model;
	if (!sqlite3_get_autocommit(G_DB)) ContentDB_Rollback();
	xrtValueRelease(model);
	return NULL;
}

/* Preview reuses the generator's column planner, including fields supplied by packs.
 * No package is published and the private DB is opened read-only, if present. */
static bool Content_PreviewColumns(xvalue* migrations, const char* plugin)
{
	/* A disabled or not-yet-discovered plugin may already have a private DB. */
	if (!Content_IsValidXid(plugin) || !strcmp(plugin, ".") || !strcmp(plugin, "..")) return false;
	char *dataPath = NULL, *dbPath = NULL;
	Plugin_DataPaths(plugin, &dataPath, &dbPath);
	sqlite3* db = NULL;
	bool ok = dbPath && (!xrtPathExists(dbPath) ||
		sqlite3_open_v2(dbPath, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
	xrtFree(dataPath);
	xrtFree(dbPath);
	if (db && ok) {
		sqlite3_stmt* q = NULL;
		ok = sqlite3_prepare_v2(db, "SELECT 1 FROM sqlite_master LIMIT 1", -1, &q, NULL) == SQLITE_OK;
		if (ok) { int rc = sqlite3_step(q); ok = rc == SQLITE_ROW || rc == SQLITE_DONE; }
		sqlite3_finalize(q);
	}
	for (size_t i = 0; ok && i < ValueCount(migrations); i++) {
		xvalue* item = xrtValueArrayGet(migrations, i);
		const char* type = NULL;
		bool exists = db && sqlite3_table_column_metadata(db, NULL, "content_item", ValueText(item, "column"),
			&type, NULL, NULL, NULL, NULL) == SQLITE_OK;
		bool matches = exists && type && xrtStrCaseEqual(xrtStrView(type), xrtStrView(ValueText(item, "affinity")));
		ok = ValueSetText(item, "action", !exists ? "add" : matches ? "keep" : "conflict");
		if (exists && type) ok = ok && ValueSetText(item, "currentType", type);
	}
	if (db) sqlite3_close(db);
	return ok;
}

static void Content_PreviewModel(xvalue* spec, xvalue* advisor)
{
	if (!advisor || ValueInt(advisor, "errorCount")) return;
	const char* plugin = ValueText(spec, "generatedPluginXid");
	if (!plugin || !*plugin) plugin = ValueText(spec, "xid");
	ContentNativePlan plan = {.preview = true};
	char* error = NULL;
	xvalue* sources = ValueArray(), *migrations = ValueArray();
	bool ok = sources && migrations && ContentNative_Collect(&plan, ValueGet(spec, "capabilities"), &error);
	bool native = !plan.hasLegacy && ContentCore_Eligible(spec);
	ValueSetText(advisor, "engine", native ? "native-core" : "managed-compat");
	if (ok && !native && ContentCore_RequiresNative(spec)) {
		error = xrtStrDup("ordered review, themes and site composition require native-core");
		ok = false;
	}
	if (ok && native && plan.packs.Count) {
		ok = ContentNative_AppendFields(&plan, spec, &error) && Content_SpecValidate(spec, &error);
		/* Only previews may release the request lock. Bound extra plans retaining package files. */
		static unsigned active;
		bool parallel = ok && active < 8;
		if (parallel) { active++; xrtMutexUnlock(G_RequestLock); }
		if (ok) ok = ContentNative_Assemble(&plan, plugin, sources, &error);
		if (parallel) { xrtMutexLock(G_RequestLock); active--; }
	}
	if (ok && native) {
		char* output = ContentCore_BuildModel(spec, plugin, ValueText(spec, "title"), ValueText(spec, "title"), migrations, &plan);
		ok = output && Content_PreviewColumns(migrations, plugin);
		xrtFree(output);
		ValueSetRef(advisor, "columns", migrations);
		ValueSetRef(advisor, "sources", sources);
		for (size_t i = 0; ok && i < ValueCount(migrations); i++) {
			xvalue* col = xrtValueArrayGet(migrations, i);
			if (!strcmp(ValueText(col, "action"), "conflict")) {
				error = xrtFormat("列 %s 类型不兼容，请指定新存储键或迁移数据", ValueText(col, "column"));
				ok = false;
			}
		}
	} else if (ok && (plan.hasNativeOnly || ContentCore_PrivateField(spec))) ok = false;
	if (!ok) {
		ValueSetText(advisor, "status", "error");
		ValueSetInt(advisor, "errorCount", 1);
		ValueArrayOwn(ValueGet(advisor, "items"), Content_CreateAdvisorItem("error", error ? error : "无法生成迁移计划", NULL));
	}
	xrtFree(error);
	xrtValueRelease(migrations);
	xrtValueRelease(sources);
	ContentNative_Release(&plan);
}
