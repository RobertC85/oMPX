# ompxd - oMPX headless engine. Links JMPX's libJMPX (MIT). JMPX_SRC = path to the built JMPX checkout.
#   qmake JMPX_SRC=$HOME/src/JMPX ../ompxd.pro && make
#   For the PowerEdge 860 (Xeon X3220): qmake ... "QMAKE_CXXFLAGS+=-march=core2"
isEmpty(JMPX_SRC): JMPX_SRC = $$(HOME)/src/JMPX
QT -= gui
QT += network
CONFIG += console c++14 release
TARGET = ompxd
SOURCES += src/main.cpp src/mpx.cpp src/stream_input.cpp src/proc.cpp src/rds_text.cpp src/web.cpp src/service.cpp src/audio_io.cpp src/monitor.cpp
# the rest is header-only on purpose: failover.h/config.h/playlist.h are built by standalone tests too
HEADERS += src/log.h src/audio_io.h src/config.h src/mpx.h src/stream_input.h src/failover.h src/proc.h src/rds_text.h src/service.h src/playlist.h src/siggen.h src/version.h src/web.h src/scope_tap.h src/configlib.h src/feedgate.h src/testtone.h src/monitor.h
# the browser UI pages, built into the binary
RESOURCES += src/web/web.qrc
CONFIG += link_pkgconfig
PKGCONFIG += libavformat libavcodec libswresample libavutil
INCLUDEPATH += src $$JMPX_SRC/libJMPX $$JMPX_SRC/rtaudio-4.1.2 $$JMPX_SRC/rtaudio-4.1.2/include $$JMPX_SRC/kiss_fft130 $$JMPX_SRC/libopus-1.2-alpha/include
DEFINES += REAL_FASTFIR "kiss_fft_scalar=double" __UNIX_JACK__
QMAKE_CXXFLAGS += -O2 -Wno-deprecated -Wno-deprecated-declarations
LIBS += -L$$JMPX_SRC/build -llibJMPX -lopus -lasound -lpthread
# rpath for running from the build tree; the installer copies liblibJMPX.so next to ompxd in /opt/ompx/lib
QMAKE_LFLAGS += -Wl,-rpath,\'\$$ORIGIN/../lib\' -Wl,-rpath,$$JMPX_SRC/build
