#ifndef XADMIN_CONTENT_MUTATION_H
#define XADMIN_CONTENT_MUTATION_H

const char* const* Content_ModelFieldNames(void)
{
	return CONTENT_FIELD_NAMES;
}

xvalue* Content_EditMutationData(ContentMutation* mutation)
{
	if (!mutation->preparedData) mutation->preparedData = xrtValueDeepClone(mutation->data);
	if (mutation->preparedData) mutation->data = mutation->preparedData;
	return mutation->preparedData;
}

#if CONTENT_PACK_PREPARE_WRITE
static void Content_ReleasePreparedData(ContentMutation* mutation, const xvalue* input)
{
	xrtValueRelease(mutation->preparedData);
	mutation->preparedData = NULL;
	mutation->data = input;
}
#endif

int64 Content_InputStatus(const xvalue* data)
{
	const xvalue* status = ValueGet(data, CONTENT_STATUS_FIELD);
	int64 value = 0;
	bool boolean;
	if (xrtValueGetBool(status, &boolean)) return boolean;
	if (!xrtValueGetInt(status, &value)) Core_ParseInteger(ValueTextOf(status), &value);
	return value;
}

bool Content_MutationAllowed(const ContentMutation* mutation)
{
	return ValueInt(mutation->session, "authLevel") >=
		(mutation->kind == CONTENT_SAVE_ITEM && mutation->id <= 0 ? CONTENT_CREATE_LEVEL : CONTENT_MANAGE_LEVEL);
}

static void Content_NormalizeMutation(ContentMutation* mutation)
{
	if (mutation->categoryId < 0 || !CONTENT_HAS_CATEGORY) mutation->categoryId = 0;
	if (mutation->draft || mutation->status < 0) mutation->status = 0;
#if CONTENT_PACK_STATE_WRITES
	else if (mutation->stateWrite) {
		if (mutation->status > CONTENT_PUBLISH_STATUS) mutation->status = CONTENT_PUBLISH_STATUS;
	}
#endif
	else if (!CONTENT_HAS_STATUS || mutation->status > CONTENT_PUBLISH_STATUS) mutation->status = CONTENT_PUBLISH_STATUS;
}

static bool Content_BindMutation(sqlite3_stmt* stmt, ContentMutation* mutation)
{
	mutation->error = Core_CheckFields(CONTENT_VALIDATORS, mutation->data);
	if (mutation->error) return false;
	const xvalue* title = ValueGet(mutation->data, CONTENT_TITLE_FIELD);
	const char* titleText = ValueTextOf(title);
	int64 writtenTime = CONTENT_AUDIT_TIME ? mutation->time : 0;
	return (!CONTENT_REQUIRE_TITLE || mutation->draft || (titleText && Core_HasValue(title))) &&
		sqlite3_bind_text(stmt, 1, titleText ? titleText : "", -1, SQLITE_TRANSIENT) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 2, mutation->status) == SQLITE_OK && sqlite3_bind_int(stmt, 3, mutation->draft) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 4, writtenTime) == SQLITE_OK && Content_BindFields(stmt, mutation->data, mutation->draft) &&
		(!CONTENT_HAS_CATEGORY || sqlite3_bind_int64(stmt, CONTENT_FIELD_COUNT + 5, mutation->categoryId) == SQLITE_OK);
}

bool Content_PrepareMutationPreview(sqlite3_stmt** stmt)
{
	/* The first eight result columns match the admin field reader's layout. */
	sqlite3_str* sql = sqlite3_str_new(G_Content.db);
	sqlite3_str_appendall(sql, "SELECT 0,?1,?2,?3,?4,?4,");
#if CONTENT_HAS_CATEGORY
	sqlite3_str_appendf(sql, "?%d,0", CONTENT_FIELD_COUNT + 5);
#else
	sqlite3_str_appendall(sql, "0,0");
#endif
	for (int i = 0; i < CONTENT_FIELD_COUNT; i++) sqlite3_str_appendf(sql, ",?%d", i + 5);
	char* text = sqlite3_str_finish(sql);
	bool ok = text && Core_Prepare(G_Content.db, stmt, text);
	sqlite3_free(text);
	return ok;
}

xvalue* Content_PreviewMutation(sqlite3_stmt* stmt, ContentMutation* mutation)
{
	xvalue* data = ValueObject();
	Content_NormalizeMutation(mutation);
	bool ok = data && Content_BindMutation(stmt, mutation) && sqlite3_step(stmt) == SQLITE_ROW &&
		Content_ReadFields(data, stmt, CONTENT_PROJECT_ADMIN);
	Core_Reset(stmt);
	if (ok) return data;
	xrtValueRelease(data);
	return NULL;
}

