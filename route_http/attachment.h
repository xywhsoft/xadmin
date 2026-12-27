/* 附件后台管理路由：上传/列表/详情/保存/删除/统计 + 访问入口 + 视图页。 */

static void Attachment_ReplyData(XS_ResponseObject resp, xvalue* data)
{
	xvalue* result = ValueObject();
	size_t size = 0;
	char* json = data && result && ValueSetBool(result, "result", true) && ValueSetRef(result, "data", data) ?
		xrtJsonStringify(result, false, &size) : NULL;
	if (json) xsHttpReplyAuto(resp, 200, HTTP_CT_JSON, json, size);
	else xsHttpReplyAuto(resp, 500, HTTP_CT_JSON, "{\"result\":false,\"message\":\"附件数据读取失败\"}", 0);
	xrtFree(json);
	xrtValueRelease(result);
}

static bool Attachment_ValidSettings(int64 type, int64 level, int64 price, int64 currency)
{
	return type >= 0 && type <= 3 && level >= 0 && level <= INT_MAX &&
		price >= 0 && price <= XBILL_MAX_AMOUNT / 10000 && currency >= 0 && currency <= INT_MAX;
}

static void Attachment_HandleUpload(XS_RequestObject objReq, XS_ResponseObject objResp,
	xvalue* objSession, int uploaderType)
{
	const char* contentType = XAdmin_PluginReqHeader(objReq, "Content-Type");
	char boundary[74];
	MultipartPart part, file = {0};
	xstrview model = {0};
	size_t offset = 0;
	char* filename = NULL;
	char* ext = NULL;
	char* modelName = NULL;
	xvalue* cfg = uploaderType == 1 ? ValueGet(G_Option, "attachment") : NULL;
	int64 recordId = 0, price = 0, priceType = 0, accessLevel = 0;
	int64 allowHotlink = !cfg || ValueBool(cfg, "defaultHotlink");
	int64 accessType = cfg ? ValueInt(cfg, "defaultAccessType") : 0;
	int64 uploaderId = ValueInt(objSession, "id");
	char* xid;
	char* path;
	char* fullPath;
	const AttachmentMime* mime;

	if (!MultipartBoundary(contentType, boundary, sizeof(boundary))) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Invalid content type\"}", 0);
		return;
	}
	size_t boundaryLen = strlen(boundary);
	while (MultipartNext(XAdmin_ReqBody(objReq), XAdmin_ReqBodyLen(objReq), boundary, boundaryLen, &offset, &part)) {
		if (MultipartNameIs(&part, "file")) file = part;
		else if (MultipartNameIs(&part, "modelName")) model = xrtStrViewN(part.data, part.size);
		else if (part.size) {
			int64* value;
			if (MultipartNameIs(&part, "recordId")) value = &recordId;
			else if (MultipartNameIs(&part, "allowHotlink")) value = &allowHotlink;
			else if (MultipartNameIs(&part, "accessType")) value = &accessType;
			else if (MultipartNameIs(&part, "accessLevel")) value = &accessLevel;
			else if (MultipartNameIs(&part, "price")) value = &price;
			else if (MultipartNameIs(&part, "priceType")) value = &priceType;
			else continue;
			if (!xrtIntParse(xrtStrViewN(part.data, part.size), 10, XNUMBER_PARSE_SPACE, value)) goto invalid;
		}
	}
	if (allowHotlink < 0 || allowHotlink > 1 || !Attachment_ValidSettings(accessType, accessLevel, price, priceType))
		goto invalid;
	/* Keep filename and bytes from the same part. Only copy the final values. */
	size_t fileSize = file.size;
	if (fileSize && file.filenameLen) {
		filename = xrtStrDupN(file.filename, file.filenameLen);
		if (filename) ext = Util_ExtNoDot(filename);
	}
	if (!filename || !ext) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"No file uploaded\"}", 0);
		goto done;
	}
	for (char* p = ext; *p; p++) if (*p >= 'A' && *p <= 'Z') *p += 32;
	if (!Attachment_IsExtAllowed(ext)) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"File type not allowed\"}", 0);
		goto done;
	}
	int64 maxSize = Attachment_ByteLimit("maxSize");
	if (fileSize > INT64_MAX || (maxSize > 0 && (int64)fileSize > maxSize)) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"File too large\"}", 0);
		goto done;
	}

	if (model.Size && !(modelName = xrtStrDupN(model.Data, model.Size))) goto invalid;
	xid = Util_Token();
	path = xid ? Attachment_GeneratePath(modelName, xid, ext) : NULL;
	fullPath = path ? xrtPathJoin(AttachmentPath, path) : NULL;
	if (!fullPath) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Failed to save file\"}", 0);
		xrtFree(fullPath); xrtFree(path); xrtFree(xid);
		goto done;
	}
	mime = Attachment_GetMime(ext);
	bool stored = false, committed = false;
	const char* failure = "{\"result\":false,\"message\":\"Failed to save record\"}";
	if (DB_BeginWrite()) {
		/* Validate the uploader's usage in the same snapshot as the insert. */
		int64 quota = Attachment_ByteLimit("userQuota");
		int64 used = quota > 0 ? Attachment_GetUserUsage(uploaderId, uploaderType) : 0;
		if (used < 0)
			failure = "{\"result\":false,\"message\":\"Failed to check storage quota\"}";
		else if (quota > 0 && (int64)fileSize > quota - used)
			failure = "{\"result\":false,\"message\":\"Storage quota exceeded\"}";
		else if (!Attachment_EnsureDir(fullPath))
			failure = "{\"result\":false,\"message\":\"Failed to save file\"}";
		else if (Attachment_Add(xid, filename, ext, mime ? mime->mime : "application/octet-stream",
			fileSize, path, modelName, recordId, uploaderId, uploaderType,
			allowHotlink, accessType, accessLevel, price, priceType)) {
			stored = xrtFileWriteAtomic(fullPath, (xbytesview){(cbytes)file.data, fileSize});
			if (!stored) failure = "{\"result\":false,\"message\":\"Failed to save file\"}";
		}
		committed = DB_EndWrite(stored);
	}
	if (committed) {
		xvalue* data = ValueObject();
		bool ok = data && ValueSetText(data, "xid", xid) && ValueSetText(data, "filename", filename) &&
			ValueSetText(data, "ext", ext) && ValueSetInt(data, "size", fileSize) &&
			ValueSetOwnedText(data, "url", xrtFormat("/attachment?xid=%s", xid));
		Attachment_ReplyData(objResp, ok ? data : NULL);
		xrtValueRelease(data);
	} else {
		if (stored && !xrtFileDelete(fullPath))
			printf("[attachment][error] could not remove unregistered upload %s\n", xid);
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, failure, 0);
	}
	xrtFree(fullPath);
	xrtFree(path);
	xrtFree(xid);
	goto done;
