static xvalue* Content_ReadDetail(sqlite3_stmt* statement, int64 id, bool publicOnly, int* status)
{
	return Content_ReadStoredItem(statement, id, publicOnly ? CONTENT_PROJECT_DETAIL : CONTENT_PROJECT_ADMIN, status);
}

static void Content_Detail(XS_RequestObject req, XS_ResponseObject resp, xvalue* session, bool admin, bool html,
	const char* key)
{
	if (xsReqMethodID(req) != XHTTP_METHOD_GET && xsReqMethodID(req) != XHTTP_METHOD_HEAD) {
		Content_ReplyRead(resp, 405, Core_Result("method not allowed"), !admin);
		return;
	}
	const int64 id = key ? 0 : Core_QueryInteger(req, "id", 0);
	int status = 400;
	xvalue* item = NULL;
#ifdef CONTENT_DETAIL_KEY_COLUMN
	char queryKey[512];
#endif
#if CONTENT_PARALLEL_DETAIL
	if (!admin && !html && id > 0) {
		ContentStatements* reader = Content_BorrowReader();
		bool ready = Content_ConnectReader(reader) && (reader->publicDetail ||
			Content_PrepareProjection(reader->db, &reader->publicDetail, CONTENT_DETAIL_SELECT CONTENT_PUBLIC_WHERE
				" AND content_item.id=?1", CONTENT_DETAIL_COLUMN_COUNT));
		if (ready) item = Content_ReadDetail(reader->publicDetail, id, true, &status);
		/* ReadDetail resets the statement and returns owned values. Serialization needs no reader. */
		Content_ReturnReader(reader);
		if (!ready) {
			Content_ReplyRead(resp, 500, Core_Result("content reader unavailable"), true);
			return;
		}
	} else
#endif
	{
		Content_LockWriter();
		if (id > 0)
			item = admin ? Content_ReadDetail(G_Content.adminDetail, id, false, &status) :
				Content_LoadPublicDetail(id, req, session, true, &status);
#ifdef CONTENT_DETAIL_KEY_COLUMN
		else {
			if (!key) {
				int length = xsReqQueryValue(req, CONTENT_DETAIL_KEY_PARAMETER, queryKey, sizeof(queryKey));
				if (length > 0 && (size_t)length < sizeof(queryKey) - 1) key = queryKey;
			}
			if (key) item = Content_LoadDetailKey(key, req, session, admin, !admin, &status);
		}
#endif
		Content_UnlockWriter();
	}
#ifdef ContentPolicy_Describe
	if (item && admin && !ContentPolicy_Describe(item, NULL)) {
		xrtValueRelease(item);
		item = NULL;
		status = 500;
	}
#endif
{{CORE_PACK_DETAIL_FIELDS}}
#if CONTENT_POLICY_ENABLED
	if (!admin && id > 0 && status == 404 && Content_QueryPublicId(G_Content.publicExists, id)) status = 403;
#endif
	if (!item) {
{{CORE_PACK_DETAIL_MISSING}}
		const char* error = status == 400 ? "valid content id is required" :
			status == 404 ? "content item not found" : status == 403 ? "content access denied" : "content query failed";
		if (html) xsHttpReplyAuto(resp, status, CONTENT_PUBLIC_HTML, error, 0);
		else Content_ReplyRead(resp, status == 500 ? 500 : 200, Core_Result(error), !admin);
		return;
	}
	if (html) {
		xvalue* variables = ValueObject();
		bool ready = variables && ValueSetRef(variables, "content", item) &&
			ValueSetRef(variables, "documentTitle", ValueGet(item, "title"));
{{CORE_DETAIL_DATA}}
		if (ready) Core_RenderPage(resp, G_Content.detailPage, variables, CONTENT_PUBLIC_HTML);
		else xsHttpReplyAuto(resp, 500, CONTENT_PUBLIC_HTML, "Could not render content", 0);
		xrtValueRelease(variables);
	} else {
		xvalue* result = Core_Result(NULL);
		if (!result || !ValueSetRef(result, "data", item)) { xrtValueRelease(result); result = NULL; }
		Content_ReplyRead(resp, 200, result, !admin);
	}
	xrtValueRelease(item);
}

static void Content_AdminDetail(XS_ServerObject server, XS_HostObject host,
	XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	Content_Detail(req, resp, session, true, false, NULL);
}

static void Content_PublicDetail(XS_ServerObject server, XS_HostObject host,
	XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	Content_Detail(req, resp, session, false, false, NULL);
}

static void Content_DetailPage(XS_ServerObject server, XS_HostObject host,
	XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	Content_Detail(req, resp, session, false, true, NULL);
}

#ifdef CONTENT_DETAIL_KEY_COLUMN
void Content_RenderDetailKey(const char* key, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	Content_Detail(req, resp, session, false, true, key);
}
#endif
