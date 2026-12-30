#include <limits.h>
/* 保留 v1 业务处理函数的参数形式，集中接入新版 XS_HttpReq。
 * 一个请求一个栈上视图；不使用线程局部/全局的“当前请求”。
 * path/query/body 等字符串只在处理函数返回之前有效。
 */
typedef XS_ServerInfo* XS_ServerObject;
typedef const XS_HostInfo* XS_HostObject;
typedef struct XAdminRequest {
	XS_HttpReq* raw;
	char* path;
	char* query;
	size_t query_size;
	char* body;
	size_t body_size;
	char remote[128];
	char method[32];
	/* 动态参数是借用视图，生命周期仅限当前处理函数。 */
	xstrview param_name[8], param_value[8];
	size_t param_count;
	bool replied, reply_failed;
	bool deferred; /* owned async route; protocol returns XS_TAKEOVER */
	bool streaming, stream_failed;
	bool static_dispatch;
	uint16 site_status; /* 前台页面保留原状态和 HTML 回退，其他文件按 200 发送。 */
	HttpDelivery* delivery;
	xfile response_file;
	size_t response_file_size;
	char* response_file_headers;
	XAdminDeadline stream_deadline;
	char* header_copy[64]; /* legacy C-string SDK views, owned for this request */
} XAdminRequest;
typedef XAdminRequest* XS_RequestObject;
typedef XAdminRequest* XS_ResponseObject;

/* Deferred callbacks own a connection on a separate thread. Wait for accepted
 * writes to drain before their owner closes it; a reactor-only send is unsafe. */
static int XAdmin_ReplyBinary(XS_RequestObject req, uint16 status,
	const xhttpfield* fields, size_t count, const void* body, size_t size,
	unsigned timeout_ms);
static int XAdmin_StreamFinish(XS_RequestObject req, bool success);

#define XHTTP_METHOD_GET XHTTP_METHOD_GET
#define XHTTP_METHOD_POST XHTTP_METHOD_POST
#define XHTTP_METHOD_PUT XHTTP_METHOD_PUT
#define XHTTP_METHOD_PATCH XHTTP_METHOD_PATCH
#define XHTTP_METHOD_DELETE XHTTP_METHOD_DELETE
#define XHTTP_METHOD_HEAD XHTTP_METHOD_HEAD
#define XHTTP_METHOD_OPTIONS XHTTP_METHOD_OPTIONS
#define xsReqPath(req) ((req)->path)
#define xsReqQuery(req) ((req)->query)
#define xsReqBody(req) ((req)->body)
#define xsReqBodyLen(req) ((req)->body_size)
#define xsReqRemote(req) ((req)->remote)
#define xsReqMethod(req) ((req)->method)
#define xsReqMethodID(req) ((req)->raw->head->MethodCode)

/* Reject rows early only when no direct write can fit them. The connection may
 * drain while the query runs, so do not charge pending bytes here. */
static xjsonwriteconfig Http_JsonConfig(XS_ResponseObject resp)
{
	xjsonwriteconfig config;
	xrtJsonWriteConfigInit(&config);
	if (!resp->deferred && xsReqMethodID(resp) == XHTTP_METHOD_HEAD) return config;
	size_t limit = resp->deferred ? 0 : Http_DirectCapacity(resp->raw);
	if (limit < HTTP_BUFFERED_BODY_MAX) limit = HTTP_BUFFERED_BODY_MAX;
	if (config.MaxOutputBytes > limit) config.MaxOutputBytes = limit;
	return config;
}

/* Escaping and framing can still put the result over the limit. Let each API
 * return its usual JSON error before the transport starts a plain text reply. */
static char* Http_JsonBody(XS_ResponseObject resp, const xvalue* data, size_t* size)
{
	if (!data) return NULL;
	xjsonwriteconfig config = Http_JsonConfig(resp);
	xjsonwriter* writer = xrtJsonWriterCreate(&config);
	char* json = writer && xrtJsonWriterValue(writer, data) && xrtJsonWriterFinish(writer) ?
		xrtJsonWriterTake(writer, size) : NULL;
	xrtJsonWriterFree(writer);
	return json;
}

/* 缺省字段保持原默认值。显式提供的字段不能截短或溢出后再保存。 */
static bool Http_OptionalText(const xvalue* body, const char* key, const char** out)
{
	xvalue* value = ValueGet(body, key);
	if (!value || xrtValueType(value) == XVALUE_NULL) return true;
	xstrview text;
	if (!xrtValueGetString(value, &text) || memchr(text.Data, 0, text.Size)) return false;
	*out = text.Data;
	return true;
}

