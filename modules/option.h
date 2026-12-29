
typedef struct OptionNamespaceCheckContext {
	str sNamespace;
	str sExcludeFileName;
	bool bFound;
} OptionNamespaceCheckContext;

typedef struct OptionListContext {
	xvalue* arrFiles;
} OptionListContext;

static str Option_StrOrEmpty(str sText)
{
	return sText ? sText : (str)"";
}

/* 内建字段在读取时补齐，升级旧配置无需替换用户的 global.json。
 * 只有显式保存时才将补齐后的定义写回文件。 */
static void Option_EnsureGlobalSettings(xvalue* config)
{
	const char* ns = ValueText(config, "namespace");
	xvalue* classes = ValueGet(config, "classList");
	if (!ns || strcmp(ns, "global") || xrtValueType(classes) != XVALUE_ARRAY) return;
	for (size_t n = 0; n < GLOBAL_SETTING_COUNT; n++) {
		const GlobalSettingSpec* spec = &G_GlobalSettings[n];
		xvalue* field = NULL; xvalue* group = NULL;
		for (size_t i = 0; i < ValueCount(classes); i++) {
			xvalue* candidateGroup = xrtValueArrayGet(classes, i);
			const char* title = ValueText(candidateGroup, "title");
			if (title && !strcmp(title, spec->group)) group = candidateGroup;
			xvalue* options = ValueGet(candidateGroup, "options");
			for (size_t j = 0; j < ValueCount(options); j++) {
				xvalue* candidate = xrtValueArrayGet(options, j);
				const char* name = ValueText(candidate, "name");
				if (name && !strcmp(name, spec->name)) field = candidate;
			}
		}
		if (!field) {
			if (!group) {
				group = ValueObject();
				ValueSetText(group, "title", spec->group);
				ValueSetOwn(group, "options", ValueArray());
				ValueArrayOwn(classes, group);
			}
			field = ValueObject();
			ValueSetText(field, "name", spec->name);
			ValueArrayOwn(ValueGet(group, "options"), field);
		}
		ValueSetText(field, "title", spec->title);
		ValueSetText(field, "desc", spec->desc);
		ValueSetText(field, "type", spec->boolean ? "switch" : "int");
		ValueSetBool(field, "required", !spec->boolean);
		if (!spec->boolean) {
			ValueSetInt(field, "min", spec->minimum);
			ValueSetInt(field, "max", spec->maximum);
			ValueSetInt(field, "step", 1);
		}
		if (!Global_ValidSetting(spec, ValueGet(field, "value"))) {
			if (spec->boolean) ValueSetBool(field, "value", spec->fallback != 0);
			else ValueSetInt(field, "value", spec->fallback);
		}
	}
}

static bool Option_IsSpaceChar(char c)
{
	return (c == ' ') || (c == '\t') || (c == '\r') || (c == '\n');
}

static xvalue* Option_CreateSharedTableValue()
{
	xvalue* pVal = ValueObject();
	if ( pVal != NULL ) {
		XAdminValuePublishShared(pVal);
	}
	return pVal;
}

static xvalue* Option_CreateSharedArrayValue()
{
	xvalue* pVal = ValueArray();
	if ( pVal != NULL ) {
		XAdminValuePublishShared(pVal);
	}
	return pVal;
}

typedef struct OptionSharedCloneTableContext {
	xvalue* tblSrc;
	xvalue* tblDst;
} OptionSharedCloneTableContext;

static xvalue* Option_CloneSharedValue(xvalue* objSrc);

static bool Option_CloneSharedTableItemProc(xstrview key, xvalue* value, void* context)
{
	OptionSharedCloneTableContext* ctx = (OptionSharedCloneTableContext*)context;
	xvalue* src;
	xvalue* dst;

	(void)value;
	if (!ctx || !ctx->tblSrc || !ctx->tblDst) return false;

	src = xrtValueObjectGet(ctx->tblSrc, key);
	dst = Option_CloneSharedValue(src);
	if (dst != NULL) xrtValueObjectSetNew(ctx->tblDst, key, dst);
	return false;
}

