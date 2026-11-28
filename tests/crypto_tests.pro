# ============================================================================
# crypto_tests.pro —— 加密层单测（CNG AES-GCM / HKDF / Argon2id）
#
# 构建：
#   mkdir _bw\crypto_tests && cd _bw\crypto_tests
#   qmake ..\..\tests\crypto_tests.pro
#   mingw32-make -j6
# 运行：crypto_tests.exe
#
# 只验证密码学原语与派生；不涉及归档格式（v5 的用例在后续阶段补）。
# ============================================================================

QT += core
QT -= gui
TEMPLATE = app
CONFIG += c++17 console
CONFIG -= app_bundle
TARGET = crypto_tests

SRC    = $$PWD/../FileWrapper

INCLUDEPATH += $$SRC

# 加密层源码清单（crypto/ + Argon2 + CNG 链接库）统一由 crypto.pri 提供
include($$SRC/crypto.pri)

SOURCES += crypto_tests.cpp
