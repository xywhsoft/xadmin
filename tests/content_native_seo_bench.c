/* Included by the disposable benchmark plugin after list.inc. */
static bool SeoBench_Read(sqlite3_stmt* stmt, int page, bool handwritten, xvalue* rows)
{
	const int limit = 10;
	bool bound = handwritten ?
		sqlite3_bind_int64(stmt, 1, -1) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 2, -1) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 3, "", -1, SQLITE_STATIC) == SQLITE_OK :
		Content_BindList(stmt, -1, -1, "", NULL, true, 0);
	bool ok = bound && sqlite3_bind_int64(stmt, 4, limit) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 5, page * limit) == SQLITE_OK && Content_CollectPublicItems(stmt, rows);
	Core_Reset(stmt);
	return ok && ValueCount(rows) == limit;
}

static void SeoBench_List(XS_ServerObject server, XS_HostObject host, XS_RequestObject req,
	XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	static const char* sql =
		"SELECT content_item.id,content_item.title,content_item.status,content_item.is_draft,content_item.create_time,"
		"content_item.update_time,content_item.category_id,content_item.publish_time,content_item.f_summary,"
		"content_item.f_seo_title,content_item.f_seo_keywords,content_item.f_seo_description,"
		"seo.seo_title,seo.seo_keywords,seo.seo_description,seo.canonical FROM content_item "
		"LEFT JOIN content_seo_meta AS seo ON seo.content_id=content_item.id AND seo.status=1 AND seo.delete_time=0 "
		"WHERE content_item.delete_time=0 AND content_item.is_draft=0 AND content_item.status>=1 "
		"AND (?1<0 OR content_item.status=?1) AND (?2<0 OR content_item.is_draft=?2) "
		"AND (?3='' OR instr(lower(content_item.title),lower(?3))>0 "
		"OR instr(lower(ifnull(CAST(content_item.f_summary AS TEXT),'')),lower(?3))>0) "
		"ORDER BY content_item.update_time DESC,content_item.id DESC LIMIT ?4 OFFSET ?5";
	sqlite3_stmt* native = G_Content.lists[CONTENT_LIST_PUBLIC][4][0], *manual = NULL;
	bool ok = Core_Prepare(G_Content.db, &manual, sql);
	for (int page = 0; ok && page < 20; page++) {
		xvalue* actual = ValueArray(), *expected = ValueArray();
		ok = actual && expected && SeoBench_Read(native, page, false, actual) &&
			SeoBench_Read(manual, page, true, expected) && xrtValueEqual(actual, expected);
		xrtValueRelease(actual);
		xrtValueRelease(expected);
	}

	const int batches = 200;
	int first = (int)(Core_QueryInteger(req, "sample", 0) & 1), steps[2] = {0}, scans[2] = {0}, sorts = 0, reprepare = 0;
	int64 elapsed[2] = {0};
	for (int pass = 0; ok && pass < 2; pass++) {
		int mode = (first + pass) & 1;
		sqlite3_stmt* stmt = mode ? manual : native;
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 1);
		sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 1);
		uint64 start = XAdmin_MonotonicUs();
		for (int i = 0; ok && i < batches; i++) {
			xvalue* rows = ValueArray();
			ok = rows && SeoBench_Read(stmt, i % 20, mode != 0, rows);
			xrtValueRelease(rows);
		}
		elapsed[mode] = (int64)(XAdmin_MonotonicUs() - start);
		steps[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 0);
		scans[mode] = sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 0);
		sorts += sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 0);
		reprepare += sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 0);
	}
	sqlite3_finalize(manual);
	ok = ok && steps[0] == steps[1] && scans[0] == scans[1] && scans[0] <= batches * 200 && !sorts && !reprepare;
	xvalue* result = Core_Result(ok ? NULL : "SEO list projections differ");
	if (result) {
		ValueSetInt(result, "batches", batches);
		ValueSetInt(result, "vmSteps", steps[0]);
		ValueSetInt(result, "handwrittenVmSteps", steps[1]);
		ValueSetInt(result, "scanSteps", scans[0]);
		ValueSetInt(result, "sorts", sorts);
		ValueSetInt(result, "reprepares", reprepare);
		ValueSetInt(result, "generatedUs", elapsed[0]);
		ValueSetInt(result, "handwrittenUs", elapsed[1]);
	}
	Core_Reply(resp, 200, result);
}