static xvalue* Option_CloneSharedValue(xvalue* objSrc)
{
	xvalue* objDst = NULL;
	int iType;

	if ( objSrc == NULL ) {
		return NULL;
	}

	iType = xrtValueType(objSrc);
	switch ( iType ) {
		case XVALUE_NULL:
			return xrtValueNull();
		case XVALUE_BOOL:
			return xrtValueBool(ValueBoolOf(objSrc));
		case XVALUE_INT:
			return xrtValueInt(ValueIntOf(objSrc));
		case XVALUE_FLOAT:
			return xrtValueFloat(ValueFloatOf(objSrc));
		case XVALUE_STRING:
			{
			xstrview text = {0};
			(void)xrtValueGetString(objSrc, &text);
			return xrtValueString(text);
		}
		case XVALUE_TIME:
			return xrtValueTime(ValueTimeOf(objSrc));
		case XVALUE_ARRAY:
			objDst = Option_CreateSharedArrayValue();
			if ( objDst != NULL ) {
				uint32 iCount = ValueCount(objSrc);
				for ( uint32 i = 0; i < iCount; i++ ) {
					xvalue* objItem = Option_CloneSharedValue(xrtValueArrayGet(objSrc, i));
					if ( objItem != NULL ) {
						ValueArrayOwn(objDst, objItem);
					}
				}
			}
			return objDst;
		case XVALUE_OBJECT:
			objDst = Option_CreateSharedTableValue();
			if ( objDst != NULL ) {
				OptionSharedCloneTableContext tCtx;
				tCtx.tblSrc = objSrc;
				tCtx.tblDst = objDst;
				ValueWalk(objSrc, Option_CloneSharedTableItemProc, &tCtx);
			}
			return objDst;
		default:
			return xrtValueDeepClone(objSrc);
	}
}

static bool Option_HasNonSpaceText(const char* sText)
{
	if ( sText == NULL ) {
		return false;
	}

	while ( *sText ) {
		if ( !Option_IsSpaceChar(*sText) ) {
			return true;
		}
		sText++;
	}

	return false;
}

static str Option_NormalizeAdminEntryPath(str sPath)
{
	const char* sStart;
	const char* sEnd;
	size_t iLen;
	size_t iWrite = 0;
	str sOut;
	size_t i;

	if ( sPath == NULL ) {
		return NULL;
	}

	sStart = sPath;
	while ( *sStart && Option_IsSpaceChar(*sStart) ) {
		sStart++;
	}
	sEnd = sStart + strlen(sStart);
	while ( (sEnd > sStart) && Option_IsSpaceChar(*(sEnd - 1)) ) {
		sEnd--;
	}
	if ( sEnd <= sStart ) {
		return NULL;
	}

	iLen = (size_t)(sEnd - sStart);
	sOut = xrtMalloc(iLen + 2);
	if ( sOut == NULL ) {
		return NULL;
	}

	if ( sStart[0] != '/' ) {
		sOut[iWrite++] = '/';
	}

	for ( i = 0; i < iLen; i++ ) {
		char c = sStart[i];
		if ( (c == '?') || (c == '#') ) {
			break;
		}
		sOut[iWrite++] = c;
	}
	sOut[iWrite] = '\0';

	while ( (iWrite > 1) && (sOut[iWrite - 1] == '/') ) {
		sOut[--iWrite] = '\0';
	}

	if ( iWrite == 0 ) {
		xrtFree(sOut);
		return NULL;
	}

	if ( strcmp(sOut, "/") == 0 ) {
		xrtFree(sOut);
		return NULL;
	}

	// 保留 /admin 作为默认后台入口，自定义安全入口不得继续占用 admin 前缀。
	if ( (strcmp(sOut, "/admin") == 0) || (strncmp(sOut, "/admin/", 7) == 0) ) {
		xrtFree(sOut);
		return NULL;
	}

	return sOut;
}

static bool Option_AdminEntryConflictsRoute(const char* sPath)
{
	if ( (sPath == NULL) || (sPath[0] == '\0') || (G_StaticRouteTableHTTP == NULL) ) {
		return false;
	}

	return xrtMapGet(G_StaticRouteTableHTTP, KeyView(sPath)) != NULL;
}

static bool Option_IsAdminEntryPathValid(const char* sPath)
{
	str sNormalized;
	bool bValid;

	if ( !Option_HasNonSpaceText(sPath) ) {
		return true;
	}

	sNormalized = Option_NormalizeAdminEntryPath((str)sPath);
	if ( sNormalized == NULL ) {
		return false;
	}

	bValid = !Option_AdminEntryConflictsRoute(sNormalized);
	xrtFree(sNormalized);
	return bValid;
}

