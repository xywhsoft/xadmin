#include "revision_internal.h"

RevisionState Revision;

#define REVISION_COLUMNS "id,content_id,revision_no,title,status,category_id,is_draft,action,operator_id,create_time"

static const char* const RevisionSql[] = {
	[REVISION_INSERT] = "INSERT INTO content_revision(content_id,revision_no,title,status,category_id,is_draft,payload_json,action,operator_id,create_time) "
		"VALUES(?1,COALESCE((SELECT revision_no FROM content_revision WHERE content_id=?1 ORDER BY revision_no DESC LIMIT 1),0)+1,"
		"?2,?3,?4,?5,?6,?7,?8,?9)",
	[REVISION_PRUNE] = "DELETE FROM content_revision WHERE content_id=?1 AND revision_no<"
		"(SELECT revision_no FROM content_revision WHERE content_id=?1 ORDER BY revision_no DESC LIMIT 1 OFFSET ?2)",
	[REVISION_DETAIL] = "SELECT " REVISION_COLUMNS ",payload_json FROM content_revision WHERE id=?1",
	[REVISION_PREVIOUS] = "SELECT id FROM content_revision WHERE content_id=?1 AND revision_no<?2 ORDER BY revision_no DESC LIMIT 1",
	[REVISION_TOTALS] = "SELECT COUNT(*),COUNT(DISTINCT content_id),COALESCE(MAX(revision_no),0),COALESCE(MAX(create_time),0) "
		"FROM content_revision",
	[REVISION_ACTIONS] = "SELECT action,COUNT(*),COALESCE(MAX(create_time),0) FROM content_revision "
		"GROUP BY action ORDER BY COUNT(*) DESC,action",
	[REVISION_STATUSES] = "SELECT status,COUNT(*),COALESCE(MAX(create_time),0) FROM content_revision GROUP BY status ORDER BY status",
	[REVISION_CONTENT_LABEL] = "SELECT title FROM content_item WHERE id=?1 AND delete_time=0",
	[REVISION_CATEGORY_LABEL] = "SELECT title,path FROM content_category WHERE id=?1 AND delete_time=0"
};

static bool Revision_PrepareLists(void)
{
	for (unsigned mask = 0; mask < 8; mask++) {
		char sql[360];
		int len = snprintf(sql, sizeof(sql), "SELECT " REVISION_COLUMNS " FROM content_revision WHERE 1%s%s%s "
			"ORDER BY revision_no DESC,id DESC LIMIT ?1",
			mask & 1 ? " AND content_id=?2" : "", mask & 2 ? " AND action=?3" : "", mask & 4 ? " AND status=?4" : "");
		if (len < 0 || len >= sizeof(sql) ||
			sqlite3_prepare_v3(Revision.db, sql, -1, SQLITE_PREPARE_PERSISTENT, &Revision.lists[mask], NULL) != SQLITE_OK) return false;
	}
	return true;
}

bool Revision_Configure(const xvalue* config)
{
	int64 keep = ValueHas(config, "maxSnapshotsPerContent") ? ValueInt(config, "maxSnapshotsPerContent") : 100;
	Revision.keep = Pack_Limit(keep, 0, 1000);
	Revision.listMax = Pack_Limit(ValueInt(config, "maxListRows"), 200, 1000);
	Revision.requestMax = Pack_Limit(ValueInt(config, "maxRequestBytes"), 65536, 262144);
	return true;
}

bool Revision_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	Revision.db = db;
	for (size_t i = 0; i < REVISION_QUERY_COUNT; i++)
		if ((i != REVISION_CATEGORY_LABEL || Content_HasCategory()) &&
			sqlite3_prepare_v3(db, RevisionSql[i], -1, SQLITE_PREPARE_PERSISTENT, &Revision.sql[i], NULL) != SQLITE_OK) return false;
	if (!Revision_PrepareLists() || !Revision_PrepareDiff()) return false;
	char* href = xrtFormat("/admin/view/plugin/%s/pack/content_revision", xid);
	XAdminMenuDecl menu = {.key = "content.revision", .parent_id = Content_PackMenuParent(), .title = "内容版本",
		.type = 1, .open_type = "_component", .href = href, .sort = 250, .visible = true};
	bool ok = href && XAdmin_RegisterMenu(handle, &menu, NULL, NULL) == 0;
	xrtFree(href);
	return ok;
}

