#-------------------------------------------------
#
# PluginBook - 电子书预览插件（EPUB / FB2）
#
#-------------------------------------------------

QT       += core gui widgets xml

greaterThan(QT_MAJOR_VERSION, 4): QT += widgets

TARGET = PluginBook
TEMPLATE = lib

DEFINES += QT_DEPRECATED_WARNINGS

CONFIG += c++11

# -------------------------------------------------
# libmobi（vendored 源码，静态库 libmobi.a）
# - 用内置 miniz.c 代替 zlib，用内置 xmlwriter 代替 libxml2，无外部依赖。
# - 因 miniz.c 的 amalgamation 模式（见 thirdparty/libmobi/Makefile.mingw 说明），
#   libmobi 用独立 Makefile 预编译为静态库，这里只负责链接，避免 qmake 把
#   miniz.c 误判为头文件依赖而丢弃导致链接失败。
# - 许可证：LGPL v3（静态链接保留署名与源码获取说明即可）。
#
# 平台差异：Makefile.mingw 开头是 `SHELL := cmd.exe`，在 Linux/macOS 上会让整份
# Makefile 失效，因此 unix 走 Makefile.unix（mkdir -p + -fPIC）。
# -------------------------------------------------
LIBMOBI_DIR = $$PWD/thirdparty/libmobi
INCLUDEPATH += $$LIBMOBI_DIR/src
DEFINES     += WITH_LIBMOBI
CONFIG(debug, debug|release) {
    LIBMOBI_OBJ = $$OUT_PWD/libmobi-obj-debug
    LIBMOBI_LIB = $$OUT_PWD/libmobi-lib-debug
} else {
    LIBMOBI_OBJ = $$OUT_PWD/libmobi-obj-release
    LIBMOBI_LIB = $$OUT_PWD/libmobi-lib-release
}
LIBS        += -L$$LIBMOBI_LIB -lmobi

win32 {
    LIBMOBI_MAKEFILE = Makefile.mingw
} else {
    LIBMOBI_MAKEFILE = Makefile.unix
}

# 链接 PluginBook 前，先用独立 Makefile 构建 libmobi.a
libmobi.target    = $$LIBMOBI_LIB/libmobi.a
libmobi.commands  = $(MAKE) -C \"$$shell_path($$LIBMOBI_DIR)\" -f $$LIBMOBI_MAKEFILE OBJDIR=\"$$shell_path($$LIBMOBI_OBJ)\" LIBDIR=\"$$shell_path($$LIBMOBI_LIB)\"
libmobi.depends   = $$files($$LIBMOBI_DIR/src/*.c) $$files($$LIBMOBI_DIR/src/*.h) $$LIBMOBI_DIR/$$LIBMOBI_MAKEFILE
PRE_TARGETDEPS   += $$LIBMOBI_LIB/libmobi.a
QMAKE_EXTRA_TARGETS += libmobi

SOURCES += \
        mainwindow.cpp \
        pluginbook.cpp

HEADERS += \
        mainwindow.h \
        pluginbook.h

# 自包含的 ZIP 读取器来自 Plugins/common/（与 PluginWord 共享同一份源码，
# 由 plugin_common.pri 编进本插件的 DLL）。它用 zlib 解压 deflate 条目，
# 链接 MinGW 自带的静态 libz.a（无需额外部署 zlib1.dll）。
PLUGIN_SHARED_SOURCES = zipreader
LIBS += -lz

FORMS += \
        mainwindow.ui

# 插件始终输出到主程序 exe 同级的 plugins/ 目录（自动适配 debug/release 与构建根目录）
# 公共设置（输出目录 + 插件元数据 sidecar：plugins/<DLL基名>.json）
PLUGIN_METADATA_JSON = $$PWD/pluginBook.json
PLUGIN_CLASS_HEADER  = $$PWD/pluginbook.h
include(../plugin_common.pri)

# Default rules for deployment.
qnx: target.path = /tmp/$${TARGET}/bin
else: unix:!android: target.path = /opt/$${TARGET}/bin
!isEmpty(target.path): INSTALLS += target