static bool Http_OptionalInt(const xvalue* body, const char* key, int* out)
{
	xvalue* value = ValueGet(body, key);
	int64 n;
	if (!value) return true;
	if (!xrtValueGetInt(value, &n) || n < INT_MIN || n > INT_MAX) return false;
	*out = (int)n;
	return true;
}

/* SDK callers keep bounded copies. Host callers can take ownership of a
 * longer value without scanning or decoding the parameter a second time. */
static int XA_ReadParam(xstrview text, char delimiter, const char* name, char* out, size_t capacity, bool decode, char** full)
{
	if (!out || !capacity) return -1;
	if (full) *full = out;
	out[0] = 0;
	if (!text.Size) return -1;
	const char* item = text.Data;
	const char* limit = item + text.Size;
	size_t keyLen = strlen(name);
	while (item < limit) {
		const char* end = memchr(item, delimiter, limit - item);
		if (!end) end = limit;
		while (item < end && (*item == ' ' || *item == '\t')) item++;
		const char* equal = memchr(item, '=', end - item);
		if (equal && (size_t)(equal - item) == keyLen && !memcmp(item, name, keyLen)) {
			const char* src = equal + 1;
			size_t n = end - src;
			/* 编码参数须先完整校验再截断，避免漏掉缓冲区以外的 %00。 */
			bool encoded = decode && memchr(src, '%', n);
			if (!encoded && !full && n >= capacity) n = capacity - 1;
			char* value = n < capacity ? out : xrtStrDupN(src, n);
			if (!value) {
				if (full) *full = NULL;
				return -1;
			}
			if (value == out) memcpy(out, src, n);
			if (decode) {
				char* plus = memchr(value, '+', n);
				while (plus) {
					*plus++ = ' ';
					plus = memchr(plus, '+', value + n - plus);
				}
			}
			if (encoded && (!xrtPercentDecode(xrtStrViewN(value, n), value, n, &n) || memchr(value, 0, n))) {
				if (value != out) xrtFree(value);
				if (full) *full = NULL; /* 解码失败不能当作省略参数。 */
				out[0] = 0;
				return -1;
			}
			if (value != out) {
				if (full) {
					value[n] = 0;
					*full = value;
					return (int)n;
				}
				if (n >= capacity) n = capacity - 1;
				memcpy(out, value, n);
				xrtFree(value);
			}
			out[n] = 0;
			return (int)n;
		}
		item = end < limit ? end + 1 : end;
	}
	return -1;
}
static int xsReqQueryValue(XS_RequestObject req, const char* name, char* out, size_t capacity)
{
	return XA_ReadParam(xrtStrViewN(req->query, req->query_size), '&', name, out, capacity, true, NULL);
}
/* Distinguish an omitted or empty selector from an invalid nonempty one. */
static bool XA_ReadQueryInteger(XS_RequestObject req, const char* name, int64* value)
{
	char local[32], *text;
	int n = XA_ReadParam(xrtStrViewN(req->query, req->query_size), '&', name, local, sizeof(local), true, &text);
	if (n <= 0 || !xrtIntParse(xrtStrViewN(text, (size_t)n), 10, XNUMBER_PARSE_SPACE, value)) *value = 0;
	if (text != local) xrtFree(text);
	return n > 0;
}
static int64 XA_QueryInteger(XS_RequestObject req, const char* name)
{
	int64 value;
	XA_ReadQueryInteger(req, name, &value);
	return value;
}
static bool xsReqRouteValue(XS_RequestObject req, const char* name, xstrview* out)
{
	size_t i;
	if (!out) return false;
	*out = (xstrview){0};
	for (i = 0; i < req->param_count; i++) if (xrtStrEqual(req->param_name[i], xrtStrView(name))) {
		*out = req->param_value[i]; return true;
	}
	return false;
}
static int xsReqCookieValue(XS_RequestObject req, const char* name, char* out, size_t capacity)
{
	size_t i;
	if (!out || !capacity) return -1;
	out[0] = 0;
	for (i = 0; i < req->raw->head->FieldCount; i++) {
		const xhttpfield* field = &req->raw->head->Fields[i];
		if (xrtStrCaseEqual(field->Name, XRT_STR_LITERAL("Cookie"))) {
			int found = XA_ReadParam(field->Value, ';', name, out, capacity, false, NULL);
			if (found >= 0) return found;
		}
	}
	return -1;
}

/* v1 的原始响应头只在这里拆成新版 xhttpfield，不修改业务 JSON 格式。
 * Content-Length 由新发送层统一生成，避免双重长度与响应拆分。
 */
