/*
 * HTTP 请求与响应辅助函数
 *
 * xServer 把解析后的 xrt HTTP 对象直接交给应用。下面这些小函数只负责
 * 普通网站最常见的重复工作：读取完整 body、生成响应头和返回常用内容。
 * 它们不创建新的 Request/Response 对象，也不保存任何请求级全局状态。
 */



/* 大响应在回调结束后由有界发送线程接管。动态正文连同响应头一并复制，
 * 静态文件只转交已打开的句柄。工作线程不借用请求或插件的内存。 */
typedef struct HttpDelivery {
	XS_HttpReq raw;
	xfile file;
	size_t fileSize, length, capacity;
	unsigned char wire[];
} HttpDelivery;

#define HTTP_BUFFERED_BODY_MAX (32u * 1024u * 1024u)

/* Keep TLS sends at one plaintext record and respect the fixed TCP write limit. */
static size_t Http_SendBatch(XS_HttpReq* raw)
{
	if (raw->tls) return 16384;
	size_t limit = xrtNetStreamWriteLimit(raw->tcp);
	return limit < 256u * 1024u ? limit : 256u * 1024u;
}

/* Reserve space for headers and TLS records before committing a direct write. */
static size_t Http_DirectCapacity(XS_HttpReq* raw)
{
	size_t limit = raw->tls ? XTLS_SEND_LIMIT_DEFAULT : xrtNetStreamWriteLimit(raw->tcp);
	return limit > 8192 ? limit - 8192 : 0;
}

static bool Http_NeedsDrain(XS_HttpReq* raw, size_t size)
{
	size_t pending = raw->tls ? xrtTlsStreamPending(raw->tls) : xrtNetStreamPending(raw->tcp);
	size_t capacity = Http_DirectCapacity(raw);
	return size > capacity || pending > capacity - size;
}

static bool ReplyText(XS_HttpReq* req, uint16 status, const char* text);

/* 返回一段完整 HTTP 内容，并允许调用方附加少量响应头。
 *
 * Content-Length 与 Content-Type 在这里统一生成。HEAD 响应保留 GET 应有的
 * Content-Length，但不发送正文，路由处理函数无需再写一份 HEAD 版本。 */
static bool ReplyRawHeaders(
	XS_HttpReq* pReq,
	uint16 iStatus,
	xstrview contentType,
	const void* pBody,
	size_t iBodySize,
	const xhttpfield* arrExtra,
	size_t iExtraCount,
	xfile file,
	HttpDelivery** pending
)
{
	char arrHead[4096];
	char arrLength[32];
	xhttpfield arrField[15];
	size_t iFieldCount = 0;
	size_t iHeadSize = 0;
	size_t i;
	xstrview tReason;

	if ( pReq == NULL || pReq->head == NULL ||
	     (!pBody && !file && iBodySize) || iExtraCount > 10 ) return false;
	size_t sendSize = pReq->head->MethodCode == XHTTP_METHOD_HEAD ? 0 : iBodySize;
	bool drain = pending && sendSize && (file || Http_NeedsDrain(pReq, sendSize));

	snprintf(arrLength, sizeof(arrLength), "%llu",
		(unsigned long long)iBodySize);
	arrField[iFieldCount].Name = XRT_STR_LITERAL("Content-Length");
	arrField[iFieldCount].Value = xrtStrView(arrLength);
	iFieldCount++;
	if (contentType.Data) {
		arrField[iFieldCount].Name = XRT_STR_LITERAL("Content-Type");
		arrField[iFieldCount].Value = contentType;
		iFieldCount++;
	}
	for ( i = 0; i < iExtraCount; i++ ) {
		if (!drain || !xrtStrCaseEqual(arrExtra[i].Name, XRT_STR_LITERAL("Connection")))
			arrField[iFieldCount++] = arrExtra[i];
	}
	if (drain || (pReq->head->Flags & XHTTP1_CONNECTION_CLOSE)) {
		arrField[iFieldCount].Name = XRT_STR_LITERAL("Connection");
		arrField[iFieldCount++].Value = XRT_STR_LITERAL("close");
	}
	xstrview origin = XA_CORSOrigin(pReq);
	if (origin.Size) {
		arrField[iFieldCount].Name = XRT_STR_LITERAL("Access-Control-Allow-Origin");
		arrField[iFieldCount++].Value = origin;
		arrField[iFieldCount].Name = XRT_STR_LITERAL("Vary");
		arrField[iFieldCount++].Value = XRT_STR_LITERAL("Origin");
	}

	tReason = xrtHttpStatusText(iStatus);
	if ( !xrtHttp1ResponseWrite(XHTTP_VERSION_1_1, iStatus, tReason,
		arrField, iFieldCount, arrHead, sizeof(arrHead), &iHeadSize) ) {
		return false;
	}
	if (drain) {
		/* 内存副本沿用异步二进制响应的上限，文件按块发送。 */
		if (!file && sendSize > HTTP_BUFFERED_BODY_MAX)
			return ReplyText(pReq, 500, "response too large to buffer");
		size_t length = iHeadSize + (file ? 0 : sendSize);
		/* File delivery reuses the header buffer after the header drains. */
		size_t capacity = file ? Http_SendBatch(pReq) : 0;
		if (capacity < length) capacity = length;
		HttpDelivery* job = xrtMalloc(sizeof(*job) + capacity);
		if (!job) return ReplyText(pReq, 503, "response buffer unavailable");
		job->file = file;
		job->fileSize = file ? sendSize : 0;
		job->length = length;
		job->capacity = capacity;
		memcpy(job->wire, arrHead, iHeadSize);
		if (!file) memcpy(job->wire + iHeadSize, pBody, sendSize);
		*pending = job;
		return true;
	}
	xnetspan spans[] = {{(cbytes)arrHead, iHeadSize}, {(cbytes)pBody, sendSize}};
	if (pReq->tls) {
		size_t written = 0;
		return xrtTlsStreamSendVec(pReq->tls, spans, sendSize ? 2 : 1, &written) == XTLS_OK &&
			written == iHeadSize + sendSize;
	}
	return pReq->tcp && xrtNetStreamSendVec(pReq->tcp, spans, sendSize ? 2 : 1) == XNET_RESULT_OK;
}

