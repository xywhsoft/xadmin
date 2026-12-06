#ifndef XADMIN_CONTENT_TIME_H
#define XADMIN_CONTENT_TIME_H

#include <sqlite3.h>
#include "time.h"

static inline bool XAdmin_BackfillContentPublishTimes(sqlite3* db, int publishStatus)
{
	sqlite3_stmt* stmt = NULL;
	bool ok = sqlite3_prepare_v2(db, "UPDATE content_item SET publish_time=create_time "
		"WHERE publish_time=0 AND create_time>0 AND is_draft=0 AND status>=?", -1, &stmt, NULL) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 1, publishStatus) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_DONE;
	sqlite3_finalize(stmt);
	return ok;
}

/* IDs 1 and 2 were the Unix-microsecond repair and publication backfill. */
static inline bool XAdmin_ContentUsesXrtTime(sqlite3* db, bool* converted)
{
	*converted = false;
	sqlite3_stmt* stmt = NULL;
	int rc = sqlite3_prepare_v2(db, "SELECT 1 FROM sqlite_schema WHERE type='table' AND name='content_time_migration'",
		-1, &stmt, NULL);
	if (rc == SQLITE_OK) rc = sqlite3_step(stmt);
	sqlite3_finalize(stmt);
	if (rc != SQLITE_ROW) return rc == SQLITE_DONE;
	stmt = NULL;
	rc = sqlite3_prepare_v2(db, "SELECT 1 FROM content_time_migration WHERE id=3", -1, &stmt, NULL);
	if (rc == SQLITE_OK) rc = sqlite3_step(stmt);
	sqlite3_finalize(stmt);
	*converted = rc == SQLITE_ROW;
	return *converted || rc == SQLITE_DONE;
}

/* Previously approved source can still compile before its replacement is
 * activated. It must only start against a DB with its original time format. */
static inline bool XAdmin_MigrateContentTimes(sqlite3* db)
{
	bool converted;
	return XAdmin_ContentUsesXrtTime(db, &converted) && !converted;
}

#define XADMIN_V1_EPOCH_SECONDS INT64_C(62167219200)
#define XADMIN_MAX_UNIX_MS INT64_C(253402300799999) /* 9999-12-31T23:59:59.999Z */

static inline void XAdmin_ConvertV1ContentTime(sqlite3_context* context, int count, sqlite3_value** values)
{
	(void)count;
	int64 localSeconds = sqlite3_value_int64(values[0]) - XADMIN_V1_EPOCH_SECONDS;
	xtime serial, utc;
	xdatetime wall;
	if (xrtTimeFromUnixMs(localSeconds * 1000, &serial) && xrtTimeSplit(serial, &wall) &&
		xrtTimeFromLocal(&wall, XTIME_FOLD_EARLIER, &utc))
		sqlite3_result_int64(context, utc);
	else
		sqlite3_result_error(context, "cannot convert v1 content time in the local time zone", -1);
}

/* Content dates were assigned at write time. Modern legacy values therefore
 * occupy distinct ranges for Unix microseconds and v1 local calendar seconds. */
static inline bool XAdmin_MigrateContentTimesToXrt(sqlite3* db)
{
	if (sqlite3_get_autocommit(db)) return false;
	if (sqlite3_exec(db, "CREATE TABLE IF NOT EXISTS content_time_migration(id INTEGER PRIMARY KEY);"
		"INSERT OR IGNORE INTO content_time_migration VALUES(3)", NULL, NULL, NULL) != SQLITE_OK) return false;
	if (!sqlite3_changes(db)) return true;
	if (sqlite3_create_function_v2(db, "xadmin_v1_content_time", 1, SQLITE_UTF8 | SQLITE_DIRECTONLY,
		NULL, XAdmin_ConvertV1ContentTime, NULL, NULL, NULL) != SQLITE_OK) return false;
#define CONTENT_V1_TIME(field) #field " BETWEEN ?3 AND ?4"
#define CONTENT_LEGACY_TIME(field) "(" #field " > ?2 OR " CONTENT_V1_TIME(field) ")"
#define CONTENT_CONVERT_TIME(field) #field "=CASE WHEN " #field " > ?2 THEN " #field "/1000+?1" \
	" WHEN " CONTENT_V1_TIME(field) " THEN xadmin_v1_content_time(" #field ") ELSE " #field " END"
#define CONTENT_MIGRATE_SET "UPDATE content_item SET " CONTENT_CONVERT_TIME(create_time) "," \
	CONTENT_CONVERT_TIME(update_time) "," CONTENT_CONVERT_TIME(delete_time)
#define CONTENT_MIGRATE_WHERE " WHERE " CONTENT_LEGACY_TIME(create_time) " OR " \
	CONTENT_LEGACY_TIME(update_time) " OR " CONTENT_LEGACY_TIME(delete_time)
	bool hasPublishTime = sqlite3_table_column_metadata(db, NULL, "content_item", "publish_time",
		NULL, NULL, NULL, NULL, NULL) == SQLITE_OK;
	const char* sql = hasPublishTime ?
		CONTENT_MIGRATE_SET "," CONTENT_CONVERT_TIME(publish_time) CONTENT_MIGRATE_WHERE " OR " CONTENT_LEGACY_TIME(publish_time) :
		CONTENT_MIGRATE_SET CONTENT_MIGRATE_WHERE;
#undef CONTENT_MIGRATE_WHERE
#undef CONTENT_MIGRATE_SET
#undef CONTENT_CONVERT_TIME
#undef CONTENT_LEGACY_TIME
#undef CONTENT_V1_TIME
	sqlite3_stmt* stmt = NULL;
	bool ok = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 1, XRT_TIME_UNIX_EPOCH) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 2, XRT_TIME_UNIX_EPOCH + XADMIN_MAX_UNIX_MS) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 3, XADMIN_V1_EPOCH_SECONDS) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 4, XADMIN_V1_EPOCH_SECONDS + XADMIN_MAX_UNIX_MS / 1000) == SQLITE_OK &&
		sqlite3_step(stmt) == SQLITE_DONE;
	sqlite3_finalize(stmt);
	sqlite3_create_function_v2(db, "xadmin_v1_content_time", 1, SQLITE_UTF8, NULL, NULL, NULL, NULL, NULL);
	return ok;
}

#endif