static int xsHttpReplyAuto(XS_ResponseObject req, int code, const char* headers, const void* body, size_t size)
{
	xhttpfield fields[13]; size_t count = 0;
	xstrview content_type = {0};
	bool ok;
	if (!req || req->replied) return -1;
	if (!size && body) size = strlen((const char*)body);
	/* Both send paths format the header block before releasing the request lock. */
	for (const char* line = headers; line && *line;) {
		const char* next = strstr(line, "\r\n");
		const char* end = next ? next : line + strlen(line);
		const char* colon = memchr(line, ':', end - line);
		if (colon) {
			xstrview name = xrtStrViewN(line, colon - line);
			const char* start = colon + 1;
			while (start < end && (*start == ' ' || *start == '\t')) ++start;
			xstrview value = xrtStrViewN(start, end - start);
			if (xrtStrCaseEqual(name, XRT_STR_LITERAL("Content-Type"))) content_type = value;
			else if (!xrtStrCaseEqual(name, XRT_STR_LITERAL("Content-Length")) &&
				!(req->deferred && (xrtStrCaseEqual(name, XRT_STR_LITERAL("Connection")) ||
				 xrtStrCaseEqual(name, XRT_STR_LITERAL("Transfer-Encoding"))))) {
				if (count == 10) return -1;
				fields[count++] = (xhttpfield){name, value};
			}
		}
		line = next ? next + 2 : NULL;
	}
	if (req->deferred) {
		if (content_type.Data) fields[count++] = (xhttpfield){XRT_STR_LITERAL("Content-Type"),content_type};
		xstrview origin = XA_CORSOrigin(req->raw);
		if (origin.Size) {
			fields[count++] = (xhttpfield){XRT_STR_LITERAL("Access-Control-Allow-Origin"),origin};
			fields[count++] = (xhttpfield){XRT_STR_LITERAL("Vary"),XRT_STR_LITERAL("Origin")};
		}
		/* The bounded sender releases G_RequestLock while waiting. It owns
		 * framing and marks replied before writing, so a partial failure can
		 * never fall through to a second response on the same connection. */
		ok = XAdmin_ReplyBinary(req,(uint16)code,fields,count,body,size,30000) == 0;
	} else {
		ok = ReplyRawHeaders(req->raw, (uint16)code, content_type, body, size, fields, count,
			body ? NULL : req->response_file, &req->delivery);
		req->replied = true;
		req->reply_failed = !ok;
	}
	return ok ? 0 : -1;
}
/* 分发期间完成授权和打开。成功时接管文件句柄并复制响应头，锁外读取。 */
static int XAdmin_QueueFile(XS_ResponseObject req, xfile file, size_t size, const char* headers)
{
	if (!req || req->deferred || req->replied || req->response_file || !file || !headers) return -1;
	char* copy = xrtStrDup(headers);
	if (!copy) return -1;
	req->replied = true; /* A queued file excludes another reply or deferred takeover. */
	req->response_file = file;
	req->response_file_size = size;
	req->response_file_headers = copy;
	return 0;
}

int XAdmin_ReplyStaticFile(XS_ResponseObject req, xfile file, size_t size, const char* headers)
{
	return req && req->static_dispatch ? XAdmin_QueueFile(req, file, size, headers) : -1;
}

static void XAdmin_FinishFile(XAdminRequest* req)
{
	if (!req->response_file) return;
	req->replied = false; /* Dispatch has ended. Only the host can send now. */
	size_t size = req->response_file_size, read = 0;
	bool head = xsReqMethodID(req) == XHTTP_METHOD_HEAD;
	bool stream = !head && size && Http_NeedsDrain(req->raw, size);
	void* data = !stream && !head && size ? xrtMalloc(size) : NULL;
	bool ok = stream || head || !size || (data && xrtReadFull(req->response_file, data, size, &read) && read == size);
	if (ok) xsHttpReplyAuto(req, req->site_status ? req->site_status : 200, req->response_file_headers, stream ? NULL : data ? data : "", size);
	else if (req->site_status) xsHttpReplyAuto(req, 404, req->response_file_headers, "<h1>404</h1>", 0);
	else if (!req->static_dispatch) xsHttpReplyAuto(req, 500, "Content-Type: application/json; charset=utf-8\r\n", "{\"error\":\"Failed to read file\"}", 0);
	else xsHttpReplyAuto(req, 500, "Content-Type: text/plain; charset=utf-8\r\nCache-Control: no-store\r\n", "Could not read static file", 0);
	if (!req->delivery || !req->delivery->file) xrtClose(req->response_file);
	xrtFree(data);
	xrtFree(req->response_file_headers);
}