invalid:
	xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Invalid attachment metadata\"}", 0);
done:
	xrtFree(filename);
	xrtFree(ext);
	if (modelName) xrtFree(modelName);
}

// 后台附件上传
void Request_Attachment_Upload(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		xsHttpReplyAuto(objResp, 405, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Method Not Allowed\"}", 0);
		return;
	}
	Attachment_HandleUpload(objReq, objResp, objSession, 1);
}

static void Attachment_FillRow(xvalue* row, sqlite3_stmt* stmt)
{
	ValueSetText(row, "xid", (const char*)sqlite3_column_text(stmt, 0));
	ValueSetText(row, "filename", (const char*)sqlite3_column_text(stmt, 1));
	ValueSetText(row, "ext", (const char*)sqlite3_column_text(stmt, 2));
	ValueSetText(row, "mime", (const char*)sqlite3_column_text(stmt, 3));
	ValueSetInt(row, "size", sqlite3_column_int64(stmt, 4));
	ValueSetText(row, "modelName", (const char*)sqlite3_column_text(stmt, 5));
	ValueSetInt(row, "recordId", sqlite3_column_int64(stmt, 6));
	ValueSetInt(row, "uploaderId", sqlite3_column_int64(stmt, 7));
	ValueSetInt(row, "uploaderType", sqlite3_column_int(stmt, 8));
	ValueSetBool(row, "allowHotlink", sqlite3_column_int(stmt, 9));
	ValueSetInt(row, "accessType", sqlite3_column_int(stmt, 10));
	ValueSetInt(row, "accessLevel", sqlite3_column_int(stmt, 11));
	ValueSetInt(row, "price", sqlite3_column_int64(stmt, 12));
	ValueSetInt(row, "priceType", sqlite3_column_int(stmt, 13));
	ValueSetInt(row, "salesCount", sqlite3_column_int64(stmt, 14));
	ValueSetInt(row, "downloadCount", sqlite3_column_int64(stmt, 15));
	ValueSetOwnedText(row, "createTime", TimeText(sqlite3_column_int64(stmt, 16), TIME_TEXT_DATETIME));
}

