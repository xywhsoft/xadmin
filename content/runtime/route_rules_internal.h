#ifndef XADMIN_CONTENT_ROUTE_RULES_INTERNAL_H
#define XADMIN_CONTENT_ROUTE_RULES_INTERNAL_H

#include "route_rules.h"

const ContentRouteRuleProvider* RouteRules_Provider(const char* type);
char* RouteRules_DefaultPattern(const ContentRouteRuleProvider* provider);
const char* RouteRules_ValidatePattern(const char* type, const char* pattern);
int RouteRules_ActiveCount(void);
bool RouteRules_AdminStart(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void RouteRules_AdminStop(void);

#endif
