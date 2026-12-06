// PdfPageCache 逻辑验证（独立小程序，不依赖 QtPdf）
// 用法：g++ -std=c++17 -fPIC test_cache.cpp pdfpagecache.cpp -o test_cache $(pkg-config --cflags --libs Qt6Gui Qt6Core)
//   或在本工程里用 qmake 编一个临时测试。
#include "pdfpagecache.h"

#include <QCoreApplication>
#include <QDebug>
#include <QImage>
#include <cstdio>

static int g_fail = 0;
static void check(bool cond, const char *what)
{
    if (cond) {
        std::printf("  PASS  %s\n", what);
    } else {
        std::printf("  FAIL  %s\n", what);
        ++g_fail;
    }
    std::fflush(stdout);
}

// 生成指定尺寸的纯色图
static QImage makeImage(int w, int h, QColor c = QColor(Qt::white))
{
    QImage img(w, h, QImage::Format_ARGB32);
    img.fill(c);
    return img;
}

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);

    std::printf("== 1. 基本存取 ==\n");
    {
        PdfPageCache c(64LL * 1024 * 1024);
        check(!c.contains(0, QSize(100, 100)), "空缓存 contains 为 false");
        check(c.take(0, QSize(100, 100)).isNull(), "空缓存 take 返回空图");

        c.insert(0, QSize(100, 100), makeImage(100, 100));
        check(c.contains(0, QSize(100, 100)), "insert 后 contains 为 true");
        check(!c.take(0, QSize(100, 100)).isNull(), "take 命中返回非空图");
        check(c.count() == 1, "count == 1");
    }

    std::printf("== 2. 尺寸是 key 的一部分（缩放后旧图不命中）==\n");
    {
        PdfPageCache c;
        c.insert(3, QSize(595, 842), makeImage(595, 842));
        check(c.contains(3, QSize(595, 842)),  "原尺寸命中");
        check(!c.contains(3, QSize(1190, 1684)), "200% 尺寸不命中（防止拉伸糊图）");
    }

    std::printf("== 3. 字节预算与 LRU 淘汰 ==\n");
    {
        // 预算 4 MB；每张图 1000x1000 ARGB32 = 4,000,000 字节 ≈ 3.81 MB
        // 所以最多存 1 张
        PdfPageCache c(4LL * 1024 * 1024);
        const QSize sz(1000, 1000);
        c.insert(0, sz, makeImage(1000, 1000));
        check(c.count() == 1, "第 1 张存入后 count == 1");
        c.insert(1, sz, makeImage(1000, 1000));
        check(c.count() == 1, "超预算后仍只留 1 张");
        check(!c.contains(0, sz), "最早的页被淘汰（LRU）");
        check(c.contains(1, sz),  "最新插入的页保留");
        check(c.usedBytes() <= c.maxBytes(), "占用不超预算");
    }

    std::printf("== 4. take 会刷新 LRU 顺序 ==\n");
    {
        // 预算够放 2 张（每张约 3.81MB，预算 10MB）
        PdfPageCache c(10LL * 1024 * 1024);
        const QSize sz(1000, 1000);
        c.insert(0, sz, makeImage(1000, 1000));
        c.insert(1, sz, makeImage(1000, 1000));
        check(c.count() == 2, "两张都在");

        c.take(0, sz);                 // 访问第 0 页 -> 它变成"最近使用"
        c.insert(2, sz, makeImage(1000, 1000));   // 触发淘汰，应淘汰第 1 页
        check(!c.contains(1, sz), "未被访问的第 1 页被淘汰");
        check(c.contains(0, sz),  "刚访问过的第 0 页保留");
        check(c.contains(2, sz),  "新插入的第 2 页保留");
    }

    std::printf("== 5. 单页超预算不缓存 ==\n");
    {
        PdfPageCache c(1LL * 1024 * 1024);   // 1 MB
        c.insert(0, QSize(2000, 2000), makeImage(2000, 2000));  // 16 MB > 预算
        check(c.count() == 0, "超预算的单页不被缓存");
        check(c.usedBytes() == 0, "占用仍为 0");
    }

    std::printf("== 6. evictOtherSizes（缩放后淘汰旧尺寸）==\n");
    {
        PdfPageCache c(128LL * 1024 * 1024);
        c.insert(0, QSize(595, 842),   makeImage(595, 842));
        c.insert(1, QSize(595, 842),   makeImage(595, 842));
        c.insert(0, QSize(1190, 1684), makeImage(1190, 1684));
        check(c.count() == 3, "混存两种尺寸共 3 条");

        const int removed = c.evictOtherSizes(QSize(1190, 1684));
        check(removed == 2, "淘汰了 2 条旧尺寸条目");
        check(c.count() == 1, "只剩 1 条");
        check(c.contains(0, QSize(1190, 1684)), "新尺寸条目保留");
        check(c.usedBytes() >= 0, "字节计数未变负");
    }

    std::printf("== 7. 覆盖写同一 key 不重复计费 ==\n");
    {
        PdfPageCache c;
        const QSize sz(500, 500);
        c.insert(0, sz, makeImage(500, 500));
        const qint64 first = c.usedBytes();
        c.insert(0, sz, makeImage(500, 500));
        check(c.count() == 1, "仍是 1 条");
        check(c.usedBytes() == first, "字节数未重复累加");
    }

    std::printf("== 8. clear ==\n");
    {
        PdfPageCache c;
        c.insert(0, QSize(100, 100), makeImage(100, 100));
        c.insert(1, QSize(100, 100), makeImage(100, 100));
        c.clear();
        check(c.count() == 0, "clear 后 count == 0");
        check(c.usedBytes() == 0, "clear 后字节数为 0");
        check(!c.contains(0, QSize(100, 100)), "clear 后不再命中");
    }

    std::printf("== 9. 空图不入缓存 ==\n");
    {
        PdfPageCache c;
        c.insert(0, QSize(100, 100), QImage());
        check(c.count() == 0, "空图被忽略");
    }

    std::printf("\n");
    if (g_fail == 0) {
        std::printf("全部通过 ✓\n");
        return 0;
    }
    qInfo() << g_fail << " 项失败 ✗";
    return 1;
}
