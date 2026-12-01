#ifndef XADMIN_CONTENT_STATIC_RENDER_H
#define XADMIN_CONTENT_STATIC_RENDER_H

#include "content_pack.h"

typedef struct StaticRenderer {
	char* templatePath;
	xtemplate* defaultPage;
	xvalue* fields;
	xvalue* groups;
	const char* summaryField;
	const char* bodyField;
} StaticRenderer;

bool StaticRenderer_Start(StaticRenderer* renderer, XAdminPluginHandle handle);
void StaticRenderer_Stop(StaticRenderer* renderer);
bool StaticRenderer_Render(const StaticRenderer* renderer, const char* templateName,
	const xvalue* publicItem, xstrbuf* html);

extern const char StaticDefaultPage[];
bool StaticMarkup_Configure(StaticRenderer* renderer);
xtemplate* StaticMarkup_Compile(const StaticRenderer* renderer, xstrview source);

#endif
