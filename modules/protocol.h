/* 请求入口只负责连接新版请求视图与既有业务链。
 * 当前阶段为复用的预编译 SQL/可变缓存串行化整个业务区，正文读取在锁外。
 * 不能只给 sqlite3_step 加锁：bind → step → reset 必须作为一个整体保护。
 */
static void XAdmin_Dispatch(XAdminRequest* req, const RouteInfo* route, bool alias)
{
	xvalue* session; XAdminRouteProc proc = NULL; int i;
	PluginInstance* owner = route->PluginOwner;
	if (owner && (!owner->started || owner->stopping || G_PluginChannelsStopping)) {
		XA_Reply(req,503,"plugin is stopping",NULL,NULL); return;
	}
	if (route->bAdmin) {
		char id[128];
		xsReqCookieValue(req, "XSID", id, sizeof(id));
		session = Session_Acquire(true, id);
	} else {
		bool invalid=false;session=XA_RequestSession(req,&invalid);
		/* Invalid explicit Bearer never falls back to cookies or anonymous login. */
		bool duplicate=false;const xhttpfield* authorization=XA_Header(req,"Authorization",&duplicate);
		if(invalid&&(authorization||duplicate)){XA_Reply(req,401,"invalid bearer token",NULL,NULL);goto done;}
	}
	if(!route->bAdmin&&xsReqMethodID(req)!=XHTTP_METHOD_GET&&xsReqMethodID(req)!=XHTTP_METHOD_HEAD&&
	   xrtValueType(session)==XVALUE_OBJECT&&strcmp(req->path,"/api/v1/token/refresh")&&
	   strcmp(req->path,"/api/v1/login")&&strcmp(req->path,"/api/v1/register")&&!XA_RequestCSRF(req,session)){
		XA_Reply(req,403,"CSRF verification failed",NULL,NULL);goto done;
	}
	if (Option_AdminEntryEnabled() && route->bAdmin && xrtValueType(session) != XVALUE_OBJECT && !alias) {
		LoadPage(req, 404, HTTP_CT_HTML, "status/404.html");
		goto done;
	}
	if (route->bAuth) {
		bool ok = false;
		if (route->bAdmin && route->bPutLog) Logs_Add(req, session, route->bMaskBody);
		if (xrtValueType(session) == XVALUE_OBJECT) {
			int64 role = ValueInt(session, route->bAdmin ? "roleID" : "groupId");
			xvalue* rights = XAdminIDCacheGetValue(route->bAdmin ? G_CACHE_RoleAuth : G_CACHE_MemberGroupAuth, role);
			ok = ValueBool(rights, route->Path);
			if (!ok && route->AuthID > 0) ok = route->bAdmin ? Auth_DBRoleGetAccess(role, route->AuthID, NULL)
			                                : MemberAuth_DBGroupGetAccess(role, route->AuthID, NULL);
			if (!ok) {
				if (route->bAdmin) LoadPage(req, 403, HTTP_CT_HTML, "status/403.html");
				else XA_Reply(req,403,"forbidden",NULL,NULL);
				goto done;
			}
		} else {
			if (route->bAdmin) {
				char* headers = xrtFormat("Content-Type: text/plain\r\nLocation: %s\r\n", Option_GetAdminLoginPath());
				xsHttpReplyAuto(req, 302, headers, "", 0);
				xrtFree(headers);
			}
			else XA_Reply(req,401,"unauthorized",NULL,NULL);
			goto done;
		}
		if (route->bActive) {
			if (route->bAdmin) Session_ExtendAdmin(session); else Session_ExtendMember(session);
		}
	}
	for (i = 0; i < 10; i++) if (xsReqMethodID(req) == G_Methods[i]) proc = route->Proc[i];
	bool independent = route->bParallelRead &&
		(xsReqMethodID(req) == XHTTP_METHOD_GET || xsReqMethodID(req) == XHTTP_METHOD_HEAD);
	bool isolated = route->bIsolatedWrite &&
		(xsReqMethodID(req) == XHTTP_METHOD_POST || xsReqMethodID(req) == XHTTP_METHOD_DELETE);
	if (proc && owner && (independent || isolated)) {
		xvalue* snapshot = isolated ? xrtValueDeepClone(session) : NULL;
		if (isolated && !snapshot) { XA_Reply(req,503,"could not snapshot authorization",NULL,NULL); goto done; }
		owner->activeIo++;
		xrtMutexUnlock(G_RequestLock);
		proc(req->raw->server, req->raw->host, req, req, snapshot);
		xrtValueRelease(snapshot);
		xrtMutexLock(G_RequestLock);
		owner->activeIo--;
	} else if (proc) {
		xpattern* matcher = NULL;
		if (owner && owner->periodicGate) {
			if (req->param_count) matcher = xrtPatternRef(G_DynamicPattern);
			Plugin_LockPeriodicGate(owner);
			/* Another request may have matched while we waited. */
			G_PluginRouteParamCount = req->param_count;
			memcpy(G_PluginRouteParams, req->param_value, req->param_count * sizeof(*G_PluginRouteParams));
		}
		proc(req->raw->server, req->raw->host, req, req, session);
		if (owner && owner->periodicGate) Plugin_UnlockPeriodicGate(owner);
		if (matcher) xrtPatternRelease(matcher);
	} else RouteHTTP_Reply405(req, route);
done:
	xrtValueRelease(session);
}

static XS_RequestResult XAdmin_ResponseResult(const XAdminRequest* req)
{
	if (req->delivery) return Http_StartDelivery(req->raw, req->delivery);
	return req->replied && !req->reply_failed ? XS_OK : XS_HTTP_ERROR;
}

