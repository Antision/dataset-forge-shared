#ifndef DATASETSTYLE_H
#define DATASETSTYLE_H

/**
 * @file datasetstyle.h
 * @brief The dark sheet used by the shared dataset windows.
 *
 * The shared module cannot use either program's qss resources (tqe's `res/style`
 * and gi's sheets are private), so it carries one small sheet of its own. The
 * colours match the rest of the suite: #161616 body, #e8e8e8 text, #6045d6
 * accent, #00d96d for "saved".
 */

#include "menustyle.h"
#include "scrollbarstyle.h"

#include <QString>

namespace datasetkit {

inline QString uiStyleSheet()
{
    return commonui::scrollbarSheet() + commonui::menuSheet() + QStringLiteral(
        "QWidget{color:#e8e8e8;font-size:12px;}"
        "QWidget#datasetBody{background:#161616;}"
        "QLineEdit,QComboBox,QSpinBox{background:#232323;border:1px solid #3a3a3a;"
        "border-radius:3px;padding:3px 6px;color:#e8e8e8;selection-background-color:#2f7a4d;}"
        "QLineEdit:focus,QComboBox:focus{border-color:#6045d6;}"
        "QLineEdit#datasetError{color:#ff5d5d;border:none;background:transparent;padding:0;}"
        "QComboBox QAbstractItemView{background:#232323;color:#e8e8e8;"
        "selection-background-color:#1c5c37;border:1px solid #3a3a3a;}"
        "QPushButton{background:#2d2050;border:1px solid #6045d6;color:white;"
        "border-radius:3px;padding:4px 12px;}"
        "QPushButton:hover{background:#3d2b70;}"
        "QPushButton:disabled{color:#777777;border-color:#444444;background:#222222;}"
        "QPushButton#datasetFlatButton{background:#232323;border-color:#3a3a3a;}"
        "QPushButton#datasetFlatButton:hover{background:#2d2d2d;}"
        "QToolButton#datasetRowRemove{color:#c9c9c9;background:transparent;"
        "border:none;font-size:16px;}"
        "QToolButton#datasetRowRemove:hover{color:#ff5d5d;background:#3a2020;"
        "border-radius:3px;}"
        "QListView{background:#1b1b1b;border:1px solid #333333;color:#e8e8e8;}"
        "QTreeView,QTableView{background:#1b1b1b;border:1px solid #333333;"
        "color:#e8e8e8;alternate-background-color:#1f1f1f;"
        "gridline-color:#333333;selection-background-color:#1c5c37;}"
        "QTableView::item:selected,QTreeView::item:selected{background:#1c5c37;}"
        "QTableCornerButton::section{background:#232323;border:none;}"
        "QTreeView::item:selected,QListView::item:selected{background:#1c5c37;}"
        "QHeaderView::section{background:#232323;color:#c8c8c8;border:none;"
        "border-right:1px solid #333333;padding:3px;}"
        "QSlider::groove:horizontal{height:4px;background:#333333;border-radius:2px;}"
        "QSlider::sub-page:horizontal{background:#6045d6;border-radius:2px;}"
        "QSlider::handle:horizontal{width:12px;margin:-5px 0;border-radius:6px;"
        "background:#a58bff;}"
        "QCheckBox{color:#e8e8e8;}"
        "QCheckBox::indicator{width:14px;height:14px;border:1px solid #6045d6;"
        "border-radius:2px;background:#232323;}"
        // Checked = green + a real check mark; a filled purple square with no
        // glyph read as "a colour swatch", not as a tick.
        "QCheckBox::indicator:checked{background:#1d5c36;border-color:#00d96d;"
        "image:url(:/common/check-white.svg);}"
        "QCheckBox::indicator:hover{border-color:#8ce5d5;}"
        "QToolButton#datasetIconButton{background:#232323;border:1px solid #3a3a3a;"
        "border-radius:3px;padding:4px;}"
        "QToolButton#datasetIconButton:hover{background:#2d2d2d;border-color:#6045d6;}"
        "QToolButton#datasetIconButton:disabled{background:#1c1c1c;border-color:#2c2c2c;}"
        // The browse-mode toggle: purple when off, green when on.
        "QToolButton#datasetToggleButton{background:#2d2050;border:1px solid #6045d6;"
        "border-radius:3px;padding:4px;}"
        "QToolButton#datasetToggleButton:hover{background:#3d2b70;}"
        "QToolButton#datasetToggleButton:checked{background:#1d5c36;border-color:#00d96d;}"
        "QLabel#datasetStatus{color:#9a9a9a;}"
        "QLabel#datasetHint{color:#777777;}"
        "QToolTip{background:#232323;color:#e8e8e8;border:1px solid #6045d6;}");
}

} // namespace datasetkit

#endif // DATASETSTYLE_H
