# datasetkit — 训练集文件管理(DS-02..DS-13)。
#
# 用法(消费方 .pro):
#     include($$PWD/common/datasetkit/datasetkit.pri)
#
# 模块依赖:
#   · Qt Core/Gui/Widgets(窗口与委托)
#   · common 自己的 litewidget / tagview / imageview / task / ui
#   · Windows shell(回收站 = IFileOperation)
# 不依赖 OpenCV / libjpeg / ffmpeg:缩略图走 QImageReader。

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
