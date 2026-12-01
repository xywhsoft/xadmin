static void Content_Save(XS_ServerObject server, XS_HostObject host, XS_RequestObject req,
	XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (xsReqMethodID(req) != XHTTP_METHOD_POST) { Core_Reply(resp, 405, Core_Result("method not allowed")); return; }
	xvalue* form = Core_Body(req);
	ContentMutation mutation = {0};
	mutation.kind = CONTENT_SAVE_ITEM;
	mutation.request = req;
	mutation.session = session;
	mutation.id = ValueInt(form, "id");
	mutation.data = ValueGet(form, "data");
	mutation.draft = ValueBool(form, "isDraft");
#if CONTENT_HAS_CATEGORY
	mutation.categoryId = ValueInt(form, "categoryId");
	if (mutation.categoryId <= 0) mutation.categoryId = ValueInt(mutation.data, "categoryId");
#endif
	if (!Content_MutationAllowed(&mutation))
		mutation.error = "content write denied by model policy";
	else {
		mutation.status = Content_InputStatus(mutation.data);
		Content_LockWriter();
		Content_ApplyMutation(&mutation);
		Content_UnlockWriter();
	}
	xrtValueRelease(form);
	xvalue* result = Core_Result(mutation.error);
	if (!mutation.error && result) {
		ValueSetInt(result, "id", mutation.id);
		ValueSetInt(result, "status", mutation.status);
		ValueSetBool(result, "isDraft", mutation.draft);
#if CONTENT_HAS_CATEGORY
		ValueSetInt(result, "categoryId", mutation.categoryId);
#endif
	}
	Core_Reply(resp, 200, result);
}

static void Content_Delete(XS_ServerObject server, XS_HostObject host, XS_RequestObject req,
	XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (xsReqMethodID(req) != XHTTP_METHOD_POST && xsReqMethodID(req) != XHTTP_METHOD_DELETE) {
		Core_Reply(resp, 405, Core_Result("method not allowed"));
		return;
	}
	if (ValueInt(session, "authLevel") < CONTENT_MANAGE_LEVEL) {
		Core_Reply(resp, 200, Core_Result("delete denied by model policy"));
		return;
	}
	xvalue* form = Core_Body(req);
	ContentMutation mutation = {0};
	mutation.kind = CONTENT_REMOVE_ITEM;
	mutation.request = req;
	mutation.session = session;
	mutation.id = ValueInt(form, "id");
	xrtValueRelease(form);
	if (mutation.id <= 0) mutation.id = Core_QueryInteger(req, "id", 0);
	Content_LockWriter();
	Content_ApplyMutation(&mutation);
	Content_UnlockWriter();
	Core_Reply(resp, 200, Core_Result(mutation.error));
}
