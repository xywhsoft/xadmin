/* 附件后台管理路由：上传/列表/详情/保存/删除/统计 + 访问入口 + 视图页。 */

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
	if (DB_BeginImmediate()) {
		/* Wait for pending uploads and deletions before checking the quota. */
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
		committed = DB_EndImmediate(stored);
	}
	if (committed) {
		xvalue* data = ValueObject();
		bool ok = data && ValueSetText(data, "xid", xid) && ValueSetText(data, "filename", filename) &&
			ValueSetText(data, "ext", ext) && ValueSetInt(data, "size", fileSize) &&
			ValueSetOwnedText(data, "url", xrtFormat("/attachment?xid=%s", xid));
		Table_ReplyData(objResp, ok ? data : NULL, "{\"result\":false,\"message\":\"附件数据读取失败\"}");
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

/* 列表与详情共享前 17 列，最后的 path 和 remark 仅用于详情。 */
static const TableColumn Attachment_Columns[] = {
	{"xid"}, {"filename"}, {"ext"}, {"mime"}, {"size", TABLE_INT}, {"modelName"},
	{"recordId", TABLE_INT}, {"uploaderId", TABLE_INT}, {"uploaderType", TABLE_INT32},
	{"allowHotlink", TABLE_BOOL}, {"accessType", TABLE_INT32}, {"accessLevel", TABLE_INT32},
	{"price", TABLE_INT}, {"priceType", TABLE_INT32}, {"salesCount", TABLE_INT},
	{"downloadCount", TABLE_INT}, {"createTime", TABLE_TIME}, {"path"}, {"remark"}
};

// 后台附件列表
void Request_Attachment_List(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	static const char* names[] = {"modelName", "ext", "accessType", "filename"};
	char local[4][128], *filter[4], source[192];
	(void)objServer; (void)objHost; (void)objSession;
	size_t n = 0;
	for (; n < 4; n++) {
		filter[n] = Table_Filter(objReq, names[n], local[n], sizeof(local[n]));
		if (!filter[n]) { Table_Error(objResp); goto done; }
	}
	if (!strcmp(filter[3], "%%")) filter[3][0] = 0;
	snprintf(source, sizeof(source), "attachment WHERE likely(isDelete = 0)%s%s%s%s",
		/* 一元 + 避免按模型走统计索引再回表排序，尤其是大部分附件属于同一模型时。 */
		*filter[0] ? " AND +modelName = ?" : "", *filter[1] ? " AND ext = ?" : "",
		*filter[2] ? " AND accessType = ?" : "", *filter[3] ? " AND filename LIKE ?" : "");
	TableQuery query = {ATTACHMENT_COLUMNS, source, "createTime DESC, rowid",
		.filters={filter[0], filter[1], filter[2], filter[3]}, .lookupTable="attachment",
		.format={Attachment_Columns, TABLE_COLUMN_COUNT(Attachment_Columns) - 2}};
	Table_Page(objReq, objResp, &query);
done:
	for (size_t i = 0; i < n; i++) if (filter[i] != local[i]) xrtFree(filter[i]);
}

// 后台附件详情
void Request_Attachment_Get(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char local[65], *xid = Table_Filter(objReq, "xid", local, sizeof(local));
	(void)objServer; (void)objHost; (void)objSession;
	if (!xid || !*xid) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Missing xid\"}", 0);
		return;
	}
	sqlite3_stmt* stmt = Attachment_Find(xid);
	if (stmt) {
		xvalue* row = Table_ReadObject(stmt, TABLE_FIELDS(Attachment_Columns), Http_JsonConfig(objResp).MaxOutputBytes);
		DB_ResetStatement(stmt);
		if (row) Table_Reply(objResp, row, 0);
		else Table_Error(objResp);
	} else xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Not found\"}", 0);
	if (xid != local) xrtFree(xid);
}

/* 保存与购买都需要完整的附件标识。借用的文本与返回的表单同寿命。 */
static xvalue* Attachment_ReadForm(XS_RequestObject req, XS_ResponseObject resp, size_t maxXid, xstrview* xid)
{
	xvalue* form = JsonParseN(XAdmin_ReqBody(req), XAdmin_ReqBodyLen(req));
	if (xrtValueType(form) != XVALUE_OBJECT)
		xsHttpReplyAuto(resp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Invalid data\"}", 0);
	else if (!xrtValueGetString(ValueGet(form, "xid"), xid) || !xid->Size || xid->Size > maxXid ||
		memchr(xid->Data, 0, xid->Size))
		xsHttpReplyAuto(resp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Missing xid\"}", 0);
	else return form;
	xrtValueRelease(form);
	return NULL;
}