void Revision_Stop(void)
{
	for (size_t i = 0; i < REVISION_QUERY_COUNT; i++) sqlite3_finalize(Revision.sql[i]);
	for (size_t i = 0; i < 8; i++) sqlite3_finalize(Revision.lists[i]);
	Revision_FreeDiff();
	memset(&Revision, 0, sizeof(Revision));
}

static const char* Revision_Action(const ContentMutation* mutation)
{
	if (mutation->origin == CONTENT_MUTATION_RESTORE) return "restore";
	if (mutation->origin == CONTENT_MUTATION_IMPORT) return mutation->created ? "import" : "import-update";
	return "save";
}

const char* Revision_AfterWrite(sqlite3* db, const ContentMutation* mutation)
{
	if (mutation->kind != CONTENT_SAVE_ITEM || mutation->origin == CONTENT_MUTATION_WORKFLOW) return NULL;
	if (db != Revision.db || !mutation->after) return "could not read content for revision";
	const xvalue* row = mutation->after;
	size_t bytes;
	char* payload = xrtJsonStringify(ValueGet(row, "data"), false, &bytes);
	sqlite3_stmt* stmt = Revision.sql[REVISION_INSERT];
	bool ok = payload && bytes <= INT32_MAX && Pack_Done(stmt, Pack_BindInt(stmt, 1, mutation->id) &&
		Pack_BindText(stmt, 2, ValueText(row, "title")) && Pack_BindInt(stmt, 3, ValueInt(row, "status")) &&
		Pack_BindInt(stmt, 4, ValueInt(row, "categoryId")) && Pack_BindInt(stmt, 5, ValueBool(row, "isDraft")) &&
		sqlite3_bind_text(stmt, 6, payload, (int)bytes, SQLITE_STATIC) == SQLITE_OK &&
		Pack_BindText(stmt, 7, Revision_Action(mutation)) && Pack_BindInt(stmt, 8, ValueInt(mutation->session, "id")) &&
		Pack_BindInt(stmt, 9, xrtNow())) && sqlite3_changes(db) == 1;
	xrtFree(payload);
	if (!ok) return "could not record content revision";
	if (Revision.keep > 0) {
		stmt = Revision.sql[REVISION_PRUNE];
		ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, mutation->id) && Pack_BindInt(stmt, 2, Revision.keep - 1));
	}
	return ok ? NULL : "could not prune content revisions";
}

bool Revision_ReadSummary(xvalue* row, sqlite3_stmt* stmt)
{
	static const char* const columns[] = {
		"id", "contentId", "revisionNo", "title", "status", "categoryId", "isDraft", "action", "operatorId", "createTime"
	};
	return Pack_ReadColumns(row, stmt, columns, 10, 0x88) && ValueSetBool(row, "isDraft", sqlite3_column_int(stmt, 6) != 0) &&
		Pack_SetTime(row, "createTimeText", sqlite3_column_int64(stmt, 9));
}

xvalue* Revision_Load(int64 id)
{
	sqlite3_stmt* stmt = Revision.sql[REVISION_DETAIL];
	xvalue* row = NULL;
	if (id > 0 && Pack_BindInt(stmt, 1, id) && sqlite3_step(stmt) == SQLITE_ROW) {
		row = ValueObject();
		const char* payload = (const char*)sqlite3_column_text(stmt, 10);
		size_t size = sqlite3_column_bytes(stmt, 10);
		xvalue* data = payload ? xrtJsonParse(xrtStrViewN(payload, size)) : NULL;
		bool ok = row && Revision_ReadSummary(row, stmt) && ValueSetText(row, "payloadJson", payload ? payload : "{}") &&
			(!data || ValueSetRef(row, "data", data));
		xrtValueRelease(data);
		if (!ok) { xrtValueRelease(row); row = NULL; }
	}
	Pack_Reset(stmt);
	return row;
}

int64 Revision_Previous(const xvalue* target)
{
	sqlite3_stmt* stmt = Revision.sql[REVISION_PREVIOUS];
	bool ok = Pack_BindInt(stmt, 1, ValueInt(target, "contentId")) && Pack_BindInt(stmt, 2, ValueInt(target, "revisionNo")) &&
		sqlite3_step(stmt) == SQLITE_ROW;
	int64 id = ok ? sqlite3_column_int64(stmt, 0) : 0;
	Pack_Reset(stmt);
	return id;
}
