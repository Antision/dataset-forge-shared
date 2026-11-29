#ifndef SCROLLBARSTYLE_H
#define SCROLLBARSTYLE_H

/**
 * @file scrollbarstyle.h
 * @brief The one scrollbar sheet: tqe's TagListView and the shared dataset
 *        windows use exactly the same pixels.
 *
 * The rules used to live in tqe's `res/style/scrollbar.qss`. The dataset manager
 * lives in common and cannot read that resource, and gi does not ship the
 * chevron icons at all. The sheet (and its four SVG arrows) therefore live here,
 * under `:/common/`, and `teStyle::scrollbar()` simply returns this string.
 *
 * Do not add a second scrollbar design for the dataset windows: the user asked
 * for the TagListView one, not "something dark".
 */

#include <QString>

namespace commonui {

const QString& scrollbarSheet();

} // namespace commonui

#endif // SCROLLBARSTYLE_H
