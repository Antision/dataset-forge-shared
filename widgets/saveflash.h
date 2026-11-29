#ifndef SAVEFLASH_H
#define SAVEFLASH_H

/**
 * @file saveflash.h
 * @brief "Saved" feedback as a border flash on a host-chosen widget (DS-12).
 *
 * The tag view deliberately knows nothing about saving, so the host decides
 * what flashes (tqe flashes the picture list; the dataset viewer flashes its tag
 * panel). The widget opts in with a qss rule for `[saving="true"]`.
 */

class QWidget;

namespace widgets {

/// Sets `saving=true`, repolishes, and resets it after `durationMs`.
void flashSaved(QWidget* target, int durationMs = 120);

} // namespace widgets

#endif // SAVEFLASH_H
