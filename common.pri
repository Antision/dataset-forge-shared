# dataset_forge Entry to the qmake public code base.
#
# Usage (add one line to .pro in both projects):
#     include($$PWD/common/common.pri)
#
# NOTE: common is git submodule. If there is no common.pri after clone, qmake will report
# "Cannot find file", execute first:
#     git submodule update --init --recursive

# Each module has a subdirectory, the header file is in INCLUDEPATH, and the project side still writes
#   #include "qflowlayout.h"
# In this way, when migrating from "bring your own copy in the project" to a shared library, the include of the source file does not need to be changed.

# --- log: program log (teLog / telog) ---
# It turned out to be a facility in func.h of tqe; after the tag layer was moved into common, both sides must be used and formed into separate modules.
# Just forward to qDebug + target on a GUI thread, not relying on controls.
INCLUDEPATH += $$PWD/log
SOURCES     += $$PWD/log/log.cpp
HEADERS     += $$PWD/log/log.h

# --- ui: program-level appearance (font/floating prompt/line icon) ---
# appFontFamily() It turns out that two programs are written separately; the shared resource prefixes are different, so try them both in the function.
# The "copied successfully" floating label of animations:createFloatingLabel() was originally in the root directory of gi.
# After the deduplication window was moved into common, it followed it (can be used on both sides).
# Runtime shading rendering of svgicon.h:Lucide lines SVG, requires QtSvg module - here
# Open it in a unified way, and the two consumers (tqe / gi) do not need to add it to .pro separately.
INCLUDEPATH += $$PWD/ui
SOURCES     += $$PWD/ui/fonts.cpp \
               $$PWD/ui/animations.cpp \
               $$PWD/ui/scrollbarstyle.cpp \
               $$PWD/ui/revealfile.cpp
HEADERS     += $$PWD/ui/fonts.h \
               $$PWD/ui/animations.h \
               $$PWD/ui/autopastelineedit.h \
               $$PWD/ui/nowheelcombobox.h \
               $$PWD/ui/scrollbarstyle.h \
               $$PWD/ui/menustyle.h \
               $$PWD/ui/revealfile.h \
               $$PWD/ui/svgicon.h
RESOURCES   += $$PWD/ui/commonui.qrc
QT          += svg

# --- task: Waitable/nameable background task ---
# The thread pool is owned here (no longer defined by each program main.cpp), and completion search and thumbnail decoding are shared;
# When exiting, you can report/wait for tasks that have not yet been returned by name. BS_thread_pool is a third-party single header file.
INCLUDEPATH += $$PWD/task
SOURCES     += $$PWD/task/task_runner.cpp
HEADERS     += $$PWD/task/task_runner.h \
               $$PWD/task/BS_thread_pool.hpp

# --- teobject: can copy the handwritten signal/slot of the data object ---
# teTag / teWord These data objects will be copied, and hundreds of them will be created each time the graph is cut. It cannot be QObject.
# So they use this set of lightweight connections. The name is reserved for the te prefix: it is the tag layer's own vocabulary (see TASKS §17).
INCLUDEPATH += $$PWD/teobject
SOURCES     += $$PWD/teobject/teobject.cpp
HEADERS     += $$PWD/teobject/teobject.h

# --- tagview:tag data layer ---
# teWord / teTag / teTagList / snapshot / undo / text segmentation. There is not a single line of control code,
# Common to both programs; per-tag controls remain in tqe's tetag.h.
INCLUDEPATH += $$PWD/tagview
SOURCES     += $$PWD/tagview/tag.cpp \
               $$PWD/tagview/tagviewcontracts.cpp \
               $$PWD/tagview/suggestionedit.cpp \
               $$PWD/tagview/taglistmodel.cpp \
               $$PWD/tagview/tagmarks.cpp \
               $$PWD/tagview/tagdecorationhost.cpp \
               $$PWD/tagview/taglistview.cpp
HEADERS     += $$PWD/tagview/tag.h \
               $$PWD/tagview/tagviewcontracts.h \
               $$PWD/tagview/suggestionedit.h \
               $$PWD/tagview/taglistmodel.h \
               $$PWD/tagview/tagmarks.h \
               $$PWD/tagview/tagdecorationhost.h \
               $$PWD/tagview/tagvisual.h \
               $$PWD/tagview/taglistview.h \
               $$PWD/tagview/type_search.h