// 后台附件保存
void Request_Attachment_Save(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	sqlite3_stmt* stmt = NULL;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		xsHttpReplyAuto(objResp, 405, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Method Not Allowed\"}", 0);
		return;
	}
	xstrview xid, remark = xrtStrView("");
	xvalue* form = Attachment_ReadForm(objReq, objResp, INT_MAX, &xid);
	if (!form) return;
	int type = 0, level = 0;
	int64 price = 0, currency = 0;
	bool allowHotlink = false;
	xvalue* hotlink = ValueGet(form, "allowHotlink");
	xvalue* amount = ValueGet(form, "price");
	xvalue* priceType = ValueGet(form, "priceType");
	xvalue* note = ValueGet(form, "remark");
	if ((note && xrtValueType(note) != XVALUE_NULL && !xrtValueGetString(note, &remark)) || remark.Size > INT_MAX ||
		(hotlink && !xrtValueGetBool(hotlink, &allowHotlink)) ||
		!Http_OptionalInt(form, "accessType", &type) || !Http_OptionalInt(form, "accessLevel", &level) ||
		(amount && !xrtValueGetInt(amount, &price)) ||
		(priceType && !xrtValueGetInt(priceType, &currency)) || !Attachment_ValidSettings(type, level, price, currency)) {
		xrtValueRelease(form);
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Invalid attachment metadata\"}", 0);
		return;
	}
	bool written = sqlite3_prepare_v3(G_DB,
		/* 编辑页不提交币种。只在显式给出时修改，避免覆盖等待写锁期间的变更。 */
		"UPDATE attachment SET allowHotlink=?, accessType=?, accessLevel=?, price=?, "
		"priceType=COALESCE(?,priceType), remark=? WHERE xid=? AND isDelete=0",
		-1, 0, &stmt, NULL) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 1, allowHotlink) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 2, type) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 3, level) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 4, price) == SQLITE_OK &&
		(!priceType || sqlite3_bind_int(stmt, 5, (int)currency) == SQLITE_OK) &&
		sqlite3_bind_text(stmt, 6, remark.Data, (int)remark.Size, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 7, xid.Data, (int)xid.Size, SQLITE_STATIC) == SQLITE_OK && DB_Write(stmt, true);
	sqlite3_finalize(stmt);
	xrtValueRelease(form);
	xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON,
		written ? "{\"result\":true,\"message\":\"保存成功\"}" : "{\"result\":false,\"message\":\"保存失败，附件不存在或数据库写入失败\"}", 0);
}

// 后台附件删除
void Request_Attachment_Delete(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char local[65], *fullPath = NULL;
	sqlite3_stmt* stmt = NULL;
	bool written = false;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_DELETE && xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		xsHttpReplyAuto(objResp, 405, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Method Not Allowed\"}", 0);
		return;
	}
	char* xid = Table_Filter(objReq, "xid", local, sizeof(local));
	if (!xid || !*xid) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Missing xid\"}", 0);
		return;
	}
	/* Read the path from the row actually changed. Only unlink after SQLITE_DONE. */
	if (sqlite3_prepare_v3(G_DB, "UPDATE attachment SET isDelete=1 WHERE xid=? AND isDelete=0 AND path IS NOT NULL RETURNING path",
		-1, 0, &stmt, NULL) == SQLITE_OK && sqlite3_bind_text(stmt, 1, xid, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_step(stmt) == SQLITE_ROW) {
		const char* path = (const char*)sqlite3_column_text(stmt, 0);
		if (path && *path) fullPath = xrtPathJoin(AttachmentPath, path);
		written = DB_Write(stmt, true);
	}
	sqlite3_finalize(stmt);
	if (xid != local) xrtFree(xid);
	bool cleaned = written && fullPath && (!xrtPathExists(fullPath) || xrtFileDelete(fullPath));
	xrtFree(fullPath);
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
	size_t remaining = Http_JsonConfig(objResp).MaxOutputBytes;
	int rc = SQLITE_ERROR;
	bool ok = stmt && data && total && models && exts;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		bool model = sqlite3_column_int(stmt, 3) == 0;
		xstrview key = DB_TextOrEmpty(stmt, 0);
		/* Reserve the minimum framing and the repeated title. The writer checks escapes. */
		size_t extra = model ? sizeof("{\"modelName\":\"\",\"title\":\"\",\"count\":0,\"size\":0}") - 1 + key.Size
			: sizeof("{\"ext\":\"\",\"count\":0,\"size\":0}") - 1;
		if (!key.Data || extra >= remaining) break;
		remaining -= extra;
		int64 n = sqlite3_column_int64(stmt, 1), size = sqlite3_column_int64(stmt, 2);
		if (model) {
			if (size < 0 || size > INT64_MAX - bytes) break;
			count += n;
			bytes += size;
		}
		xvalue* item = ValueObject();
		ok = item && DB_SetTextView(item, model ? "modelName" : "ext", key, &remaining) &&
			(!model || (key.Size ? ValueSetRef(item, "title", ValueGet(item, "modelName"))
				: ValueSetText(item, "title", "全局附件"))) &&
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
	Table_ReplyData(objResp, ok ? data : NULL, "{\"result\":false,\"message\":\"附件数据读取失败\"}");
	xrtValueRelease(data);
}

