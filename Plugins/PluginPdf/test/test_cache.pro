QT += core gui
CONFIG += c++17 console
CONFIG -= app_bundle
TEMPLATE = app
TARGET = test_cache

# 只测 PdfPageCache（不依赖 QtPdf）
INCLUDEPATH += $$PWD/..
SOURCES += test_cache.cpp $$PWD/../pdfpagecache.cpp
HEADERS += $$PWD/../pdfpagecache.h