static bool Option_IsAdminEntryTokenChar(char c)
{
	return ((c >= 'a') && (c <= 'z')) || ((c >= 'A') && (c <= 'Z')) || ((c >= '0') && (c <= '9'));
}

str Option_GenerateAdminEntryPath()
{
	int iTry;

	for ( iTry = 0; iTry < 16; iTry++ ) {
		char sToken[33];
		int iWrite = 0;
		int iSeedTry;

		for ( iSeedTry = 0; iSeedTry < 8 && iWrite < 32; iSeedTry++ ) {
			str sSeed = Util_Token();
			int iRead;

			if ( sSeed == NULL ) {
				break;
			}

			for ( iRead = 0; sSeed[iRead] != '\0' && iWrite < 32; iRead++ ) {
				char c = sSeed[iRead];

				if ( !Option_IsAdminEntryTokenChar(c) ) {
					continue;
				}
				if ( (c >= 'A') && (c <= 'Z') ) {
					c = (char)(c - 'A' + 'a');
				}
				sToken[iWrite++] = c;
			}
			xrtFree(sSeed);
		}

		while ( iWrite < 32 ) {
			const char sHex[] = "0123456789abcdef";
			uint64 iFill = (uint64)XAdmin_UnixNowUs() + (uint64)(iTry + 1) * 1315423911ull + (uint64)(iWrite * 2654435761ull);
			sToken[iWrite++] = sHex[iFill & 0x0f];
		}
		sToken[32] = '\0';

		{
			str sPath = xrtMalloc(34);
			if ( sPath == NULL ) {
				return NULL;
			}
			sPath[0] = '/';
			memcpy(sPath + 1, sToken, 33);
			if ( Option_IsAdminEntryPathValid(sPath) ) {
				return sPath;
			}
			xrtFree(sPath);
		}
	}

	{
		str sPath = xrtStrDup("/0123456789abcdef0123456789abcdef");
		if ( sPath && Option_IsAdminEntryPathValid(sPath) ) {
			return sPath;
		}
		if ( sPath ) {
			xrtFree(sPath);
		}
	}

	return xrtStrDup("/fedcba9876543210fedcba9876543210");
}

str Option_GetGlobalText(const char* sName, const char* sDefaultValue)
{
	xvalue* tblGlobal;
	str sValue;

	if ( (G_Option == NULL) || (xrtValueType(G_Option) != XVALUE_OBJECT) ) {
		return (str)(sDefaultValue ? sDefaultValue : "");
	}

	tblGlobal = ValueGet(G_Option, "global");
	if ( (tblGlobal == NULL) || (xrtValueType(tblGlobal) != XVALUE_OBJECT) ) {
		return (str)(sDefaultValue ? sDefaultValue : "");
	}

	sValue = ValueText(tblGlobal, sName);
	if ( Option_HasNonSpaceText(sValue) ) {
		return sValue;
	}

	return (str)(sDefaultValue ? sDefaultValue : "");
}

void Option_RefreshAdminEntryConfig()
{
	xvalue* tblGlobal;
	str sAdminPath = NULL;

	G_AdminEntryEnabled = false;
	if ( G_AdminEntryPath != NULL ) {
		xrtFree(G_AdminEntryPath);
		G_AdminEntryPath = NULL;
	}

	if ( (G_Option == NULL) || (xrtValueType(G_Option) != XVALUE_OBJECT) ) {
		return;
	}

	tblGlobal = ValueGet(G_Option, "global");
	if ( (tblGlobal == NULL) || (xrtValueType(tblGlobal) != XVALUE_OBJECT) ) {
		return;
	}

	sAdminPath = Option_NormalizeAdminEntryPath(ValueText(tblGlobal, "cp_url"));
	if ( Option_AdminEntryConflictsRoute(sAdminPath) ) {
		xrtFree(sAdminPath);
		sAdminPath = NULL;
	}
	if ( sAdminPath != NULL ) {
		G_AdminEntryPath = sAdminPath;
		G_AdminEntryEnabled = true;
		printf("[option] protected admin entry enabled\n");
		fflush(stdout);
	}
}

bool Option_AdminEntryEnabled()
{
	return G_AdminEntryEnabled && (G_AdminEntryPath != NULL) && (G_AdminEntryPath[0] != '\0');
}

