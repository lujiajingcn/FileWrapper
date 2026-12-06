#-------------------------------------------------
#
# PluginMedia - FFmpeg 8.1 video/audio player plugin
#
#-------------------------------------------------

QT       += widgets multimedia

greaterThan(QT_MAJOR_VERSION, 4): QT += widgets

TARGET = PluginMedia
TEMPLATE = lib

# Emit warnings for deprecated Qt APIs
DEFINES += QT_DEPRECATED_WARNINGS

# Qt6 需要 C++17（Qt5 也可用），播放器代码使用了 lambda / 泛型等 C++11+ 特性
CONFIG += c++17

SOURCES += \
        mainwindow.cpp \
        pluginmedia.cpp

HEADERS += \
        mainwindow.h \
        pluginmedia.h

FORMS += \
        mainwindow.ui

# ---------------------------------------------------------------------------
# FFmpeg 依赖：按平台分两路
#
#   win32  —— 仓库自带的 Windows 预编译库（lib/*.dll.a + include/），
#             版本 8.1，与 deploy/plugin-deps.manifest 里复制的 av*-62.dll 配套。
#   unix   —— 走系统安装的 FFmpeg（pkg-config 探测）。仓库不带 .so，
#             也没有交叉编译预编译包，所以 Linux/macOS 必须自己装：
#               Debian/Ubuntu: apt install libavcodec-dev libavformat-dev \
#                                  libavutil-dev libswresample-dev libswscale-dev
#               macOS:          brew install ffmpeg
#             pkg-config 找不到时直接报错中止，而不是悄悄生成一个链接失败的 Makefile。
#
# 代码只用到 avcodec / avformat / avutil / swresample / swscale 五个模块；
# avdevice / avfilter 在 win32 下仍链接（保持既有部署清单不变），unix 下不链。
# ---------------------------------------------------------------------------
win32 {
    INCLUDEPATH += $$PWD/include

    LIBS += $$PWD/lib/libavcodec.dll.a \
            $$PWD/lib/libavdevice.dll.a \
            $$PWD/lib/libavfilter.dll.a \
            $$PWD/lib/libavformat.dll.a \
            $$PWD/lib/libavutil.dll.a \
            $$PWD/lib/libswresample.dll.a \
            $$PWD/lib/libswscale.dll.a
} else {
    CONFIG += link_pkgconfig
    PKGCONFIG += libavcodec libavformat libavutil libswresample libswscale

    # pkg-config 缺失或找不到任一模块时给出可操作的报错，而不是让 make 报一堆
    # "undefined reference to av_*"（那种报错看不出是缺 FFmpeg）。
    # 注意：error() 的参数必须是单行，qmake 不支持用行尾反斜杠续行字符串。
    !system(pkg-config --exists libavcodec libavformat libavutil libswresample libswscale) {
        error("FFmpeg dev packages not found. Linux: apt install libavcodec-dev libavformat-dev libavutil-dev libswresample-dev libswscale-dev | macOS: brew install ffmpeg | or set PKG_CONFIG_PATH to your FFmpeg prefix.")
    }
}

# 插件始终输出到主程序 exe 同级的 plugins/ 目录（自动适配 debug/release 与构建根目录）
# 公共设置（输出目录 + 插件元数据 sidecar：plugins/<DLL基名>.json）
PLUGIN_METADATA_JSON = $$PWD/pluginMedia.json
PLUGIN_CLASS_HEADER  = $$PWD/pluginmedia.h
include(../plugin_common.pri)

# Default rules for deployment.
qnx: target.path = /tmp/$${TARGET}/bin
else: unix:!android: target.path = /opt/$${TARGET}/bin
!isEmpty(target.path): INSTALLS += target
