# datasetkit — Training set file management (DS-02..DS-13).
#
# Usage (consumer .pro):
#     include($$PWD/common/datasetkit/datasetkit.pri)
#
# Module dependencies:
#   · Qt Core/Gui/Widgets (window and delegation)
#   · common own litewidget / tagview / imageview / task / ui
#   · Windows shell (recycle bin = IFileOperation)
# Do not rely on the OpenCV / libjpeg / ffmpeg: thumbnail to go to QImageReader.

INCLUDEPATH += $$PWD

SOURCES += \
    $$PWD/datasettypes.cpp \
    $$PWD/datasetindex.cpp \
    $$PWD/datasetissues.cpp \
    $$PWD/datasetfixer.cpp \
    $$PWD/datasetmanifest.cpp \
    $$PWD/datasetops.cpp \
    $$PWD/recyclebin.cpp \
    $$PWD/datasetcaptionsource.cpp \
    $$PWD/datasetthumbnailcache.cpp \
    $$PWD/datasetgridmodel.cpp \
    $$PWD/datasetgriddelegate.cpp \
    $$PWD/datasetprompt.cpp \
    $$PWD/renamedialog.cpp \
    $$PWD/dirtreemodel.cpp \
    $$PWD/movedialog.cpp \
    $$PWD/datasetviewerwindow.cpp \
    $$PWD/datasetbrowserwindow.cpp \
    $$PWD/datasetmultitagpanel.cpp

HEADERS += \
    $$PWD/datasettypes.h \
    $$PWD/datasetindex.h \
    $$PWD/datasetissues.h \
    $$PWD/datasetfixer.h \
    $$PWD/datasetmanifest.h \
    $$PWD/datasetops.h \
    $$PWD/recyclebin.h \
    $$PWD/datasetcaptionsource.h \
    $$PWD/datasetthumbnailcache.h \
    $$PWD/datasetgridmodel.h \
    $$PWD/datasetgriddelegate.h \
    $$PWD/datasetstyle.h \
    $$PWD/datasetprompt.h \
    $$PWD/renamedialog.h \
    $$PWD/dirtreemodel.h \
    $$PWD/movedialog.h \
    $$PWD/datasetviewerwindow.h \
    $$PWD/datasetbrowserwindow.h \
    $$PWD/datasetmultitagpanel.h

win32: LIBS += -lole32 -lshell32 -luuid