static bool Content_StoreItem(ContentMutation* mutation)
{
	sqlite3_stmt* stmt = mutation->created ? G_Content.insert : G_Content.update;
	bool ok = Content_BindMutation(stmt, mutation) &&
		(mutation->created || sqlite3_bind_int64(stmt, CONTENT_FIELD_COUNT + 5 + CONTENT_HAS_CATEGORY, mutation->id) == SQLITE_OK);
	if (ok) {
		ok = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(G_Content.db) == 1;
		if (ok && mutation->created) mutation->id = sqlite3_last_insert_rowid(G_Content.db);
		if (!ok) mutation->error = mutation->created ? "content save failed" : "content not found or update failed";
	} else if (!mutation->error) mutation->error = "invalid content data";
	Core_Reset(stmt);
	return ok;
}

#if CONTENT_PACK_STATE_WRITES
bool Content_PrepareStateWrite(ContentStateWrite* update, const char* timestampField)
{
	const ContentModelColumn* column = Content_ModelColumns();
	if (timestampField) {
		for (; column->name && strcmp(column->name, timestampField); column++) {}
		if (!column->name || strncmp(column->column, "f_", 2) ||
			(column->storage != CONTENT_VALUE_INTEGER && column->storage != CONTENT_VALUE_TEXT)) return false;
	}
	/* The column name comes from the validated model compiled into the plugin. */
	const char* base = "UPDATE content_item SET status=?1,is_draft=?2,update_time=?3,"
		"publish_time=CASE WHEN publish_time=0 AND ?2=0 AND ?1>=%d THEN ?3 ELSE publish_time END";
	char* prefix = sqlite3_mprintf(base, CONTENT_PUBLISH_STATUS);
	char* sql = prefix && timestampField ? sqlite3_mprintf("%s,\"%w\"=coalesce(?5,\"%w\") WHERE id=?4 AND delete_time=0",
		prefix, column->column, column->column) : prefix ? sqlite3_mprintf("%s WHERE id=?4 AND delete_time=0", prefix) : NULL;
	bool ok = sql && Core_Prepare(G_Content.db, &update->statement, sql);
	if (ok) update->field = timestampField ? column->name : NULL;
	sqlite3_free(sql);
	sqlite3_free(prefix);
	return ok;
}

static bool Content_StoreState(ContentMutation* mutation)
{
#if CONTENT_PACK_PREPARE_WRITE
	/* A policy may edit the model while validating publication. Only then
	 * do we need the existing full write path. */
	if (mutation->preparedData) {
		if (mutation->stateTimestamp > 0 &&
			!ValueSetInt(mutation->preparedData, mutation->stateWrite->field, mutation->stateTimestamp)) {
			mutation->error = "could not set content timestamp";
			return false;
		}
		return Content_StoreItem(mutation);
	}
#endif
	sqlite3_stmt* stmt = mutation->stateWrite->statement;
	bool ok = sqlite3_bind_int64(stmt, 1, mutation->status) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 2, mutation->draft) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 3, mutation->time) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 4, mutation->id) == SQLITE_OK &&
		(!mutation->stateTimestamp || sqlite3_bind_int64(stmt, 5, mutation->stateTimestamp) == SQLITE_OK) &&
		sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(G_Content.db) == 1;
	Core_Reset(stmt);
	if (!ok) mutation->error = "content not found or state update failed";
	return ok;
}
#endif

static bool Content_RemoveItem(ContentMutation* mutation)
{
	sqlite3_stmt* stmt = G_Content.remove;
	bool ok = sqlite3_bind_int64(stmt, 1, mutation->id) == SQLITE_OK &&
		(!CONTENT_SOFT_DELETE || sqlite3_bind_int64(stmt, 2, mutation->time) == SQLITE_OK) &&
		sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(G_Content.db) == 1;
	Core_Reset(stmt);
	if (!ok) mutation->error = "content not found or delete failed";
	return ok;
}