bool Option_AdminEntryIsMatch(const char* sPath)
{
	if ( !Option_AdminEntryEnabled() || (sPath == NULL) ) {
		return false;
	}
	return strcmp(sPath, G_AdminEntryPath) == 0;
}

const char* Option_GetAdminLoginPath()
{
	if ( Option_AdminEntryEnabled() ) {
		return G_AdminEntryPath;
	}
	return "/admin/login";
}



bool Option_IsValidFileName(const char* sFileName)
{
	size_t iLen;
	size_t iBaseLen;
	size_t i;

	if ( (sFileName == NULL) || (sFileName[0] == '\0') ) {
		return false;
	}

	iLen = strlen(sFileName);
	if ( (iLen <= 5) || (strcmp(sFileName + iLen - 5, ".json") != 0) ) {
		return false;
	}

	iBaseLen = iLen - 5;
	for ( i = 0; i < iBaseLen; i++ ) {
		char c = sFileName[i];
		bool bOK = ((c >= 'a') && (c <= 'z')) || ((c >= 'A') && (c <= 'Z')) || ((c >= '0') && (c <= '9')) || (c == '_') || (c == '-');
		if ( !bOK ) {
			return false;
		}
	}

	return true;
}



str Option_BuildFilePath(str sFileName)
{
	return xrtPathJoin(OptionPath, sFileName);
}



str Option_BuildViewHref(str sFileName)
{
	return xrtFormat(MENU_OPTION_HREF "%s", Option_StrOrEmpty(sFileName));
}



/* DirScan 传入完整文件路径，末级名称借用到回调结束。扩展名必须完整匹配。 */
static const char* Option_JsonName(const char* path)
{
	xpathparts parts;
	return path && xrtPathParse(xrtStrView(path), XPATH_NATIVE, &parts) &&
		xrtStrCaseEqual(parts.Ext, XRT_STR_LITERAL(".json")) ? parts.Name.Data : NULL;
}

int Option_CountFields(xvalue* tblConfig)
{
	int iCount = 0;
	xvalue* arrClassList = ValueGet(tblConfig, "classList");

	if ( (arrClassList == NULL) || (xrtValueType(arrClassList) != XVALUE_ARRAY) ) {
		return 0;
	}

	for ( uint32 i = 0; i < ValueCount(arrClassList); i++ ) {
		xvalue* tblClass = xrtValueArrayGet(arrClassList, i);
		xvalue* arrOptions;

		if ( (tblClass == NULL) || (xrtValueType(tblClass) != XVALUE_OBJECT) ) {
			continue;
		}

		arrOptions = ValueGet(tblClass, "options");
		if ( (arrOptions == NULL) || (xrtValueType(arrOptions) != XVALUE_ARRAY) ) {
			continue;
		}

		iCount += (int)ValueCount(arrOptions);
	}

	return iCount;
}



int Option_CountGroups(xvalue* tblConfig)
{
	xvalue* arrClassList = ValueGet(tblConfig, "classList");

	if ( (arrClassList == NULL) || (xrtValueType(arrClassList) != XVALUE_ARRAY) ) {
		return 0;
	}

	return (int)ValueCount(arrClassList);
}



bool Option_IsLockedConfig(xvalue* tblConfig)
{
	if ( (tblConfig == NULL) || (xrtValueType(tblConfig) != XVALUE_OBJECT) ) {
		return false;
	}

	return ValueBool(tblConfig, "locked");
}