XS_RequestResult RequestProc(XS_HttpReq* raw)
{
	XAdminRequest req = {0}; char* target; char* query; RouteInfo route; RouteInfo* found;
	bool alias; const char* lookup; xnetaddr addr; xnetstream* stream;
	if (!G_Ready && !G_InstallMode)
		return ReplyText(raw, 503, "xadmin initialization failed") ? XS_OK : XS_HTTP_ERROR;
	req.raw = raw;
	target = xrtStrDupView(raw->head->Target);
	if (!target) return ReplyText(raw, 500, "out of memory") ? XS_OK : XS_HTTP_ERROR;
	query = strchr(target, '?');
	if (query) *query++ = 0;
	req.path = target; req.query = query ? query : "";
	req.query_size = query ? raw->head->Target.Size - (size_t)(query - target) : 0;
	snprintf(req.method, sizeof(req.method), "%.*s", (int)raw->head->Method.Size, raw->head->Method.Data);
	stream = raw->tcp ? raw->tcp : xrtTlsStreamTransport(raw->tls);
	if (xrtNetStreamRemote(stream, &addr)) xrtNetAddrText(&addr, req.remote, sizeof(req.remote));
	if (!ReqBodyRead(raw, &req.body, &req.body_size)) {
		xrtFree(target);
		return ReplyText(raw, 500, "request body read failed") ? XS_OK : XS_HTTP_ERROR;
	}
	xrtMutexLock(G_RequestLock);
	if (G_InstallMode) {
		/* 安装向导接管（v1 http.h 语义）：建库+业务段启动在锁内完成 */
		bool asset = (xsReqMethodID(&req) == XHTTP_METHOD_GET || xsReqMethodID(&req) == XHTTP_METHOD_HEAD)
			&& Install_IsPublicAsset(req.path);
		if (!asset) Install_RequestWizard(raw->host, &req);
		xrtMutexUnlock(G_RequestLock);
		XAdmin_RequestHeadersRelease(&req);
		xrtFree(req.body); xrtFree(target);
		return asset ? XS_FALLBACK : XAdmin_ResponseResult(&req);
	}
	if(!strncmp(req.path,"/api/v1/",8)&&xsReqMethodID(&req)==XHTTP_METHOD_OPTIONS){
		bool bad=false;const xhttpfield* method=XA_Header(&req,"Access-Control-Request-Method",&bad);
		const xhttpfield* headers=XA_Header(&req,"Access-Control-Request-Headers",&bad);
		bool allowed=!bad&&XA_CORSOrigin(raw).Size&&method&&
		    (xrtStrEqual(method->Value,XRT_STR_LITERAL("GET"))||xrtStrEqual(method->Value,XRT_STR_LITERAL("POST"))||
		     xrtStrEqual(method->Value,XRT_STR_LITERAL("PUT"))||xrtStrEqual(method->Value,XRT_STR_LITERAL("DELETE")));
		if(headers){
			const char* p=headers->Value.Data;const char* end=p+headers->Value.Size;
			while(p<end){const char* comma=memchr(p,',',(size_t)(end-p));const char* tail=comma?comma:end;
				while(p<tail&&(*p==' '||*p=='\t'))p++;while(tail>p&&(tail[-1]==' '||tail[-1]=='\t'))tail--;
				xstrview name=xrtStrViewN(p,(size_t)(tail-p));
				if(!xrtStrCaseEqual(name,XRT_STR_LITERAL("Authorization"))&&!xrtStrCaseEqual(name,XRT_STR_LITERAL("Content-Type"))&&
				   !xrtStrCaseEqual(name,XRT_STR_LITERAL("X-CSRF-Token"))&&!xrtStrCaseEqual(name,XRT_STR_LITERAL("Idempotency-Key")))allowed=false;
				p=comma?comma+1:end;
			}
		}
		if(allowed)xsHttpReplyAuto(&req,204,"Access-Control-Allow-Methods: GET, POST, PUT, DELETE\r\nAccess-Control-Allow-Headers: Authorization, Content-Type, X-CSRF-Token, Idempotency-Key\r\nAccess-Control-Max-Age: 300\r\n","",0);
		else XA_Reply(&req,403,"CORS preflight rejected",NULL,NULL);
		xrtMutexUnlock(G_RequestLock);XAdmin_RequestHeadersRelease(&req);xrtFree(req.body);xrtFree(target);
		return XAdmin_ResponseResult(&req);
	}
	alias = Option_AdminEntryIsMatch(req.path);
	lookup = alias ? "/admin/login" : req.path;
	found = RouteHTTP_Match(lookup, &req);
	if (found) {
		route = *found; XAdmin_Dispatch(&req, &route, alias);
		if (!req.replied && !req.deferred && !req.response_file) xsHttpReplyAuto(&req, 500, HTTP_CT_TEXT, "handler did not produce a response", 0);
	}
	bool handled = false;
	if (!found) {
		req.static_dispatch = true;
		handled = StandalonePage_Dispatch(req.path, &req) || Plugin_TryServeStatic(req.path, &req);
	}
	xrtMutexUnlock(G_RequestLock);
	XAdmin_FinishFile(&req);
	XAdmin_RequestHeadersRelease(&req);
	xrtFree(req.body);
	xrtFree(target);
	if (req.deferred) return XS_TAKEOVER;
	return found || handled ? XAdmin_ResponseResult(&req) : XS_FALLBACK;
}
