# dataset_forge public code library - image deduplication module (MERGE-01)
#
# The module is completely moved from deduplicate_window/ of gallery_info. Usage:
#
#     DEDUP_OPENCV_ROOT = F:/libs/opencv
#     DEDUP_JPEG_ROOT   = F:/libs/libjpeg-turbo64
#     include($$PWD/common/dedup/dedup.pri)
#
# The two root paths must be provided by the consumer: they are absolute paths on the build machine and are not written into common
# (This repository is public). The modules only require OpenCV and libjpeg-turbo - mentioned in the plan
# ffmpeg is not used in this module. Video decoding belongs to preview_window of gi.
#
# The header file is directly include according to the file name ($$PWD is added to INCLUDEPATH), and the class name remains the same:
# Migration does not change the class name (MERGE-01).

isEmpty(DEDUP_OPENCV_ROOT): error("dedup.pri: set DEDUP_OPENCV_ROOT before including this file")
isEmpty(DEDUP_JPEG_ROOT):   error("dedup.pri: set DEDUP_JPEG_ROOT before including this file")

QT += concurrent

INCLUDEPATH += $$PWD
INCLUDEPATH += $$DEDUP_OPENCV_ROOT/build/include
INCLUDEPATH += $$DEDUP_JPEG_ROOT/include

CONFIG(debug, debug|release) {
    LIBS += -L$$DEDUP_OPENCV_ROOT/build/x64/vc16/lib -lopencv_world4120d
} else {
    LIBS += -L$$DEDUP_OPENCV_ROOT/build/x64/vc16/lib -lopencv_world4120
}
LIBS += -L$$DEDUP_JPEG_ROOT/lib -ljpeg

# dedupenv.cpp: recycle bin (SHFileOperationW), resource manager location (ILCreateFromPathW),
# Dark title bar (DwmSetWindowAttribute).
win32: LIBS += -lshell32 -lole32 -ldwmapi

# --- Algorithm layer ------------------------------------------------------------------
# Pure algorithm/caching/feature calculation/background scanning, does not rely on windows.
SOURCES += \
    $$PWD/dedupenv.cpp \
    $$PWD/cacheio.cpp \
    $$PWD/deduputils.cpp \
    $$PWD/webpquality.cpp \
    $$PWD/paircandidates.cpp \
    $$PWD/dedupworker.cpp

HEADERS += \
    $$PWD/deduppch.h \
    $$PWD/dedupenv.h \
    $$PWD/cacheio.h \
    $$PWD/deduputils.h \
    $$PWD/webpquality.h \
    $$PWD/pairstate_math.h \
    $$PWD/dedupworker.h \
    $$PWD/paircandidates.h \
    $$PWD/pathguard.h \
    $$PWD/lrucache.h

# ---View layer ---------------------------------------------------------------
# Double image comparison, pairing list, directory comparison, import and sorting session. Still a control, but not dependent on any
# Window of gi.
SOURCES += \
    $$PWD/dedupimagedisplaywidget.cpp \
    $$PWD/duplicatepairlistview.cpp \
    $$PWD/paircontextmenu.cpp \
    $$PWD/foldercomparewidget.cpp \
    $$PWD/importdedupe.cpp \
    $$PWD/foldercompare.cpp \
    $$PWD/dupmove.cpp

HEADERS += \
    $$PWD/DedupImageDisplayWidget.h \
    $$PWD/duplicatepairlistview.h \
    $$PWD/paircontextmenu.h \
    $$PWD/foldercomparewidget.h \
    $$PWD/importdedupe.h \
    $$PWD/foldercompare.h \
    $$PWD/dupmove.h \
    $$PWD/folderscope.h \
    $$PWD/folderregionjump.h \
    $$PWD/foldergroup.h

FORMS += \
    $$PWD/foldercomparewidget.ui

# ---Window layer ---------------------------------------------------------------
# Deduplication/pairing main window. tqe opens it from the Tools menu; gi still holds one in main().
SOURCES += $$PWD/imagededuplicatewindow.cpp
HEADERS += $$PWD/imagededuplicatewindow.h
FORMS   += $$PWD/imagededuplicatewindow.ui
