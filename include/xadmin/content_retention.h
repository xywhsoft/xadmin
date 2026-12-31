#ifndef XADMIN_CONTENT_RETENTION_H
#define XADMIN_CONTENT_RETENTION_H

#include "plugin_support.h"

typedef struct {
	int64 days, before, limit;
} XAdminLogCleanup;

/* Only missing fields and explicit zero select defaults. Never shorten a
 * requested retention period by narrowing the number of days or overflowing. */
static bool XAdmin_ReadLogCleanup(const xvalue* body, int64 defaultDays, int64 maxRows, XAdminLogCleanup* out)
{
	int64 now = xrtNow();
	*out = (XAdminLogCleanup){0};
	if (!body || xrtValueType(body) != XVALUE_OBJECT || now <= 0 ||
		(ValueHas(body, "keepDays") && !XP_Int(body, "keepDays", 0, (now - 1) / XRT_TIME_DAY, &out->days)) ||
		(ValueHas(body, "beforeTime") && !XP_Int(body, "beforeTime", 0, now - 1, &out->before)) ||
		(ValueHas(body, "limit") && !XP_Int(body, "limit", 0, INT64_MAX, &out->limit))) return false;
	if (!out->limit || out->limit > maxRows) out->limit = maxRows;
	if (!out->before) {
		if (!out->days) out->days = defaultDays;
		if (out->days <= 0 || out->days > (now - 1) / XRT_TIME_DAY) return false;
		out->before = now - out->days * XRT_TIME_DAY;
	}
	return true;
}

#endif
