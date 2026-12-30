# PHP-musica client - qmake project (Qt 5.12 or newer)
QT       += core gui widgets network multimedia
CONFIG   += c++11
TARGET    = musica
TEMPLATE  = app

SOURCES  += main.cpp
HEADERS  += midiio.h

win32:      LIBS += -lwinmm
macx:       LIBS += -framework CoreMIDI -framework CoreFoundation
unix:!macx: LIBS += -lasound -lpthread
