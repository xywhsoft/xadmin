#ifndef XADMIN_STATIC_COMPAT_H
#define XADMIN_STATIC_COMPAT_H

#include "xs_plugin.h"

bool StaticCompat_Start(XAdminPluginHandle handle, const char* database, const char* dataPath,
	const char* urlPrefix, int publishStatus);
void StaticCompat_Stop(void);
bool StaticCompat_CanPreview(int64 target);

#endif