// 扫描配置文件的回调函数
int ScanOptionFileProc(const char* sPath, size_t iSize, bool bDir, void* pParam)
{
	(void)iSize;
	(void)pParam;

	if (bDir || !Option_JsonName(sPath)) return false;
	xvalue* tblConfig = JsonParseFile(sPath);
	if ( tblConfig != NULL ) {
		Option_EnsureGlobalSettings(tblConfig);
		str sNamespace = ValueText(tblConfig, "namespace");
		if ( sNamespace != NULL ) {
			xvalue* tblNamespace = ValueGet(G_Option, sNamespace);
			if ( (tblNamespace == NULL) || (xrtValueType(tblNamespace) != XVALUE_OBJECT) ) {
				tblNamespace = Option_CreateSharedTableValue();
				ValueSetOwn(G_Option, sNamespace, tblNamespace);
			}

			xvalue* arrClassList = ValueGet(tblConfig, "classList");
			if ( (arrClassList != NULL) && (xrtValueType(arrClassList) == XVALUE_ARRAY) ) {
				uint32 iClassCount = ValueCount(arrClassList);
				for ( uint32 i = 0; i < iClassCount; i++ ) {
					xvalue* tblClass = xrtValueArrayGet(arrClassList, i);
					if ( (tblClass != NULL) && (xrtValueType(tblClass) == XVALUE_OBJECT) ) {
						xvalue* arrOptions = ValueGet(tblClass, "options");
						if ( (arrOptions != NULL) && (xrtValueType(arrOptions) == XVALUE_ARRAY) ) {
							uint32 iOptCount = ValueCount(arrOptions);
							for ( uint32 j = 0; j < iOptCount; j++ ) {
								xvalue* tblOpt = xrtValueArrayGet(arrOptions, j);
								if ( (tblOpt != NULL) && (xrtValueType(tblOpt) == XVALUE_OBJECT) ) {
									str sName = ValueText(tblOpt, "name");
									xvalue* varValue = ValueGet(tblOpt, "value");
									if ( sName != NULL ) {
										if ( varValue != NULL ) {
											xvalue* varSharedValue = Option_CloneSharedValue(varValue);
											if ( varSharedValue != NULL ) {
												ValueSetOwn(tblNamespace, sName, varSharedValue);
											} else {
												ValueSetText(tblNamespace, sName, "");
											}
										} else {
											ValueSetText(tblNamespace, sName, "");
										}
									}
								}
							}
						}
					}
				}
			}
		}
		xrtValueRelease(tblConfig);
	} else {
		printf("!!! ERROR !!! Option_Init - Failed to parse config file: %s\n", sPath);
	}
	return false;
}



static int Option_CheckNamespaceProc(const char* path, size_t size, bool directory, void* context)
{
	(void)size;
	OptionNamespaceCheckContext* check = context;
	const char* file = directory ? NULL : Option_JsonName(path);
	if (!file || (check->sExcludeFileName && !strcmp(file, check->sExcludeFileName))) return false;
	xvalue* config = JsonParseFile(path);
	const char* ns = config ? ValueText(config, "namespace") : NULL;
	check->bFound = ns && !strcmp(ns, check->sNamespace);
	xrtValueRelease(config);
	return check->bFound;
}

bool Option_HasDuplicateNamespace(str sNamespace, str sExcludeFileName)
{
	OptionNamespaceCheckContext tCtx;

	if ( (sNamespace == NULL) || (sNamespace[0] == '\0') ) {
		return false;
	}

	tCtx.sNamespace = sNamespace;
	tCtx.sExcludeFileName = sExcludeFileName;
	tCtx.bFound = false;
	DirScan(OptionPath, false, Option_CheckNamespaceProc, &tCtx);

	return tCtx.bFound;
}



static int Option_ListFilesProc(const char* path, size_t size, bool directory, void* context)
{
	(void)size;
	const char* file = directory ? NULL : Option_JsonName(path);
	if (!file) return false;
	OptionListContext* list = context;
	xvalue* config = JsonParseFile(path);
	const char* title = config ? ValueText(config, "title") : NULL;
	bool locked = Option_IsLockedConfig(config);
	xvalue* row = ValueObject();
	bool ok = row && ValueSetText(row, "file", file) &&
		ValueSetBool(row, "locked", locked) && ValueSetBool(row, "canDelete", !locked) &&
		ValueSetBool(row, "canEditDefinition", !locked) && ValueSetText(row, "title", title ? title : file) &&
		ValueSetText(row, "namespace", config ? ValueText(config, "namespace") : "") &&
		ValueSetText(row, "desc", config ? ValueText(config, "desc") : "配置文件解析失败") &&
		ValueSetInt(row, "authLevel", config ? ValueInt(config, "authLevel") : 0) &&
		ValueSetInt(row, "groupCount", config ? Option_CountGroups(config) : 0) &&
		ValueSetInt(row, "fieldCount", config ? Option_CountFields(config) : 0);
	xrtValueRelease(config);
	if (ok) ok = ValueArrayOwn(list->arrFiles, row);
	else xrtValueRelease(row);
	if (!ok) {
		xrtValueRelease(list->arrFiles);
		list->arrFiles = NULL;
	}
	return !ok;
}

