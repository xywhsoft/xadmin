/* v1 动态表单页与数据接口。GET 返回 schema/fieldTypes/values；POST 保存：
 * option 源经配置写入（含 authLevel 检查），其余走演示数据校验落盘。
 * 契约与错误文案保持 v1。 */
void Request_View_Form(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer;
	(void)objHost;
	(void)objReq;
	(void)objSession;

	LoadPage(objResp, 200, HTTP_CT_HTML, "form.html");
}

/* 两个入口读取和保存同一份配置。先检查权限，再把该配置交给调用方。 */
static xvalue* Form_LoadOption(str file, xvalue* session, XS_ResponseObject resp)
{
	xvalue* config = Option_LoadFile(file);
	if (!config) {
		Form_ReplyError(resp, "配置文件不存在或解析失败");
		return NULL;
	}
	int64 required = ValueInt(config, "authLevel");
	int64 level = session && xrtValueType(session) == XVALUE_OBJECT ? ValueInt(session, "authLevel") : 0;
	if (required > 0 && level < required) {
		xrtValueRelease(config);
		Form_ReplyError(resp, "权限不足");
		return NULL;
	}
	return config;
}

static void Form_ReplyFile(XS_ResponseObject resp, xvalue* session, bool option, str file)
{
	xvalue* schema;
	xvalue* values = NULL;
	if (!file || (*file && !Option_IsValidFileName(file))) {
		Form_ReplyError(resp, "非法的表单文件名");
		return;
	}
	if (!*file) file = option ? "global.json" : "demo_form.json";
	if (option) {
		xvalue* config = Form_LoadOption(file, session, resp);
		if (!config) return;
		schema = Form_CreateSchemaFromOptionConfig(config, &values);
		xrtValueRelease(config);
	} else {
		schema = Form_LoadFile(file);
		if (schema) {
			xvalue* demo = ValueGet(schema, "demoData");
			values = demo ? xrtValueRetain(demo) : ValueObject();
		}
	}
	if (!schema || !values) {
		xrtValueRelease(schema);
		xrtValueRelease(values);
		Form_ReplyError(resp, option ? "配置文件转表单失败" : "表单文件不存在或解析失败");
		return;
	}
	xvalue* data = ValueObject();
	bool ok = data && ValueSetText(data, "file", file) && ValueSetText(data, "source", option ? "option" : "form");
	ok = ValueSetOwn(data, "schema", schema) && ok;
	ok = ValueSetOwn(data, "fieldTypes", Form_LoadFieldTypes()) && ok;
	ok = ValueSetOwn(data, "values", values) && ok;
	if (ok) Form_ReplySuccess(resp, "表单数据获取成功", data);
	else {
		xrtValueRelease(data);
		Form_ReplyError(resp, "表单数据获取失败");
	}
}

static void Form_HandleRequest(XS_RequestObject req, XS_ResponseObject resp, xvalue* session, bool option)
{
	if (xsReqMethodID(req) == XHTTP_METHOD_GET) {
		if (!option) {
			char local[32], *source = Table_Filter(req, "source", local, sizeof(local));
			if (!source) { Form_ReplyError(resp, "非法的表单来源"); return; }
			option = !strcmp(source, "option");
			if (source != local) xrtFree(source);
		}
		char local[128], *file = Table_Filter(req, "file", local, sizeof(local));
		Form_ReplyFile(resp, session, option, file);
		if (file != local) xrtFree(file);
		return;
	}

	if (xsReqMethodID(req) == XHTTP_METHOD_POST) {
		xvalue* body = JsonParseN((str)xsReqBody(req), xsReqBodyLen(req));
		if (!body) {
			Form_ReplyError(resp, "请求数据格式错误");
			return;
		}
		const char* source = !option && ValueHas(body, "source") ? XA_Text(body, "source", INT_MAX) : "";
		if (!source) {
			Form_ReplyError(resp, "非法的表单来源");
			xrtValueRelease(body);
			return;
		}
		str file = (str)XA_Text(body, "file", INT_MAX);
		xvalue* data = ValueGet(body, "data");
		bool validFile = Option_IsValidFileName(file);
		if (!validFile || !data || xrtValueType(data) != XVALUE_OBJECT) {
			Form_ReplyError(resp, !validFile ? "非法的表单文件名" : "缺少 data 参数");
			xrtValueRelease(body);
			return;
		}
		str error = NULL;
		bool ok;
		option = option || !strcmp(source, "option");
		if (option) {
			xvalue* config = Form_LoadOption(file, session, resp);
			if (!config) { xrtValueRelease(body); return; }
			ok = Option_SaveFile(file, config, data, &error);
		} else ok = Form_SaveDemoData(file, data, &error);
		xrtValueRelease(body);
		if (ok) Form_ReplySuccess(resp, "表单保存成功", NULL);
		else Form_ReplyError(resp, error ? error : option ? "配置保存失败" : "表单数据保存失败");
		xrtFree(error);
		return;
	}
	LoadPage(resp, 404, HTTP_CT_HTML, "status/404.html");
}

void Request_Form(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost;
	Form_HandleRequest(objReq, objResp, objSession, false);
}
