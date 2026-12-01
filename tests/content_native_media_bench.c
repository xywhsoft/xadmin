/* Appended to media_read.c in the disposable plugin used by the benchmark. */
static xvalue* MediaBench_Read(ContentPublicQuery* query, int refParam, int limitParam)
{
	xvalue* rows = ValueArray();
	sqlite3_stmt* stmt = query->statement;
	bool bound = rows && Pack_BindInt(stmt, refParam, 100) && Pack_BindInt(stmt, limitParam, 20);
	if (bound && Content_RunPublicQuery(query, NULL, NULL, Media_ReadList, rows)) return rows;
	if (!bound) Pack_Reset(stmt);
	xrtValueRelease(rows);
	return NULL;
}

void MediaBench_List(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	const char* sql = "SELECT m.id,m.attachment_xid,m.title,m.url,m.mime,m.ext,m.size,m.width,m.height,m.status,m.create_time,m.update_time,"
		"(SELECT COUNT(*) FROM (SELECT content_id FROM content_media_ref INDEXED BY idx_media_ref_public "
		"WHERE media_id=m.id AND content_id>0 ORDER BY id LIMIT :refs) r "
		"CROSS JOIN content_item ON content_item.id=r.content_id WHERE content_item.delete_time=0 AND content_item.is_draft=0 AND content_item.status>=1) "
		"FROM content_media m WHERE m.status=1 AND m.delete_time=0 "
		"AND (NOT EXISTS(SELECT 1 FROM content_media_ref WHERE media_id=m.id AND content_id>0) OR EXISTS("
		"SELECT 1 FROM (SELECT content_id FROM content_media_ref INDEXED BY idx_media_ref_public "
		"WHERE media_id=m.id AND content_id>0 ORDER BY id LIMIT :refs) r "
		"CROSS JOIN content_item ON content_item.id=r.content_id WHERE content_item.delete_time=0 AND content_item.is_draft=0 AND content_item.status>=1)) "
		"ORDER BY m.id DESC LIMIT :limit";
	ContentPublicQuery manual = {0};
	bool ok = sqlite3_prepare_v3(Media.db, sql, -1, SQLITE_PREPARE_PERSISTENT, &manual.statement, NULL) == SQLITE_OK;
	int handRefs = ok ? sqlite3_bind_parameter_index(manual.statement, ":refs") : 0;
	int handLimit = ok ? sqlite3_bind_parameter_index(manual.statement, ":limit") : 0;
	xvalue* actual = ok ? MediaBench_Read(&Media.publicList, Media.listRefParam, Media.listLimitParam) : NULL;
	xvalue* expected = ok ? MediaBench_Read(&manual, handRefs, handLimit) : NULL;
	char* a = actual ? xrtJsonStringify(actual, false, NULL) : NULL;
	char* b = expected ? xrtJsonStringify(expected, false, NULL) : NULL;
	ok = ok && a && b && !strcmp(a, b) && ValueCount(actual) == 20 &&
		ValueInt(xrtValueArrayGet(actual, 0), "id") == 19975 && ValueInt(xrtValueArrayGet(actual, 0), "refCount") == 1;
	xrtFree(a);
	xrtFree(b);
	xrtValueRelease(actual);
	xrtValueRelease(expected);

	const int iterations = 300;
	int64 elapsed[2] = {0}, vm[2] = {0};
	int sorts[2] = {0}, reprepares[2] = {0};
	if (ok) {
		ContentPublicQuery* paths[] = {&Media.publicList, &manual};
		int refParams[] = {Media.listRefParam, handRefs}, limitParams[] = {Media.listLimitParam, handLimit};
		int order = (int)(Pack_Query(req, "sample", 0) & 1);
		for (int pass = 0; ok && pass < 2; pass++) {
			int path = pass ^ order;
			sqlite3_stmt* stmt = paths[path]->statement;
			sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 1);
			sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 1);
			sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 1);
			double start = xrtTimer();
			for (int i = 0; ok && i < iterations; i++) {
				xvalue* rows = MediaBench_Read(paths[path], refParams[path], limitParams[path]);
				ok = ValueCount(rows) == 20;
				xrtValueRelease(rows);
			}
			elapsed[path] = (int64)((xrtTimer() - start) * 1000000);
			vm[path] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 1);
			sorts[path] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 1);
			reprepares[path] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 1);
		}
		ok = ok && vm[0] == vm[1] && vm[0] > 0 && !sorts[0] && !sorts[1] && !reprepares[0] && !reprepares[1];
	}
	sqlite3_finalize(manual.statement);
	xvalue* reply = ValueObject();
	bool recorded = reply && ValueSetInt(reply, "iterations", iterations) && ValueSetInt(reply, "generatedUs", elapsed[0]) &&
		ValueSetInt(reply, "handwrittenUs", elapsed[1]) && ValueSetInt(reply, "vm", vm[0]) && ValueSetInt(reply, "handVM", vm[1]) &&
		ValueSetInt(reply, "sorts", sorts[0]) && ValueSetInt(reply, "handSorts", sorts[1]) &&
		ValueSetInt(reply, "reprepares", reprepares[0]) && ValueSetInt(reply, "handReprepares", reprepares[1]);
	Pack_Reply(resp, 200, reply, ok && recorded, ok && recorded ? NULL : "generated and handwritten media lists differ");
}