// 后台附件列表
void Request_Attachment_List(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char model[64], ext[16], access[8], filename[1024], source[192];
	(void)objServer; (void)objHost; (void)objSession;
	xsReqQueryValue(objReq, "modelName", model, sizeof(model));
	xsReqQueryValue(objReq, "ext", ext, sizeof(ext));
	xsReqQueryValue(objReq, "accessType", access, sizeof(access));
	xsReqQueryValue(objReq, "filename", filename, sizeof(filename));
	if (!strcmp(filename, "%%")) filename[0] = 0;
	snprintf(source, sizeof(source), "attachment WHERE isDelete = 0%s%s%s%s",
		*model ? " AND modelName = ?" : "", *ext ? " AND ext = ?" : "",
		*access ? " AND accessType = ?" : "", *filename ? " AND filename LIKE ?" : "");
	TableQuery query = {
		"xid, filename, ext, mime, size, modelName, recordId, uploaderId, uploaderType, allowHotlink, "
		"accessType, accessLevel, price, priceType, salesCount, downloadCount, createTime",
		source, "createTime DESC, rowid", Attachment_FillRow, 0, {model, ext, access, filename}};
	Table_Page(objReq, objResp, &query);
}

// 后台附件详情
void Request_Attachment_Get(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char xid[48] = {0};
	xvalue* tblData;

	(void)objServer; (void)objHost; (void)objSession;
	xsReqQueryValue(objReq, "xid", xid, sizeof(xid));
	if (!xid[0]) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Missing xid\"}", 0);
		return;
	}
	sqlite3_bind_text(stmt_attachment_get, 1, xid, -1, NULL);
	if (sqlite3_step(stmt_attachment_get) != SQLITE_ROW) {
		sqlite3_reset(stmt_attachment_get);
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Not found\"}", 0);
		return;
	}
	tblData = xrtValueObject();
	ValueSetText(tblData, "xid", (const char*)sqlite3_column_text(stmt_attachment_get, 0));
	ValueSetText(tblData, "filename", (const char*)sqlite3_column_text(stmt_attachment_get, 1));
	ValueSetText(tblData, "ext", (const char*)sqlite3_column_text(stmt_attachment_get, 2));
	ValueSetText(tblData, "mime", (const char*)sqlite3_column_text(stmt_attachment_get, 3));
	ValueSetInt(tblData, "size", sqlite3_column_int64(stmt_attachment_get, 4));
	ValueSetText(tblData, "path", (const char*)sqlite3_column_text(stmt_attachment_get, 5));
	ValueSetText(tblData, "modelName", (const char*)sqlite3_column_text(stmt_attachment_get, 6));
	ValueSetInt(tblData, "recordId", sqlite3_column_int64(stmt_attachment_get, 7));
	ValueSetInt(tblData, "uploaderId", sqlite3_column_int64(stmt_attachment_get, 8));
	ValueSetInt(tblData, "uploaderType", sqlite3_column_int(stmt_attachment_get, 9));
	ValueSetBool(tblData, "allowHotlink", sqlite3_column_int(stmt_attachment_get, 10));
	ValueSetInt(tblData, "accessType", sqlite3_column_int(stmt_attachment_get, 11));
	ValueSetInt(tblData, "accessLevel", sqlite3_column_int(stmt_attachment_get, 12));
	ValueSetInt(tblData, "price", sqlite3_column_int64(stmt_attachment_get, 13));
	ValueSetInt(tblData, "priceType", sqlite3_column_int(stmt_attachment_get, 14));
	ValueSetInt(tblData, "salesCount", sqlite3_column_int64(stmt_attachment_get, 15));
	ValueSetInt(tblData, "downloadCount", sqlite3_column_int64(stmt_attachment_get, 16));
	ValueSetText(tblData, "remark", (const char*)sqlite3_column_text(stmt_attachment_get, 17));
	ValueSetOwnedText(tblData, "createTime", TimeText(sqlite3_column_int64(stmt_attachment_get, 18), TIME_TEXT_DATETIME));
	sqlite3_reset(stmt_attachment_get);

	Table_Reply(objResp, tblData, 0);
}