/* Build the header while SQLite still owns its strings. Never split a quoted filename. */
static bool Attachment_FileHeader(sqlite3_stmt* stmt, char* header, size_t capacity)
{
	const AttachmentMime* type = Attachment_GetMime((const char*)sqlite3_column_text(stmt, 2));
	const char* mime = (const char*)sqlite3_column_text(stmt, 3);
	if (!mime || !*mime || sqlite3_column_bytes(stmt, 3) > 128 || strpbrk(mime, "\r\n"))
		mime = "application/octet-stream";
	if (type && type->isInline) {
		snprintf(header, capacity, "Content-Type: %s\r\n", mime);
		return false;
	}
	size_t start = snprintf(header, capacity, "Content-Type: %s\r\nContent-Disposition: attachment; filename=\"", mime);
	size_t pos = start;
	const unsigned char* name = sqlite3_column_text(stmt, 1);
	for (; name && *name; name++) {
		if (pos >= capacity || capacity - pos < 6) { pos = start; break; }
		if (*name == '"' || *name == '\\') header[pos++] = '\\';
		header[pos++] = *name < 32 || *name == 127 ? '_' : *name;
	}
	if (pos == start) snprintf(header, capacity, "Content-Type: %s\r\nContent-Disposition: attachment; filename=\"file\"\r\n", mime);
	else memcpy(header + pos, "\"\r\n", sizeof("\"\r\n"));
	return true;
}

// 附件访问入口 /attachment?xid=...
void Request_Attachment_Access(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char local[65], *xid = Table_Filter(objReq, "xid", local, sizeof(local));
	char* fullPath = NULL;
	xfileinfo info;
	char header[1024];

	(void)objServer; (void)objHost;
	if (!xid || !*xid) {
		xsHttpReplyAuto(objResp, 400, HTTP_CT_JSON, "{\"error\":\"Missing xid parameter\"}", 0);
		return;
	}
	sqlite3_stmt* stmt = Attachment_Find(xid);
	if (!stmt) {
		xsHttpReplyAuto(objResp, 404, HTTP_CT_JSON, "{\"error\":\"Not found\"}", 0);
		goto done;
	}
	const char* path = (const char*)sqlite3_column_text(stmt, 17);
	if (path && *path) fullPath = xrtPathJoin(AttachmentPath, path);
	bool download = Attachment_FileHeader(stmt, header, sizeof(header));
	int64 uploaderId = sqlite3_column_int64(stmt, 7);
	int uploaderType = sqlite3_column_int(stmt, 8);
	int allowHotlink = sqlite3_column_int(stmt, 9);
	int accessType = sqlite3_column_int(stmt, 10);
	int accessLevel = sqlite3_column_int(stmt, 11);
	int64 price = sqlite3_column_int64(stmt, 12);
	int priceType = sqlite3_column_int(stmt, 13);
	DB_ResetStatement(stmt);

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
		int purchase = uploaderType == 2 && uploaderId == memberId ? XBILL_OK : Attachment_PurchaseStatus(xid, memberId);
		if (purchase == XBILL_UNAVAILABLE) {
			xsHttpReplyAuto(objResp, 503, HTTP_CT_JSON, "{\"error\":\"Purchase history unavailable\"}", 0);
			goto done;
		}
		if (purchase != XBILL_OK) {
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

	const xfileoptions options = {.Flags = XFILE_READ, .Share = XFILE_SHARE_READ | XFILE_SHARE_DELETE};
	xfile file = fullPath ? xrtFileOpen(fullPath, &options) : NULL;
	if (!file && (!fullPath || !xrtFileExists(fullPath))) {
		xsHttpReplyAuto(objResp, 404, HTTP_CT_JSON, "{\"error\":\"File not found\"}", 0);
		goto done;
	}
	if (!file || !xrtFileStat(file, &info) || info.Type != XFILE_TYPE_FILE || info.Size > (size_t)-1)
		goto read_failed;
	if (XAdmin_QueueFile(objResp, file, (size_t)info.Size, header) != 0) goto read_failed;
	if (download) Attachment_UpdateDownloadCount(xid);
	goto done;

read_failed:
	if (file) xrtClose(file);
	xsHttpReplyAuto(objResp, 500, HTTP_CT_JSON, "{\"error\":\"Failed to read file\"}", 0);

done:
	xrtFree(fullPath);
	if (xid != local) xrtFree(xid);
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