static bool Content_RunMutation(ContentMutation* mutation, ContentMutationBatch* batch)
{
	bool save = mutation->kind == CONTENT_SAVE_ITEM;
#if CONTENT_PACK_STATE_WRITES
	bool state = mutation->stateWrite != NULL;
#else
	const bool state = false;
#endif
	mutation->error = NULL;
	mutation->before = mutation->after = NULL;
	mutation->becamePublic = false;
	mutation->fields = NULL;
	mutation->fieldCount = 0;
	mutation->created = save && mutation->id <= 0;
	if ((save && !state && (!mutation->data || xrtValueType(mutation->data) != XVALUE_OBJECT)) ||
		(!save && (mutation->kind != CONTENT_REMOVE_ITEM || mutation->id <= 0))) {
		mutation->error = "invalid content data";
		return false;
	}
	Content_NormalizeMutation(mutation);
	mutation->time = (state || !save || CONTENT_AUDIT_TIME || CONTENT_PACK_TRANSACTION || CONTENT_PACK_AFTER_COMMIT) ? XAdmin_UnixNowUs() : 0;
	if (!batch && !sqlite3_get_autocommit(G_Content.db)) {
		mutation->error = "content mutation requires an idle connection";
		return false;
	}

#if CONTENT_PACK_PREPARE_WRITE
	const xvalue* input = mutation->data;
	mutation->preparedData = NULL;
#if CONTENT_PACK_STATE_WRITES
	xvalue* stateRow = NULL;
	if (state) {
		int status;
		stateRow = Content_ReadModelItem(mutation->id, &status);
		if (!stateRow) {
			mutation->error = status == 404 ? "content not found" : "could not read content for policy";
			return false;
		}
		mutation->data = ValueGet(stateRow, "data");
	}
#endif
	mutation->error = Content_PreparePackWrite(G_Content.db, mutation);
#if CONTENT_PACK_STATE_WRITES
	if (state && !mutation->error && mutation->preparedData && !ValueHas(mutation->preparedData, CONTENT_TITLE_FIELD) &&
		!ValueSetRef(mutation->preparedData, CONTENT_TITLE_FIELD, ValueGet(stateRow, "title")))
		mutation->error = "could not prepare content state update";
#endif
	if (mutation->error) {
		if (batch && sqlite3_get_autocommit(G_Content.db)) batch->failed = true;
		Content_ReleasePreparedData(mutation, input);
#if CONTENT_PACK_STATE_WRITES
		xrtValueRelease(stateRow);
#endif
		return false;
	}
#endif
	if ((batch && sqlite3_get_autocommit(G_Content.db)) ||
		((batch || CONTENT_PACK_TRANSACTION) && !Core_Exec(G_Content.db, batch ? "SAVEPOINT content_batch_row" : "BEGIN IMMEDIATE"))) {
		mutation->error = "could not begin content transaction";
		if (batch) batch->failed = true;
#if CONTENT_PACK_PREPARE_WRITE
		Content_ReleasePreparedData(mutation, input);
#if CONTENT_PACK_STATE_WRITES
		xrtValueRelease(stateRow);
#endif
#endif
		return false;
	}
	int64 originalId = mutation->id;
#if CONTENT_PACK_TRANSACTION
#if CONTENT_PACK_WRITE_SNAPSHOTS
	mutation->fields = CONTENT_WRITE_FIELDS;
	mutation->fieldCount = sizeof(CONTENT_WRITE_FIELDS) / sizeof(*CONTENT_WRITE_FIELDS);
#if CONTENT_PACK_BEFORE_SNAPSHOT
	if (!mutation->created) {
		int status;
		mutation->before =
#if CONTENT_PACK_STATE_WRITES && CONTENT_PACK_PREPARE_WRITE
			stateRow ? xrtValueRetain(stateRow) :
#endif
			Content_ReadModelItem(mutation->id, &status);
		if (!mutation->before) mutation->error = status == 404 ? "content not found" : "could not read previous content";
	}
#endif
#endif
	if (!mutation->error) mutation->error = Content_BeforePackWrite(G_Content.db, mutation);
#endif
	bool ok = false;
	if (!mutation->error) {
#if CONTENT_PACK_STATE_WRITES
		if (state) ok = Content_StoreState(mutation);
		else
#endif
		ok = save ? Content_StoreItem(mutation) : Content_RemoveItem(mutation);
	}
#if CONTENT_PACK_TRANSACTION
#if CONTENT_PACK_WRITE_SNAPSHOTS
	if (ok && save) {
		int status;
		mutation->after = Content_ReadModelItem(mutation->id, &status);
		if (!mutation->after) mutation->error = "could not read saved content";
		else mutation->becamePublic = !ValueBool(mutation->after, "isDraft") &&
			ValueInt(mutation->after, "status") >= CONTENT_PUBLISH_STATUS &&
			(mutation->created || (mutation->before &&
				(ValueBool(mutation->before, "isDraft") || ValueInt(mutation->before, "status") < CONTENT_PUBLISH_STATUS)));
	}
#endif
	if (ok && !mutation->error) mutation->error = Content_AfterPackWrite(G_Content.db, mutation);
	ok = ok && !mutation->error;
#endif
	if (batch) {
		if (ok) ok = Core_Exec(G_Content.db, "RELEASE content_batch_row");
		else if (!Core_Exec(G_Content.db, "ROLLBACK TO content_batch_row") ||
			!Core_Exec(G_Content.db, "RELEASE content_batch_row")) batch->failed = true;
		if (!ok && !mutation->error) {
			batch->failed = true;
			mutation->error = "could not commit content row";
		}
		if (!ok) mutation->id = originalId;
	}
#if CONTENT_PACK_TRANSACTION
	else {
		if (ok && !Core_Exec(G_Content.db, "COMMIT")) {
			mutation->error = "could not commit content transaction";
			ok = false;
		}
		if (!ok) {
			Core_Exec(G_Content.db, "ROLLBACK");
			mutation->id = originalId;
		}
	}
#endif
#if CONTENT_PACK_AFTER_COMMIT
	if (ok && batch) {
		ContentMutation* event = &batch->events[batch->count++];
		*event = *mutation;
		event->data = xrtValueRetain(mutation->data);
		event->preparedData = NULL;
		mutation->before = mutation->after = NULL;
	} else if (ok) Content_AfterPackCommit(G_Content.db, mutation);
#endif
#if CONTENT_PACK_WRITE_SNAPSHOTS
	xrtValueRelease((xvalue*)mutation->before);
	xrtValueRelease((xvalue*)mutation->after);
	mutation->before = mutation->after = NULL;
#endif
#if CONTENT_PACK_PREPARE_WRITE
	Content_ReleasePreparedData(mutation, input);
#if CONTENT_PACK_STATE_WRITES
	xrtValueRelease(stateRow);
#endif
#endif
	return ok;
}