// 后台附件保存
void Request_Attachment_Save(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	xvalue* form;
	str xid;
	sqlite3_stmt* stmt = NULL;
	bool written = false;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		xsHttpReplyAuto(objResp, 405, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Method Not Allowed\"}", 0);
		return;
	}
	form = JsonParseN(XAdmin_ReqBody(objReq), XAdmin_ReqBodyLen(objReq));
	if (!form || xrtValueType(form) != XVALUE_OBJECT) {
		if (form) xrtValueRelease(form);
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Invalid data\"}", 0);
		return;
	}
	xid = ValueText(form, "xid");
	if (!xid || !xid[0]) {
		xrtValueRelease(form);
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Missing xid\"}", 0);
		return;
	}
	int64 type = ValueInt(form, "accessType"), level = ValueInt(form, "accessLevel");
	int64 price = ValueInt(form, "price"), currency = ValueInt(form, "priceType");
	if (!Attachment_ValidSettings(type, level, price, currency)) {
		xrtValueRelease(form);
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Invalid attachment metadata\"}", 0);
		return;
	}
	if (sqlite3_prepare_v3(G_DB,
		"UPDATE attachment SET allowHotlink=?, accessType=?, accessLevel=?, price=?, priceType=?, remark=? WHERE xid=? AND isDelete=0",
		-1, 0, &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_int(stmt, 1, ValueBool(form, "allowHotlink") ? 1 : 0);
		sqlite3_bind_int(stmt, 2, (int)type);
		sqlite3_bind_int(stmt, 3, (int)level);
		sqlite3_bind_int64(stmt, 4, price);
		sqlite3_bind_int(stmt, 5, (int)currency);
		str remark = ValueText(form, "remark");
		sqlite3_bind_text(stmt, 6, remark ? remark : "", -1, NULL);
		sqlite3_bind_text(stmt, 7, xid, -1, NULL);
		written = DB_Write(stmt, true);
	}
	sqlite3_finalize(stmt);
	xrtValueRelease(form);
	xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON,
		written ? "{\"result\":true,\"message\":\"保存成功\"}" : "{\"result\":false,\"message\":\"保存失败，附件不存在或数据库写入失败\"}", 0);
}

// 后台附件删除
void Request_Attachment_Delete(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char xid[48] = {0};
	char* path = NULL;
	sqlite3_stmt* stmt = NULL;
	bool written = false, cleaned = true;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_DELETE && xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		xsHttpReplyAuto(objResp, 405, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Method Not Allowed\"}", 0);
		return;
	}
	xsReqQueryValue(objReq, "xid", xid, sizeof(xid));
	if (!xid[0]) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Missing xid\"}", 0);
		return;
	}
	sqlite3_bind_text(stmt_attachment_get, 1, xid, -1, NULL);
	if (sqlite3_step(stmt_attachment_get) == SQLITE_ROW) {
		const char* tmp = (const char*)sqlite3_column_text(stmt_attachment_get, 5);
		if (tmp) path = xrtStrDup(tmp);
	}
	sqlite3_reset(stmt_attachment_get);
	/* Commit the tombstone before removing bytes. A rejected database write
	 * must leave the live attachment and its file intact. */
	if (path && sqlite3_prepare_v3(G_DB, "UPDATE attachment SET isDelete=1 WHERE xid=? AND isDelete=0", -1, 0, &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_text(stmt, 1, xid, -1, NULL);
		written = DB_Write(stmt, true);
	}
	sqlite3_finalize(stmt);
	if (written) {
		char* fullPath = xrtPathJoin(AttachmentPath, path);
		cleaned = fullPath && (!xrtPathExists(fullPath) || xrtFileDelete(fullPath));
		xrtFree(fullPath);
	}
	xrtFree(path);
	xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON,
		!written ? "{\"result\":false,\"message\":\"删除失败，附件不存在或数据库写入失败\"}" :
		cleaned ? "{\"result\":true,\"message\":\"删除成功\"}" :
		"{\"result\":true,\"message\":\"附件已删除，但磁盘文件清理失败，请检查文件权限\"}", 0);
}


