#ifndef XADMIN_CONTENT_STATIC_PATHS_H
#define XADMIN_CONTENT_STATIC_PATHS_H

#include "content_pack.h"

/* Legacy URLs and paths are normalized to the relative path under the
 * plugin's static namespace. The caller supplies that namespace including
 * its final slash. The returned string belongs to the caller. */
char* Static_NormalizePath(const char* path, const char* urlPrefix);
bool Static_IsRelativePath(const char* path);
bool Static_IsHtmlPath(const char* relative);
char* Static_OutputPath(const char* explicitPath, const char* pattern, const char* outputDir,
	const char* urlPrefix, int64 id, const xvalue* publicItem);
const char* Static_PathWarning(const char* pattern);
char* Static_TemplatePath(const char* name);

#endif