static bool ReplyText(XS_HttpReq* req, uint16 status, const char* text)
{
	return ReplyRawHeaders(req, status, XRT_STR_LITERAL("text/plain; charset=utf-8"), text, strlen(text), NULL, 0, NULL, NULL);
}

/* XS 已缓存并校验完整请求，后面可能紧跟下一条请求。一个窗口内可连续
 * 发布多个 DATA。跨窗口的尾部字段从尚未消费的位置重读，窗口与 XS 上限一致。 */
static bool ReqBodyChunks(xhttp1body* body, const xnetbuf* input, char** text, size_t* size)
{
	unsigned char window[16384];
	xbuffer output = {0};
	size_t available = xrtNetBufSize(input);
	for (size_t offset = 0; offset < available; ) {
		size_t n = available - offset, pos = 0;
		if (n > sizeof(window)) n = sizeof(window);
		if (xrtNetBufPeek(input, offset, window, n) != n) break;
		while (pos < n) {
			size_t used = 0;
			xbytesview data;
			xhttp1errorinfo error;
			xhttp1bodystatus status = xrtHttp1BodyRead(body,
				(xbytesview){window + pos, n - pos}, false, &used, &data, &error);
			if (status == XHTTP1_BODY_DONE) {
				if (!output.Size) return true;
				if (!xrtBufferAppendByte(&output, 0)) goto failed;
				*size = output.Size - 1;
				*text = (char*)xrtBufferTake(&output, NULL, NULL);
				return *text != NULL;
			}
			if (status == XHTTP1_BODY_DATA) {
				if (!used || !xrtBufferAppend(&output, data)) goto failed;
			} else if (status != XHTTP1_BODY_MORE) goto failed;
			pos += used;
			if (status == XHTTP1_BODY_MORE) break;
		}
		if (!pos) break;
		offset += pos;
	}
failed:
	xrtBufferUnit(&output);
	return false;
}

/* 空正文保持 NULL。定长正文一次复制到最终缓冲，仍由 XRT 推进读取状态，
 * 确保异步接管时 XS 按实际消费的字节数移交连接。 */
static bool ReqBodyRead(XS_HttpReq* req, char** text, size_t* size)
{
	*text = NULL;
	*size = 0;
	xhttp1body* body = req->body;
	if (!body || body->Mode == XHTTP1_BODY_NONE || body->Mode == XHTTP1_BODY_TUNNEL) return true;
	const xnetbuf* input = req->tls ? xrtTlsStreamBuffer(req->tls) : xrtNetStreamBuffer(req->tcp);
	if (!input) return false;
	if (body->Mode == XHTTP1_BODY_CHUNKED) return ReqBodyChunks(body, input, text, size);
	if (body->Mode != XHTTP1_BODY_FIXED || body->Remaining > xrtNetBufSize(input)) return false;
	size_t n = (size_t)body->Remaining, used = 0;
	if (!n) return true;
	if (n == (size_t)-1) return false;
	char* value = xrtMalloc(n + 1);
	xbytesview data;
	xhttp1errorinfo error;
	if (!value || xrtNetBufPeek(input, 0, value, n) != n ||
		xrtHttp1BodyRead(body, (xbytesview){(cbytes)value, n}, false, &used, &data, &error) != XHTTP1_BODY_DATA ||
		used != n || data.Size != n || !xrtHttp1BodyDone(body)) {
		xrtFree(value);
		return false;
	}
	value[n] = 0;
	*text = value;
	*size = n;
	return true;
}