/* 模型和扩展名分组来自同一条查询。总量只累加模型分组，避免再扫描附件表。 */
void Request_Attachment_Stats(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession; (void)objReq;
	sqlite3_stmt* stmt = stmt_attachment_stats;
	xvalue *data = ValueObject(), *total = ValueObject(), *models = ValueArray(), *exts = ValueArray();
	int64 count = 0, bytes = 0;
	int rc = SQLITE_ERROR;
	bool ok = stmt && data && total && models && exts;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		bool model = sqlite3_column_int(stmt, 3) == 0;
		const char* key = (const char*)sqlite3_column_text(stmt, 0);
		int64 n = sqlite3_column_int64(stmt, 1), size = sqlite3_column_int64(stmt, 2);
		if (model) {
			if (size < 0 || size > INT64_MAX - bytes) break;
			count += n;
			bytes += size;
		}
		xvalue* item = ValueObject();
		ok = item && ValueSetText(item, model ? "modelName" : "ext", key) &&
			(!model || ValueSetText(item, "title", key && *key ? key : "全局附件")) &&
			ValueSetInt(item, "count", n) && ValueSetInt(item, "size", size) &&
			ValueArrayRef(model ? models : exts, item);
		xrtValueRelease(item);
	}
	sqlite3_reset(stmt);
	char sizeText[32];
	if (bytes >= 1073741824) sprintf(sizeText, "%.2f GB", (double)bytes / 1073741824);
	else if (bytes >= 1048576) sprintf(sizeText, "%.2f MB", (double)bytes / 1048576);
	else if (bytes >= 1024) sprintf(sizeText, "%.2f KB", (double)bytes / 1024);
	else sprintf(sizeText, "%lld B", (long long)bytes);
	ok = ok && rc == SQLITE_DONE && ValueSetInt(total, "count", count) && ValueSetInt(total, "size", bytes) &&
		ValueSetText(total, "sizeText", sizeText) && ValueSetRef(data, "total", total) &&
		ValueSetRef(data, "byModel", models) && ValueSetRef(data, "byExt", exts);
	xrtValueRelease(total);
	xrtValueRelease(models);
	xrtValueRelease(exts);
	Attachment_ReplyData(objResp, ok ? data : NULL);
	xrtValueRelease(data);
}