bool Content_ApplyMutation(ContentMutation* mutation)
{
	return Content_RunMutation(mutation, NULL);
}

bool Content_BeginMutationBatch(ContentMutationBatch* batch, size_t capacity)
{
	memset(batch, 0, sizeof(*batch));
#if CONTENT_PACK_AFTER_COMMIT
	if (capacity && (capacity > SIZE_MAX / sizeof(*batch->events) ||
		!(batch->events = xrtMalloc(capacity * sizeof(*batch->events))))) return false;
#endif
	if (!Core_Exec(G_Content.db, "BEGIN IMMEDIATE")) {
		xrtFree(batch->events);
		batch->events = NULL;
		return false;
	}
	batch->active = true;
	batch->capacity = capacity;
	return true;
}

bool Content_ApplyBatchMutation(ContentMutationBatch* batch, ContentMutation* mutation)
{
	if (!batch->active || batch->failed || (CONTENT_PACK_AFTER_COMMIT && batch->count >= batch->capacity)) {
		mutation->error = "content batch is not writable";
		return false;
	}
	return Content_RunMutation(mutation, batch);
}

#if CONTENT_PACK_STATE_WRITES
bool Content_ApplyStateMutation(ContentMutationBatch* batch, ContentMutation* mutation,
	const ContentStateWrite* update, int64 timestamp)
{
	if (!update || !update->statement || mutation->kind != CONTENT_SAVE_ITEM || mutation->id <= 0 ||
		timestamp < 0 || (timestamp > 0 && !update->field)) {
		mutation->error = "invalid content state update";
		return false;
	}
	mutation->stateWrite = update;
	mutation->stateTimestamp = timestamp;
	bool ok = Content_ApplyBatchMutation(batch, mutation);
	mutation->stateWrite = NULL;
	mutation->stateTimestamp = 0;
	return ok;
}
#endif
bool Content_EndMutationBatch(ContentMutationBatch* batch, bool commit)
{
	if (!batch->active) return false;
	bool ok = commit && !batch->failed && Core_Exec(G_Content.db, "COMMIT");
	if (!ok && !sqlite3_get_autocommit(G_Content.db)) Core_Exec(G_Content.db, "ROLLBACK");
	batch->active = false;
#if CONTENT_PACK_AFTER_COMMIT
	for (size_t i = 0; i < batch->count; i++) {
		ContentMutation* event = &batch->events[i];
		if (ok) Content_AfterPackCommit(G_Content.db, event);
		xrtValueRelease((xvalue*)event->data);
		xrtValueRelease((xvalue*)event->before);
		xrtValueRelease((xvalue*)event->after);
	}
	xrtFree(batch->events);
	batch->events = NULL;
#endif
	return ok;
}

#endif
