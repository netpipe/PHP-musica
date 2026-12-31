# PHP-musica client - qmake project (Qt 5.12 or newer)
QT       += core gui widgets network multimedia
CONFIG   += c++11
TARGET    = musica
TEMPLATE  = app

SOURCES  += main.cpp
HEADERS  += midiio.h synth.h

win32:      LIBS += -lwinmm
macx:       LIBS += -framework CoreMIDI -framework CoreFoundation
unix:!macx: LIBS += -lasound -lpthread

# FluidLite SoundFont synth (LGPL-2.1, see fluidlite/LICENSE), with .sf3 (Ogg-compressed SoundFont) support
INCLUDEPATH += fluidlite/include fluidlite fluidlite/stb
DEFINES     += SF3_SUPPORT=2
QMAKE_CFLAGS += -w
SOURCES  += \
    fluidlite/fluid_chan.c fluidlite/fluid_chorus.c fluidlite/fluid_conv.c fluidlite/fluid_defsfont.c \
    fluidlite/fluid_dsp_float.c fluidlite/fluid_gen.c fluidlite/fluid_hash.c fluidlite/fluid_init.c \
    fluidlite/fluid_list.c fluidlite/fluid_mod.c fluidlite/fluid_ramsfont.c fluidlite/fluid_rev.c \
    fluidlite/fluid_settings.c fluidlite/fluid_synth.c fluidlite/fluid_sys.c fluidlite/fluid_tuning.c \
    fluidlite/fluid_voice.c fluidlite/stb_vorbis_impl.c
win32: LIBS += -lm
unix:  LIBS += -lm

# the SoundFont travels with the program: inside the Mac app, next to the program elsewhere
# (any .sf2/.sf3 placed there is found at start; the biggest one wins)
macx {
    soundfont.files = soundfont.sf2
    soundfont.path = Contents/Resources
    QMAKE_BUNDLE_DATA += soundfont
} else {
    CONFIG += file_copies
    COPIES += soundfont
    soundfont.files = soundfont.sf2
    soundfont.path = $$OUT_PWD
}
