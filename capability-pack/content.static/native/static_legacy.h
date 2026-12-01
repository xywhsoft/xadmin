#ifndef XADMIN_CONTENT_STATIC_LEGACY_H
#define XADMIN_CONTENT_STATIC_LEGACY_H

#include "static_artifact.h"

bool StaticLegacy_Start(sqlite3* db, XAdminPluginHandle handle, const char* prefix);
void StaticLegacy_Stop(void);
void StaticLegacy_Retire(void);

#endif