xvalue* Option_ListFiles()
{
	OptionListContext list = {ValueArray()};
	if (list.arrFiles) DirScan(OptionPath, false, Option_ListFilesProc, &list);
	return list.arrFiles;
}

bool Option_ValidateConfig(str sFileName, xvalue* tblConfig, str* psError)
{
	xvalue* arrClassList;
	xvalue* tblNameMap;
	str sNamespace;

	if ( (tblConfig == NULL) || (xrtValueType(tblConfig) != XVALUE_OBJECT) ) {
		if ( psError ) *psError = xrtStrDup("配置数据格式错误");
		return false;
	}

	sNamespace = ValueText(tblConfig, "namespace");
	if ( (sNamespace == NULL) || (sNamespace[0] == '\0') ) {
		if ( psError ) *psError = xrtStrDup("namespace 不能为空");
		return false;
	}
	if ( Option_HasDuplicateNamespace(sNamespace, sFileName) ) {
		if ( psError ) *psError = xrtStrDup("namespace 已被其他配置文件占用");
		return false;
	}

	arrClassList = ValueGet(tblConfig, "classList");
	if ( (arrClassList == NULL) || (xrtValueType(arrClassList) != XVALUE_ARRAY) ) {
		if ( psError ) *psError = xrtStrDup("classList 必须是数组");
		return false;
	}

	tblNameMap = ValueObject();
	for ( uint32 i = 0; i < ValueCount(arrClassList); i++ ) {
		xvalue* tblClass = xrtValueArrayGet(arrClassList, i);
		xvalue* arrOptions;

		if ( (tblClass == NULL) || (xrtValueType(tblClass) != XVALUE_OBJECT) ) {
			xrtValueRelease(tblNameMap);
			if ( psError ) *psError = xrtFormat("第 %d 个分组格式错误", (int)i + 1);
			return false;
		}

		arrOptions = ValueGet(tblClass, "options");
		if ( (arrOptions == NULL) || (xrtValueType(arrOptions) != XVALUE_ARRAY) ) {
			xrtValueRelease(tblNameMap);
			if ( psError ) *psError = xrtFormat("第 %d 个分组缺少 options 数组", (int)i + 1);
			return false;
		}

		for ( uint32 j = 0; j < ValueCount(arrOptions); j++ ) {
			xvalue* tblOpt = xrtValueArrayGet(arrOptions, j);
			str sName;

			if ( (tblOpt == NULL) || (xrtValueType(tblOpt) != XVALUE_OBJECT) ) {
				xrtValueRelease(tblNameMap);
				if ( psError ) *psError = xrtFormat("第 %d 个分组的第 %d 个字段格式错误", (int)i + 1, (int)j + 1);
				return false;
			}

			sName = ValueText(tblOpt, "name");
			if ( (sName == NULL) || (sName[0] == '\0') ) {
				xrtValueRelease(tblNameMap);
				if ( psError ) *psError = xrtFormat("第 %d 个分组的第 %d 个字段缺少 name", (int)i + 1, (int)j + 1);
				return false;
			}
			if ( ValueBool(tblNameMap, sName) ) {
				xrtValueRelease(tblNameMap);
				if ( psError ) *psError = xrtFormat("字段名重复：%s", sName);
				return false;
			}
			ValueSetBool(tblNameMap, sName, true);
		}
	}
	xrtValueRelease(tblNameMap);

	return true;
}



// 加载指定配置文件，返回完整的配置结构（用于页面渲染）
xvalue* Option_LoadFile(str sFileName)
{
	str sFilePath;
	xvalue* tblConfig;

	if ( !Option_IsValidFileName(sFileName) ) {
		return NULL;
	}

	sFilePath = Option_BuildFilePath(sFileName);
	tblConfig = JsonParseFile(sFilePath);
	xrtFree(sFilePath);
	Option_EnsureGlobalSettings(tblConfig);

	return tblConfig;
}



