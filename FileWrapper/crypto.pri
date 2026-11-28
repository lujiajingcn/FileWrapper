# ============================================================================
# crypto.pri —— FWDA v5 加密层源码清单（主程序 + 两个加密测试共用）
#
# 以前 FileWrapper/core.pri、tests/crypto_tests.pro、tests/fwda_tests.pro
# 各抄一份加密层 5 个 .cpp + Argon2 6 个 .c + INCLUDEPATH + LIBS，
# 新增/删源文件要改三处，漏一处就出现「某工程能编、另一个编不过」。
# 这里统一为单一来源。
#
# $$PWD 在 include 本文件的 .pri/.pro 上下文中指向**本文件所在目录**
# （FileWrapper/），因此路径不依赖调用方的工作目录。
#
# Argon2 使用固定版本 third_party/argon2（phc-winner-argon2 20190702，
# CC0/Apache-2.0），不依赖运行时 DLL，也不依赖网络。
# ============================================================================
FW_CRYPTO = $$PWD
ARGON2_DIR = $$FW_CRYPTO/../third_party/argon2

INCLUDEPATH += $$ARGON2_DIR/include $$ARGON2_DIR/src $$ARGON2_DIR/src/blake2

SOURCES += \
    $$FW_CRYPTO/crypto/cngcipher.cpp \
    $$FW_CRYPTO/crypto/argonderive.cpp \
    $$FW_CRYPTO/crypto/archivecrypto.cpp \
    $$FW_CRYPTO/crypto/archiveindex.cpp \
    $$FW_CRYPTO/crypto/keyring.cpp \
    $$ARGON2_DIR/src/argon2.c \
    $$ARGON2_DIR/src/core.c \
    $$ARGON2_DIR/src/encoding.c \
    $$ARGON2_DIR/src/ref.c \
    $$ARGON2_DIR/src/thread.c \
    $$ARGON2_DIR/src/blake2/blake2b.c

HEADERS += \
    $$FW_CRYPTO/crypto/cngcipher.h \
    $$FW_CRYPTO/crypto/argonderive.h \
    $$FW_CRYPTO/crypto/archivecrypto.h \
    $$FW_CRYPTO/crypto/archiveindex.h \
    $$FW_CRYPTO/crypto/keyring.h

# Windows CNG（bcrypt）与 DPAPI（crypt32）
win32: LIBS += -lbcrypt -lcrypt32
