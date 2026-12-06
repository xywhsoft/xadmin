#ifndef XADMIN_CONTENT_SCHEDULE_TIME_H
#define XADMIN_CONTENT_SCHEDULE_TIME_H

#include "content_time.h"

/* Unlike content_item's audit columns, schedule values can come from model
 * fields or imports with no per-value format marker. Never infer a conversion
 * from magnitude. Workflow accepts only post-epoch Gregorian UTC milliseconds;
 * legacy local seconds, ambiguous dates and malformed values require a review
 * and an explicit reschedule in the current format. */
#define XADMIN_SCHEDULE_TIME_MIN (XRT_TIME_UNIX_EPOCH + 1)
#define XADMIN_SCHEDULE_TIME_MAX (XRT_TIME_UNIX_EPOCH + XADMIN_MAX_UNIX_MS)

static inline bool XAdmin_IsContentScheduleTime(int64 value)
{
	return value >= XADMIN_SCHEDULE_TIME_MIN && value <= XADMIN_SCHEDULE_TIME_MAX;
}

#endif
