#include "topic.h"

extern const char NativeTopicWorkbench[];

#define TAX_FUNCTION(name) Topic_##name
#define TAX_KIND "topic"
#define TAX_TABLE "topic"
#define TAX_RELATION "topic_content"
#define TAX_NAME "title"
#define TAX_DESCRIPTION "summary"
#define TAX_FOREIGN "topic_id"
#define TAX_FOREIGN_JSON "topicId"
#define TAX_FOREIGN_NAME "topicTitle"
#define TAX_IDS_JSON "topicIds"
#define TAX_TOP_JSON "topTopicStats"
#define TAX_OPTION_KEY "topicOptions"
#define TAX_COVER_SELECT "cover"
#define TAX_COVER_COLUMN ",cover"
#define TAX_COVER_BIND ",?4"
#define TAX_COVER_UPDATE ",cover=?4"
#define TAX_PUBLIC_ORDER " ORDER BY rel.sort,content_item.update_time DESC,content_item.id DESC"
#define TAX_ADMIN_LINK_ORDER " ORDER BY r.sort,r.id"
#define TAX_IS_TOPIC 1
#define TAX_TITLE "专题管理"
#define TAX_MENU_SORT 300
#define TAX_PAGE NativeTopicWorkbench
#include "taxonomy.h"
