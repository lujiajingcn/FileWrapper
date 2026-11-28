#ifndef FW_TESTBASE_H
#define FW_TESTBASE_H

// crypto_tests.cpp / fwda_tests.cpp 共用的极简断言基建。
// 每个测试程序是独立可执行文件、且只有一个翻译单元 include 本头，
// 因此用命名空间内的静态变量，不会跨 TU 冲突。
// plugin_tests.cpp 有自己的 g_pass/g_skipped/g_log 体系，不在此列。

#include <cstdio>

namespace FwTestBase {

inline int g_fail = 0;

inline void check(bool ok, const char *psName)
{
    std::printf("%s %s\n", ok ? "[ OK ]" : "[FAIL]", psName);
    if (!ok)
        ++g_fail;
}

inline void printSummary()
{
    std::printf("\n%s（%d 项失败）\n", g_fail == 0 ? "全部通过" : "存在失败", g_fail);
}

} // namespace FwTestBase

#endif // FW_TESTBASE_H
