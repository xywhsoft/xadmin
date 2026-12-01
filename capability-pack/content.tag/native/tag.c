#include "tag.h"

extern const char NativeTagWorkbench[];

#define TAX_FUNCTION(name) Tag_##name
#define TAX_KIND "tag"
#define TAX_TABLE "tag"
#define TAX_RELATION "content_tag"
#define TAX_NAME "name"
#define TAX_DESCRIPTION "description"
#define TAX_FOREIGN "tag_id"
#define TAX_FOREIGN_JSON "tagId"
#define TAX_FOREIGN_NAME "tagName"
#define TAX_IDS_JSON "tagIds"
#define TAX_TOP_JSON "topTagStats"
#define TAX_OPTION_KEY "tagOptions"
#define TAX_COVER_SELECT "''"
#define TAX_COVER_COLUMN ""
#define TAX_COVER_BIND ""
#define TAX_COVER_UPDATE ""
#define TAX_PUBLIC_ORDER " ORDER BY content_item.update_time DESC,content_item.id DESC"
#define TAX_ADMIN_LINK_ORDER " ORDER BY r.create_time DESC,r.id DESC"
#define TAX_IS_TOPIC 0
#define TAX_TITLE "标签管理"
#define TAX_MENU_SORT 200
#define TAX_PAGE NativeTagWorkbench
#include "taxonomy.h"