static bool Option_RebuildCache(str* error)
{
	int previousTimeout = Session_AdminTimeoutSeconds();
	int previousLimit = Global_Int("admin_session_limit");
	xvalue* updated = Option_CreateSharedTableValue();
	if (!updated) {
		if (error) *error = xrtStrDup("配置文件已变更，但重建配置缓存失败");
		return false;
	}
	xrtValueRelease(G_Option);
	G_Option = updated;
	DirScan(OptionPath, false, ScanOptionFileProc, NULL);
	XAdminValuePublishShared(G_Option);
	Option_RefreshAdminEntryConfig();
	if (previousTimeout != Session_AdminTimeoutSeconds()) Session_RefreshAdminTimeout();
	if (previousLimit != Global_Int("admin_session_limit")) Session_RefreshAdminLimit();
	if (Logs_SyncCleanupConfig()) return true;
	if (error) *error = xrtStrDup("配置文件已变更，但日志清理计划任务同步失败，请检查数据库后重新保存");
	return false;
}



/* 接管已读取并校验权限的配置，保存后再重建共享缓存。 */
static bool Option_SaveFile(str file, xvalue* config, xvalue* data, str* error)
{
	str ns = ValueText(config, "namespace");
	bool ok = false;
	if (ns && !strcmp(ns, "global")) {
		for (size_t i = 0; i < GLOBAL_SETTING_COUNT; i++) {
			const GlobalSettingSpec* spec = &G_GlobalSettings[i];
			xvalue* value = ValueGet(data, spec->name);
			if (value && !Global_ValidSetting(spec, value)) {
				if (error) *error = spec->boolean ? xrtFormat("%s 必须为开关值", spec->title) :
					xrtFormat("%s 必须为 %d–%d 的整数", spec->title, spec->minimum, spec->maximum);
				goto done;
			}
		}
		if (!Option_IsAdminEntryPathValid(ValueText(data, "cp_url"))) goto done;
	}
	xvalue* groups = ValueGet(config, "classList");
	if (xrtValueType(groups) == XVALUE_ARRAY) {
		for (size_t i = 0; i < ValueCount(groups); i++) {
			xvalue* fields = ValueGet(xrtValueArrayGet(groups, i), "options");
			if (xrtValueType(fields) != XVALUE_ARRAY) continue;
			for (size_t j = 0; j < ValueCount(fields); j++) {
				xvalue* field = xrtValueArrayGet(fields, j);
				xvalue* value = ValueGet(data, ValueText(field, "name"));
				if (value && !ValueSetRef(field, "value", value)) goto done;
			}
		}
	}
	str path = Option_BuildFilePath(file);
	ok = path && JsonWriteFile(path, config, true);
	xrtFree(path);
done:
	xrtValueRelease(config);
	return ok && Option_RebuildCache(error);
}

static bool Option_CanAccess(xvalue* config, xvalue* session)
{
	int64 required = ValueInt(config, "authLevel");
	int64 level = session && xrtValueType(session) == XVALUE_OBJECT ? ValueInt(session, "authLevel") : 0;
	return required <= 0 || level >= required;
}

typedef enum { OPTION_CREATE, OPTION_EDIT, OPTION_DELETE } OptionAction;

/* 结构操作只读一次旧定义。读失败不代表文件不存在，创建必须确认路径缺失。 */
static char* Option_DefinitionPath(str file, xvalue* session, OptionAction action, str* error)
{
	char* path = Option_BuildFilePath(file);
	xvalue* config = path ? JsonParseFile(path) : NULL;
	const char* reason = NULL;
	if (!config) {
		xfileinfo info;
		bool exists = path && xrtPathStat(path, false, &info);
		bool missing = path && !exists && xrtErrorKind(xrtGetError()) == XERR_NOT_FOUND;
		if (missing && action == OPTION_CREATE) return path;
		if (exists && action == OPTION_CREATE) reason = "配置文件已存在";
		else reason = missing ? "配置文件不存在" : "配置文件不存在或解析失败";
	} else if (!Option_CanAccess(config, session)) reason = "权限不足";
	else if (action == OPTION_CREATE) reason = "配置文件已存在";
	else if (Option_IsLockedConfig(config)) reason = action == OPTION_DELETE ?
		"该配置文件已锁定，不允许删除" : "该配置文件已锁定，不允许修改结构";
	xrtValueRelease(config);
	if (!reason) return path;
	if (error) *error = xrtStrDup(reason);
	xrtFree(path);
	return NULL;
}

