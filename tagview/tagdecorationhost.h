#ifndef TAGDECORATIONHOST_H
#define TAGDECORATIONHOST_H

/**
 * @file tagdecorationhost.h
 * @brief Decoration for hosts that have no editors (dataset manager / gi).
 *
 * tqe's tag decorations are produced by `DecorationControl`, an EditorControl
 * that runs during `TagEditorHost::readAll()`. A view without an editor host
 * used to call `TagMarkRegistry` itself, which meant the shared view still
 * carried the decoration feature. It no longer does: a program that wants the
 * marks installs this host instead.
 */

#include "tagviewcontracts.h"

class TagDecorationHost : public TagEditorHost
{
public:
    /// Applies the registry's colour/icon rules to every tag of `list`.
    void readAll(teTagList* list) override;
    void clearAll() override {}
};

#endif // TAGDECORATIONHOST_H
