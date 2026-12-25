# HEIC/HEIF image decoding (libheif + libde265).
# The consumer must set HEIF_ROOT to a directory containing include/libheif/
# and lib/heif.lib (+ the matching heif.dll at runtime). No absolute paths here
# because common is a public repository.
isEmpty(HEIF_ROOT): error("imageio.pri: set HEIF_ROOT before including this file")

INCLUDEPATH += $$PWD $${HEIF_ROOT}/include
SOURCES     += $$PWD/heifimage.cpp \
               $$PWD/heifplugin.cpp \
               $$PWD/imageio.cpp
HEADERS     += $$PWD/heifimage.h \
               $$PWD/heifplugin.h \
               $$PWD/imageio.h
OTHER_FILES += $$PWD/qheif.json
QT          += gui
win32: LIBS += -L$${HEIF_ROOT}/lib -lheif