/* 与正常保存相同的默认文件权限及刷盘顺序，但发布时不得替换并发创建的文件。 */
static bool Option_CreateDefinition(const char* path, xvalue* config)
{
	uint64 id;
	if (!xrtSecureRandom(&id, sizeof(id))) return false;
	size_t size = 0;
	char* text = xrtJsonStringify(config, true, &size);
	char* temp = text ? xrtFormat("%s/.option-%016llx.tmp", OptionPath, (unsigned long long)id) : NULL;
	xfileoptions options;
	xrtFileOptionsInit(&options);
	options.Flags = XFILE_WRITE | XFILE_CREATE | XFILE_EXCLUSIVE;
	xfile out = temp ? xrtFileOpen(temp, &options) : NULL;
	bool ok = out && xrtWriteFull(out, text, size, NULL) && xrtFlush(out);
	if (out) {
		ok = xrtClose(out) && ok && xrtPathRename(temp, path, false);
		if (!ok && !xrtFileDelete(temp)) printf("[option] cannot remove %s\n", temp);
	}
	xrtFree(temp);
	xrtFree(text);
	return ok;
}

static bool Option_SaveDefinition(str file, xvalue* config, bool create, xvalue* session, str* error)
{
	char* path = Option_DefinitionPath(file, session, create ? OPTION_CREATE : OPTION_EDIT, error);
	if (!path) return false;
	bool ok = Option_ValidateConfig(file, config, error);
	if (ok) {
		ok = create ? Option_CreateDefinition(path, config) : JsonWriteFile(path, config, true);
		if (!ok && error) *error = xrtStrDup("写入配置文件失败");
	}
	xrtFree(path);
	return ok && Option_RebuildCache(error);
}

static int Option_MenuLinked(const char* href)
{
	sqlite3_stmt* stmt = NULL;
	int rc = SQLITE_ERROR;
	if (href && sqlite3_prepare_v2(G_DB, "SELECT 1 FROM menu WHERE href=? AND " MENU_OPTION_LINKS " LIMIT 1", -1, &stmt, NULL) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 1, href, -1, SQLITE_STATIC) == SQLITE_OK) rc = sqlite3_step(stmt);
	sqlite3_finalize(stmt);
	return rc == SQLITE_ROW ? 1 : rc == SQLITE_DONE ? 0 : -1;
}

static bool Option_DeleteFile(str sFileName, xvalue* session, str* psError)
{
	char* path = Option_DefinitionPath(sFileName, session, OPTION_DELETE, psError);
	if (!path) return false;

	/* 按链接一次清理全部挂载。提交前只改名，数据库忙或拒写时保留原文件。 */
	char* href = Option_BuildViewHref(sFileName);
	char* staged = xrtFormat("%s.deleting", path);
	bool ok = false;
	if (href && staged && DB_BeginWrite()) {
		sqlite3_stmt* stmt = NULL;
		bool unlinked = sqlite3_prepare_v2(G_DB, "UPDATE menu SET isDelete=1,updateTime=? WHERE href=? AND " MENU_OPTION_LINKS,
			-1, &stmt, NULL) == SQLITE_OK && sqlite3_bind_int64(stmt, 1, XAdmin_UnixNowUs()) == SQLITE_OK &&
			sqlite3_bind_text(stmt, 2, href, -1, SQLITE_STATIC) == SQLITE_OK && DB_Write(stmt, false);
		sqlite3_finalize(stmt);
		bool moved = unlinked && Option_MenuLinked(href) == 0 && xrtPathRename(path, staged, false);
		ok = DB_EndWrite(moved);
		if (ok) {
			ok = xrtFileDelete(staged);
			if (!Option_RebuildCache(ok ? psError : NULL)) ok = false;
		} else if (moved && !xrtPathRename(staged, path, false)) {
			printf("[option] cannot restore %s\n", staged);
		}
	}
	xrtFree(staged);
	xrtFree(path);
	xrtFree(href);
	if (!ok && psError && !*psError) *psError = xrtStrDup("删除配置文件或关联菜单失败");
	return ok;
}

// 卸载配置模块
void Option_Unit()
{
	printf("        Option_Unit \n");

	if ( G_Option != NULL ) {
		xrtValueRelease(G_Option);
		G_Option = NULL;
	}
	if ( G_AdminEntryPath != NULL ) {
		xrtFree(G_AdminEntryPath);
		G_AdminEntryPath = NULL;
	}
	G_AdminEntryEnabled = false;
}
