QT += core gui quick network widgets svg
CONFIG += c++17
TEMPLATE = app
TARGET = duckvox

# The release version, single source of truth: PKGBUILD's pkgver and the
# GitHub tag read this number, the app shows it in Settings → About and in
# `duckvox --version`. Bump it (and pkgrel) together at release time.
VERSION = 2.5.0
# Double-escaped quotes: qmake hands \" to the Makefile, make's shell pass
# strips the backslashes, so the compiler really sees -DAPP_VERSION="2.5.0".
# A single \\" loses the quotes in the shell pass and the macro becomes the
# bare token 2.5.0 — that broke the build once already.
DEFINES += APP_VERSION=\\\"$$VERSION\\\"

SOURCES += \
    src/main.cpp \
    src/backend.cpp \
    src/theme.cpp \
    src/translator.cpp \
    src/store.cpp \
    src/recorder.cpp \
    src/engine.cpp \
    src/tinyasr_engine.cpp \
    src/inserter.cpp \
    src/textpipeline.cpp \
    src/controlserver.cpp \
    src/statusreporter.cpp \
    src/trayicon.cpp

HEADERS += \
    src/backend.h \
    src/theme.h \
    src/translator.h \
    src/store.h \
    src/recorder.h \
    src/engine.h \
    src/tinyasr_engine.h \
    src/inserter.h \
    src/textpipeline.h \
    src/controlserver.h \
    src/statusreporter.h \
    src/trayicon.h

RESOURCES += src/resources.qrc

# tinyasr (in-process int4 Zipformer recognition, C ABI static library).
# Opt-in: pass TINYASR_DIR=<path to a tinyasr checkout> to qmake. The
# tinyasr_engine.cpp source is always compiled (it holds the pure helpers
# — catalog, paths, WAV reader, text joining — that engine.cpp links in
# either mode); VOX_TINYASR only switches on the libtinyasr calls inside
# it. Without it the build is the sherpa-onnx-only binary that CI produces
# (no Rust toolchain needed) and the "tinyasr" catalog entries are absent.
# bin/build and pkgbuild pass it; see bin/build-tinyasr.sh for how the
# static library is produced.
#   qmake6 TINYASR_DIR=../tinyasr vox.pro
# The library has no dependencies of its own (empty [dependencies]); the
# libc flags are what its pthread/dl/m references need.
TINYASR_LIB = $$clean_path($$TINYASR_DIR/target/release)
exists($$TINYASR_LIB/libtinyasr.a) {
    DEFINES += VOX_TINYASR=1
    INCLUDEPATH += $$clean_path($$TINYASR_DIR/include)
    LIBS += -L$$TINYASR_LIB -ltinyasr -lpthread -ldl -lm
    message("tinyasr: enabled ($$TINYASR_LIB)")
} else {
    message("tinyasr: not found under TINYASR_DIR=$$TINYASR_DIR — building sherpa-onnx only")
}