# --- imageview: picture viewing window (wheel zoom/drag/click to switch) ---
# teimagewidget.* from tqe; the window appearance is set by the host itself (teImageWidget thin shell for tqe).
INCLUDEPATH += $$PWD/imageview
SOURCES     += $$PWD/imageview/imageview.cpp
HEADERS     += $$PWD/imageview/imageview.h

# --- qflowlayout: flow layout + drag and drop rearrangement ---
# From Qt official Flow Layout example, expanded moveItem/indexAt/insertIndexAt
# with QFlowLayoutReorderer. The file header retains the BSD-3-Clause license statement for Qt.
INCLUDEPATH += $$PWD/qflowlayout
SOURCES     += $$PWD/qflowlayout/qflowlayout.cpp
HEADERS     += $$PWD/qflowlayout/qflowlayout.h

# --- audio: program-level prompt tone + master volume ---
# If you need a Qt: consumer that can make a sound, it must be in .pro `QT += multimedia`, otherwise here
# The QMediaPlayer link is not available (when Qt6Multimedia.dll is missing, the runtime returns beep).
# The sound effect materials are compiled into qrc, and there is no need to copy files to the exe directory during build.
INCLUDEPATH += $$PWD/audio
SOURCES     += $$PWD/audio/audio.cpp
HEADERS     += $$PWD/audio/audio.h
RESOURCES   += $$PWD/audio/sounds.qrc

# --- logwidget: graded log window (with color/prompt sound/automatic wake-up) ---
# Depends on audio. Requires FORMS:uic and will generate ui_logwidget.h,
# From logwidget.cpp in SOURCES directly to include.
INCLUDEPATH += $$PWD/logwidget
SOURCES     += $$PWD/logwidget/logwidget.cpp
HEADERS     += $$PWD/logwidget/logwidget.h
FORMS       += $$PWD/logwidget/logwidget.ui

# --- litewidget: borderless window base ---
# litewidget The simplest square corner window (menu/floating window)
# litewidget2 Rounded window with raised bar in the upper right corner, self-drawn outline + self-management maximization (elastic layer/rendering window)
# litewindow Ordinary window: full width title bar + three standard buttons (large picture/filter/log)
# geometry is a pure function, does not rely on controls, and can be directly asserted in regression engineering
# windowglyphbutton Line drawing window button (close/maximize/restore/minimize)
INCLUDEPATH += $$PWD/litewidget
SOURCES     += $$PWD/litewidget/litewidget.cpp \
               $$PWD/litewidget/litewindow.cpp \
               $$PWD/litewidget/litewidget2.cpp \
               $$PWD/litewidget/litewidget2geometry.cpp \
               $$PWD/litewidget/windowsnap.cpp \
               $$PWD/litewidget/windowglyphbutton.cpp
HEADERS     += $$PWD/litewidget/litewidget.h \
               $$PWD/litewidget/litewindow.h \
               $$PWD/litewidget/litewidget2.h \
               $$PWD/litewidget/litewidget2geometry.h \
               $$PWD/litewidget/windowsnap.h \
               $$PWD/litewidget/windowglyphbutton.h

# LiteWidget2 Use Get/SetWindowLongPtr + SetWindowPos to remove the non-client area and open the native
# Edge scaling (user32). Put it here instead of letting each consumer add it by himself: without it gi will be in the link
# Three phases are reported: LNK2019 (SetWindowPos / GetWindowLongPtrW / SetWindowLongPtrW).
win32: LIBS += -luser32

# --- widgets: host-side gadget (save flashing border) ---
INCLUDEPATH += $$PWD/widgets
SOURCES     += $$PWD/widgets/saveflash.cpp
HEADERS     += $$PWD/widgets/saveflash.h

# --- datasetkit: training set file management (scan/physical examination/rename/move/recycle bin + directory browser) ---
# Shared by two programs: dataset manage window and tqe's picture list right-click to access it.
# Does not depend on OpenCV; go to IFileOperation in the recycle bin (ole32/shell32 is in .pri of the module).
include($$PWD/datasetkit/datasetkit.pri)

# --- imageio: HEIC/HEIF decoding via libheif + Qt image plugin ---
# Consumers set HEIF_ROOT in their .pro; the static plugin is imported in main.cpp.
include($$PWD/imageio/imageio.pri)