/* Consume the result even on failure. Release the tree before queuing a copy. */
static void Http_ReplyJsonOwn(XS_ResponseObject resp, const char* headers, xvalue* result)
{
	size_t size = 0;
	char* json = Http_JsonBody(resp, result, &size);
	xrtValueRelease(result);
	if (json) xsHttpReplyAuto(resp, 200, headers, json, size);
	else xsHttpReplyAuto(resp, 500, headers, "{\"result\":false,\"code\":1,\"message\":\"响应编码失败\"}", 0);
	xrtFree(json);
}

static int xsHttpReplyFormat(XS_ResponseObject req, int code, const char* headers, const char* format, ...)
{
	va_list args; int count; char* text; int result;
	va_start(args, format); count = vsnprintf(NULL, 0, format, args); va_end(args);
	if (count < 0) return -1;
	text = xrtMalloc((size_t)count + 1);
	if (!text) return -1;
	va_start(args, format); vsnprintf(text, (size_t)count + 1, format, args); va_end(args);
	result = xsHttpReplyAuto(req, code, headers, text, count);
	xrtFree(text);
	return result;
}

/* 管理端沿用 HTTP 200 + result/message 契约；失败时不返回旧记录 ID。 */
static bool ReplyIfWriteFailed(XS_ResponseObject resp, bool written)
{
	if (written) return false;
	xsHttpReplyAuto(resp, 200, "Content-Type: application/json; charset=utf-8\r\n",
		"{\"result\":false,\"message\":\"数据库写入失败或记录不存在！\"}", 0);
	return true;
}

const char* XAdmin_PluginReqHeader(XS_RequestObject objReq, const char* sName)
{
	/* HTTP names are case-insensitive, and xrt fields are length-bearing views,
	 * not C strings. Keep a request-owned, NUL-terminated copy for legacy ABI. */
	size_t i, index = 64; const xhttpfield* found = NULL;
	XAdminRequest* req = (XAdminRequest*)objReq;
	if (!req || !req->raw || !req->raw->head || !sName || !sName[0]) return NULL;
	for (i = 0; i < req->raw->head->FieldCount; i++) {
		const xhttpfield* f = &req->raw->head->Fields[i];
		if (xrtStrCaseEqual(f->Name,xrtStrView(sName))) {
			if (found) return NULL;
			found = f; index = i;
		}
	}
	if (!found || index >= 64 || found->Value.Size > 32768 ||
		memchr(found->Value.Data,0,found->Value.Size)) return NULL;
	if (!req->header_copy[index]) req->header_copy[index] = xrtStrDupN(found->Value.Data,found->Value.Size);
	return req->header_copy[index];
}
/* New bounded helper avoids borrowing a cache pointer. >=0 bytes copied,
 * -1 absent, -2 invalid/duplicate/insufficient capacity; output cleared. */
static int XAdmin_ReqHeaderCopy(XS_RequestObject req,const char* name,char* out,size_t capacity)
{
	const xhttpfield* found = NULL; size_t i;
	if (out && capacity) out[0] = 0;
	if (!req || !req->raw || !req->raw->head || !name || !name[0] || !out || !capacity) return -2;
	for (i=0;i<req->raw->head->FieldCount;i++) if (xrtStrCaseEqual(req->raw->head->Fields[i].Name,xrtStrView(name))) {
		if (found) return -2; found = &req->raw->head->Fields[i];
	}
	if (!found) return -1;
	if (found->Value.Size >= capacity || found->Value.Size > 32768 || memchr(found->Value.Data,0,found->Value.Size)) return -2;
	memcpy(out,found->Value.Data,found->Value.Size);out[found->Value.Size]=0;return (int)found->Value.Size;
}
static void XAdmin_RequestHeadersRelease(XAdminRequest* req)
{
	size_t i;for(i=0;i<64;i++)if(req->header_copy[i]) {
		xrtSecureZero(req->header_copy[i],strlen(req->header_copy[i]));xrtFree(req->header_copy[i]);req->header_copy[i]=NULL;
	}
}

const char* XAdmin_ReqBody(XS_RequestObject objReq)
{
	return objReq ? ((XAdminRequest*)objReq)->body : NULL;
}

size_t XAdmin_ReqBodyLen(XS_RequestObject objReq)
{
	return objReq ? ((XAdminRequest*)objReq)->body_size : 0;
}

/* LoadPage 由应用模块直接提供（单翻译单元），无需包装。 */
