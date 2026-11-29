#include "tagdecorationhost.h"

#include "tag.h"
#include "tagmarks.h"

void TagDecorationHost::readAll(teTagList* list)
{
    if (!list)
        return;
    for (const std::shared_ptr<teTag>& tag : list->getTags()) {
        tag->decoration = TagMarkRegistry::instance().decorate(*tag);
        tag->decorationSet = !tag->decoration.isEmpty();
    }
}
