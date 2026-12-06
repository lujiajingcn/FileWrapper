QT += core gui widgets pdf
CONFIG += c++17 console
CONFIG -= app_bundle

TARGET = test_e2e
TEMPLATE = app

# 插件接口头文件（主程序与插件共用）
INCLUDEPATH += $$PWD/../../../include

SOURCES += test_e2e.cpp

# 不链接 PluginPdf 源码：测试要加载**真实构建产物** PluginPdf.dll，
# 这样测到的才是宿主实际会加载的那个二进制。