// 附件访问入口 /attachment?xid=...
void Request_Attachment_Access(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char xid[64] = {0};
	char* filename = NULL;
	char* ext = NULL;
	char* mime = NULL;
	char* path = NULL;
	int64 uploaderId;
	int uploaderType, allowHotlink, accessType, accessLevel, priceType;
	int64 price;
	char* fullPath;
	xfileinfo info;
	const AttachmentMime* mimeInfo;
	char header[512];

	(void)objServer; (void)objHost;
	if (xsReqQueryValue(objReq, "xid", xid, sizeof(xid)) <= 0) {
		xsHttpReplyAuto(objResp, 400, HTTP_CT_JSON, "{\"error\":\"Missing xid parameter\"}", 0);
		return;
	}
	sqlite3_bind_text(stmt_attachment_get, 1, xid, -1, NULL);
	if (sqlite3_step(stmt_attachment_get) != SQLITE_ROW) {
		sqlite3_reset(stmt_attachment_get);
		xsHttpReplyAuto(objResp, 404, HTTP_CT_JSON, "{\"error\":\"Not found\"}", 0);
		return;
	}
	filename = xrtStrDup((const char*)sqlite3_column_text(stmt_attachment_get, 1));
	ext = xrtStrDup((const char*)sqlite3_column_text(stmt_attachment_get, 2));
	mime = xrtStrDup((const char*)sqlite3_column_text(stmt_attachment_get, 3));
	path = xrtStrDup((const char*)sqlite3_column_text(stmt_attachment_get, 5));
	uploaderId = sqlite3_column_int64(stmt_attachment_get, 8);
	uploaderType = sqlite3_column_int(stmt_attachment_get, 9);
	allowHotlink = sqlite3_column_int(stmt_attachment_get, 10);
	accessType = sqlite3_column_int(stmt_attachment_get, 11);
	accessLevel = sqlite3_column_int(stmt_attachment_get, 12);
	price = sqlite3_column_int64(stmt_attachment_get, 13);
	priceType = sqlite3_column_int(stmt_attachment_get, 14);
	sqlite3_reset(stmt_attachment_get);

	if (!Attachment_CheckHotlink(objReq, allowHotlink != 0)) {
		xsHttpReplyAuto(objResp, 403, HTTP_CT_JSON, "{\"error\":\"Hotlink not allowed\"}", 0);
		goto done;
	}
	if (!objSession || xrtValueType(objSession) != XVALUE_OBJECT) {
		xvalue* cfg = ValueGet(G_Option, "attachment");
		if (accessType != 0 || (cfg && ValueHas(cfg, "allowGuestView") && !ValueBool(cfg, "allowGuestView"))) {
			xsHttpReplyAuto(objResp, 401, HTTP_CT_JSON, "{\"error\":\"Login required\"}", 0);
			goto done;
		}
	}
	if (accessType == 2) {
		int64 memberId = ValueInt(objSession, "id");
		if (!(uploaderType == 2 && uploaderId == memberId)
			&& !Attachment_CheckPurchased(xid, memberId)) {
			str json = xrtFormat("{\"error\":\"Payment required\",\"price\":%lld,\"priceType\":%d}",
				(long long)price, priceType);
			xsHttpReplyAuto(objResp, 402, HTTP_CT_JSON, json, 0);
			xrtFree(json);
			goto done;
		}
	} else if (accessType == 3) {
		int userLevel = (int)ValueInt(objSession, "authLevel");
		if (userLevel < accessLevel) {
			str json = xrtFormat("{\"error\":\"Insufficient permission level\",\"required\":%d,\"current\":%d}",
				accessLevel, userLevel);
			xsHttpReplyAuto(objResp, 403, HTTP_CT_JSON, json, 0);
			xrtFree(json);
			goto done;
		}
	}

	fullPath = xrtPathJoin(AttachmentPath, path);
	const xfileoptions options = {.Flags = XFILE_READ, .Share = XFILE_SHARE_READ | XFILE_SHARE_DELETE};
	xfile file = fullPath ? xrtFileOpen(fullPath, &options) : NULL;
	bool missing = !file && (!fullPath || !xrtFileExists(fullPath));
	xrtFree(fullPath);
	if (missing) {
		xsHttpReplyAuto(objResp, 404, HTTP_CT_JSON, "{\"error\":\"File not found\"}", 0);
		goto done;
	}
	if (!file || !xrtFileStat(file, &info) || info.Type != XFILE_TYPE_FILE || info.Size > (size_t)-1)
		goto read_failed;
	mimeInfo = Attachment_GetMime(ext);
	bool download = !mimeInfo || !mimeInfo->isInline;
	if (download) {
		snprintf(header, sizeof(header), "Content-Type: %s\r\nContent-Disposition: attachment; filename=\"%s\"\r\n",
			mime ? mime : "application/octet-stream", filename ? filename : "file");
	} else {
		snprintf(header, sizeof(header), "Content-Type: %s\r\n", mime ? mime : "application/octet-stream");
	}
	if (XAdmin_QueueFile(objResp, file, (size_t)info.Size, header) != 0) goto read_failed;
	if (download) Attachment_UpdateDownloadCount(xid);
	goto done;

read_failed:
	if (file) xrtClose(file);
	xsHttpReplyAuto(objResp, 500, HTTP_CT_JSON, "{\"error\":\"Failed to read file\"}", 0);

done:
	xrtFree(filename);
	xrtFree(ext);
	xrtFree(mime);
	xrtFree(path);
}

// ---- 视图页 ----

void Request_View_Attachment_List(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	LoadPage(objResp, 200, HTTP_CT_HTML, "attachment/list.html");
}

void Request_View_Attachment_Stats(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	LoadPage(objResp, 200, HTTP_CT_HTML, "attachment/stats.html");
}

void Request_View_Attachment_Edit(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	LoadPage(objResp, 200, HTTP_CT_HTML, "attachment/edit.html");
}

void Request_View_Attachment_Upload(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	LoadPage(objResp, 200, HTTP_CT_HTML, "attachment/upload.html");
}
