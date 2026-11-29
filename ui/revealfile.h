#ifndef REVEALFILE_H
#define REVEALFILE_H

/**
 * @file revealfile.h
 * @brief "Show this in Explorer", done through the shell - not a command line.
 *
 * `explorer.exe /select,<path>` is not reliable: Explorer parses the argument
 * itself, and ordinary paths (a plain `M:\test_trainset\a`, no space, no CJK)
 * already come back with "Windows cannot find ...". The shell API takes an
 * ITEMIDLIST instead, so the name never goes through a command line.
 *
 * Every program in this repo uses this one function for "locate in Explorer".
 * gi's `utils::revealFileInExplorer` is the original of this implementation.
 */

#include <QString>

namespace commonui {

/**
 * @brief Opens Explorer with `path` selected.
 *
 * A folder is selected inside its parent, a file inside its folder. When the
 * item is gone (or the shell refuses) the containing folder is opened; when
 * even that is gone nothing happens.
 */
void revealInExplorer(const QString& path);

} // namespace commonui

#endif // REVEALFILE_H
