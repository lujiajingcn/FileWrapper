// ============================================================================
// PluginPdf 异步渲染端到端实测
//
// 目的：验证「QPdfPageRenderer 异步渲染 + LRU 缓存 + ±2 预取」在真实 PDF 上的
// 行为，而不是只看编译通过。
//
// 测什么：
//   1. 首屏是否走占位图 → 渲染完成上屏（异步链路通）
//   2. 翻页时 UI 线程是否被阻塞（异步的核心价值：阻塞时间应远小于同步渲染）
//   3. 回翻是否命中缓存（预取生效 → 近乎零延迟）
//   4. 缩放后旧尺寸结果是否被丢弃（epoch + 尺寸双保险）
//   5. 关闭文档时后台线程是否安全收手（无崩溃）
//
// 怎么测：加载真实 PluginPdf.dll，用 QPluginLoader 拿到 PluginInterface，
// 通过 QAction 触发翻页/缩放，用 QElapsedTimer 量 UI 线程被占用的时间。
// 「是否命中缓存」通过观察 label 的 pixmap 是否在**触发后的同一事件循环内**
// 立刻变成目标页来判断：命中 = 同步上屏；未命中 = 先上占位图再等信号。
// ============================================================================

#include "plugininterface.h"

#include <QAction>
#include <QApplication>
#include <QColor>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileInfo>
#include <QLabel>
#include <QLineEdit>
#include <QPixmap>
#include <QPluginLoader>
#include <QScrollArea>
#include <QSet>
#include <QStatusBar>
#include <QThread>
#include <QTimer>
#include <QToolBar>
#include <QWidget>

#include <cstdio>

static int g_fail = 0;

static void check(bool cond, const char *what)
{
    std::printf("  %s  %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) ++g_fail;
}

static void section(const char *title)
{
    std::printf("\n=== %s ===\n", title);
}

// 处理事件循环 ms 毫秒，让后台渲染结果有机会回到主线程。
static void spin(int ms)
{
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}

// 统计图像里的不同颜色数（抽样，避免遍历全图太慢）。
// 占位图 = 纯色底 + 少量文字，颜色数很少；真实 PDF 页有抗锯齿，颜色数明显更多。
static int distinctColors(const QImage &img)
{
    QSet<QRgb> seen;
    const int stepX = qMax(1, img.width() / 40);
    const int stepY = qMax(1, img.height() / 40);
    for (int y = 0; y < img.height(); y += stepY)
        for (int x = 0; x < img.width(); x += stepX)
            seen.insert(img.pixel(x, y));
    return seen.size();
}

// 把当前画面存成 PNG，供人工肉眼确认（测试只判断「不是占位图」，
// 画面内容对不对要靠人看）。
static void dumpFrame(QLabel *lb, const char *name)
{
    const QPixmap pm = lb->pixmap();
    if (pm.isNull()) {
        std::printf("  [dump] %s: 画面为空\n", name);
        return;
    }
    const QString path = QStringLiteral("C:/Users/lujiajing/AppData/Local/Temp/pdf_test/%1.png")
                             .arg(QLatin1String(name));
    pm.save(path);
    std::printf("  [dump] %s -> %dx%d, %d 种颜色 -> %s\n",
                name, pm.width(), pm.height(),
                distinctColors(pm.toImage()), qPrintable(path));
}

// 等到 label 上出现「真实渲染页」为止；返回等待毫秒数，超时返回 -1。
// 判定依据（实测标定）：占位图 = 纯色底 + 一行文字，颜色数 4~6；
//                       真实 PDF 页即使留白很多（如目录页）也有 13 种以上。
// 阈值取 8，落在两者之间。
static int waitForRealPage(QLabel *lb, int budgetMs)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < budgetMs) {
        QApplication::processEvents(QEventLoop::AllEvents, 10);
        const QPixmap pm = lb->pixmap();
        if (!pm.isNull()) {
            const QImage img = pm.toImage();
            if (!img.isNull() && img.width() > 8 && img.height() > 8
                && distinctColors(img) >= 8)
                return int(t.elapsed());
        }
        QThread::msleep(1);
    }
    return -1;
}

// 触发一个动作并量「画面变成新的真实渲染页」要多久；返回毫秒数，超时返回 -1。
//
// 两个实测踩到的坑，决定了这个函数的形状：
//  1. 不能只判断"当前是不是真实页"：翻页瞬间画面还停在上一页的真实页上，
//     会立刻误判成功（跳末页返回 2ms，其实根本没换页）。必须比对 cacheKey。
//  2. 不能"先 trigger 再记 oldKey"：缓存命中时 setPixmap 在 trigger() 内**同步**
//     完成，等你记 oldKey 时画面已经换好了，于是永远等不到变化而超时
//     （实测踩到：下一页 dump 出来是真实目录页，却报 -1）。
//     所以 oldKey 必须在 trigger 之前记。
static int triggerAndWaitPageChange(QAction *act, QLabel *lb, int budgetMs)
{
    const qint64 oldKey = lb->pixmap().cacheKey();
    QElapsedTimer t;
    t.start();
    act->trigger();
    while (t.elapsed() < budgetMs) {
        QApplication::processEvents(QEventLoop::AllEvents, 10);
        const QPixmap pm = lb->pixmap();
        if (!pm.isNull() && pm.cacheKey() != oldKey) {
            const QImage img = pm.toImage();
            if (!img.isNull() && distinctColors(img) >= 8)
                return int(t.elapsed());
        }
        QThread::msleep(1);
    }
    return -1;
}

// 兼容旧调用点：只等画面变化（调用方自己负责先 trigger）。
static int waitForPageChange(QLabel *lb, int budgetMs)
{
    const qint64 oldKey = lb->pixmap().cacheKey();
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < budgetMs) {
        QApplication::processEvents(QEventLoop::AllEvents, 10);
        const QPixmap pm = lb->pixmap();
        if (!pm.isNull() && pm.cacheKey() != oldKey) {
            const QImage img = pm.toImage();
            if (!img.isNull() && distinctColors(img) >= 8)
                return int(t.elapsed());
        }
        QThread::msleep(1);
    }
    return -1;
}

// 页面边框色（与 mainwindow.cpp 的 kPageFrameColor 一致）与视图底色。
static const QColor kFrameColor(0x4A, 0x4F, 0x57);
static const QColor kViewportColor(0xD5, 0xD9, 0xDF);

// 四角 + 四边中点是否都落在边框色上 —— 页面范围是否被标出来。
static bool hasPageFrame(const QImage &img)
{
    if (img.isNull() || img.width() < 4 || img.height() < 4)
        return false;
    const int w = img.width(), h = img.height();
    const QPoint pts[8] = {
        QPoint(0, 0), QPoint(w - 1, 0), QPoint(0, h - 1), QPoint(w - 1, h - 1),
        QPoint(w / 2, 0), QPoint(w / 2, h - 1), QPoint(0, h / 2), QPoint(w - 1, h / 2)
    };
    for (const QPoint &p : pts)
        if (img.pixelColor(p) != kFrameColor)
            return false;
    return true;
}

int main(int argc, char *argv[])
{
    // 无缓冲：进程崩溃时也能看到已经打印的内容（排查问题靠这个）
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    QApplication app(argc, argv);

    const QString dllPath = QString::fromLocal8Bit(qgetenv("FW_PDF_DLL"));
    const QString pdfPath = QString::fromLocal8Bit(qgetenv("FW_PDF_FILE"));

    std::printf("DLL : %s\n", qPrintable(dllPath));
    std::printf("PDF : %s\n", qPrintable(pdfPath));

    section("0. 前置检查");
    check(QFileInfo::exists(dllPath), "PluginPdf.dll 存在");
    check(QFileInfo::exists(pdfPath), "测试 PDF 存在");
    if (!QFileInfo::exists(dllPath) || !QFileInfo::exists(pdfPath)) {
        std::printf("\n前置条件不满足，终止。\n");
        return 2;
    }
    std::printf("  PDF 大小: %.2f MB\n", QFileInfo(pdfPath).size() / 1048576.0);

    section("1. 加载插件");
    QPluginLoader loader(dllPath);
    QObject *obj = loader.instance();
    check(obj != nullptr, "QPluginLoader 实例化成功");
    if (!obj) {
        std::printf("  错误: %s\n", qPrintable(loader.errorString()));
        return 2;
    }
    auto *iface = qobject_cast<PluginInterface *>(obj);
    check(iface != nullptr, "qobject_cast 到 PluginInterface 成功");
    if (!iface) return 2;
    std::printf("  apiVersion = %d (期望 %d)\n", iface->apiVersion(), PLUGIN_API_VERSION);
    check(iface->apiVersion() == PLUGIN_API_VERSION, "接口版本匹配");
    check(iface->prefersFileByPath(), "声明 prefersFileByPath（走路径通道）");

    PluginInterface *inst = iface->createInstance();
    check(inst != nullptr, "createInstance 返回独立实例");
    if (!inst) return 2;

    QWidget *w = inst->getPluginWidget();
    check(w != nullptr, "getPluginWidget 返回窗口");
    if (!w) return 2;
    w->resize(1000, 800);
    w->show();
    QApplication::processEvents();

    auto *lb = w->findChild<QLabel *>(QStringLiteral("label"));
    check(lb != nullptr, "找到内容区 QLabel");
    if (!lb) return 2;

    // 翻页/缩放动作
    auto *actNext  = w->findChild<QAction *>(QStringLiteral("actionNextPage"));
    auto *actPre   = w->findChild<QAction *>(QStringLiteral("actionPrePage"));
    auto *actFirst = w->findChild<QAction *>(QStringLiteral("actionFirstPage"));
    auto *actLast  = w->findChild<QAction *>(QStringLiteral("actionLastPage"));
    auto *actZIn   = w->findChild<QAction *>(QStringLiteral("actionZoomIn"));
    auto *actZOut  = w->findChild<QAction *>(QStringLiteral("actionZoomOut"));
    check(actNext && actPre && actFirst && actLast && actZIn && actZOut,
          "6 个动作全部找到");
    if (!(actNext && actPre && actFirst && actLast && actZIn && actZOut)) return 2;

    section("2. 打开 PDF（首屏应为「占位图 → 真实页」）");
    QElapsedTimer tOpen;
    tOpen.start();
    const bool ok = inst->sendFileByPath(pdfPath, QFileInfo(pdfPath).fileName());
    const qint64 openMs = tOpen.elapsed();
    check(ok, "sendFileByPath 返回 true");
    if (!ok) {
        std::printf("  lastError: %s\n", qPrintable(inst->lastError()));
        return 2;
    }
    std::printf("  打开耗时: %lld ms（异步：只提交请求，不等渲染）\n", openMs);

    const int firstPageMs = waitForRealPage(lb, 15000);
    check(firstPageMs >= 0, "首屏在 15s 内渲染上屏");
    std::printf("  首屏上屏等待: %d ms\n", firstPageMs);
    dumpFrame(lb, "01_first_page");

    // 页数：读页码框的文本 "N/M"
    auto *le = w->findChild<QLineEdit *>();
    int pageCount = 0;
    if (le) {
        const QString txt = le->text();
        const int slash = txt.indexOf(QLatin1Char('/'));
        if (slash > 0) pageCount = txt.mid(slash + 1).toInt();
        std::printf("  页码框: \"%s\" -> 共 %d 页\n", qPrintable(txt), pageCount);
    }
    check(pageCount > 1, "文档页数 > 1（可测翻页）");
    if (pageCount <= 1) {
        std::printf("\n单页文档，跳过翻页测试。\n");
        return g_fail == 0 ? 0 : 1;
    }

    section("3. 翻页：UI 线程阻塞时间（异步的核心指标）");
    // 异步化的价值：触发翻页后 UI 线程应立即返回（只提交请求 + 画占位图），
    // 而不是卡在同步 render() 上。用触发动作的耗时来量。
    const int nextMs = triggerAndWaitPageChange(actNext, lb, 15000);
    check(nextMs >= 0, "下一页渲染上屏");
    std::printf("  触发「下一页」到画面更新: %d ms\n", nextMs);
    dumpFrame(lb, "02_next_page");

    section("4. 回翻：应命中缓存（预取生效）");
    // 上一页刚被预取过，回翻应直接命中缓存 —— 触发后几乎立刻就有真实页。
    const int backMs = triggerAndWaitPageChange(actPre, lb, 15000);
    std::printf("  触发「上一页」到画面更新: %d ms\n", backMs);
    check(backMs >= 0, "回翻画面更新");
    check(backMs < 200, "回翻命中缓存（< 200ms，接近零延迟）");

    section("4b. 缓存命中 vs 未命中对照（优化的价值所在）");
    {
        // 未命中：跳到从未访问过的末页（476 页文档，±2 预取覆盖不到），必然要真渲染。
        const int missMs = triggerAndWaitPageChange(actLast, lb, 20000);
        std::printf("  未命中（首次跳末页）: %d ms\n", missMs);
        check(missMs >= 0, "末页（未命中）渲染上屏");

        // **必须先等预取完成**：跳末页会触发 474/475/476 的异步渲染，
        // 立刻回翻的话 475 页还在途，测到的仍是"未命中"（实测踩过：命中反而 132ms）。
        // 等 2s 让后台把 ±2 页都渲完进缓存。
        spin(2000);

        // 命中：回翻到刚被预取渲染完的 475 页，此时一定在缓存里。
        const int hitMs = triggerAndWaitPageChange(actPre, lb, 20000);
        std::printf("  命中（回翻到预取完成的页）: %d ms\n", hitMs);
        {
            const QString txt = le ? le->text() : QString();
            std::printf("  回翻后页码框: \"%s\"\n", qPrintable(txt));
            dumpFrame(lb, "02c_after_hit_back");
        }
        check(hitMs >= 0, "回翻（命中）画面更新");

        // 核心断言：命中必须明显快于未命中
        check(hitMs >= 0 && missMs >= 0 && hitMs < missMs,
              "缓存命中快于未命中（这是异步+缓存优化的直接收益）");
        if (hitMs > 0 && missMs > 0)
            std::printf("  加速比: %.1fx\n", double(missMs) / double(hitMs));
    }

    section("5. 连续快速翻页（压力：验证 epoch 丢弃与去重）");
    // 4b 把页码带到了末页，这里先回首页，否则连翻会被夹紧在末页、测不出东西。
    triggerAndWaitPageChange(actFirst, lb, 15000);

    // 快速连翻 8 次：每次触发都不应阻塞 UI；最终画面必须与页码一致。
    QElapsedTimer tRapid;
    tRapid.start();
    for (int i = 0; i < 8 && i < pageCount - 1; ++i) {
        actNext->trigger();
        QApplication::processEvents(QEventLoop::AllEvents, 2);
    }
    const qint64 rapidMs = tRapid.elapsed();
    std::printf("  连翻 %d 次占用 UI 线程: %lld ms（平均 %.1f ms/次）\n",
                qMin(8, pageCount - 1), rapidMs,
                rapidMs / double(qMin(8, pageCount - 1)));
    check(rapidMs < 800, "连续翻页不阻塞 UI（< 800ms）");

    // 等最终页稳定上屏。注意：连翻期间后台可能已经渲染完最后一页，
    // 此时画面不会再变，所以用 waitForRealPage（只要是真实页即可），
    // 真正的"页码与画面是否一致"由下面的页码断言保证。
    const int settleMs = waitForRealPage(lb, 15000);
    check(settleMs >= 0, "连翻后最终页是真实渲染页（无张冠李戴）");
    std::printf("  最终页上屏等待: %d ms\n", settleMs);
    {
        // 关键：连翻 8 次后页码必须真的前进了 8 页，且画面不是占位图。
        const QString txt = le ? le->text() : QString();
        const int slash = txt.indexOf(QLatin1Char('/'));
        const int curPage = slash > 0 ? txt.left(slash).toInt() : -1;
        std::printf("  连翻后页码框: \"%s\"（期望在第 8 页附近）\n", qPrintable(txt));
        check(curPage >= 8 && curPage <= 9, "连翻后页码与翻页次数一致（8 次 → 第 8/9 页）");
        dumpFrame(lb, "02b_after_rapid");
    }

    section("6. 缩放：旧尺寸结果必须被丢弃");
    const int zoomMs = triggerAndWaitPageChange(actZIn, lb, 15000);
    check(zoomMs >= 0, "放大后重新渲染上屏");
    std::printf("  触发「放大」到画面更新: %d ms\n", zoomMs);
    dumpFrame(lb, "03_zoomed_in");

    // 缩放后画面尺寸应变大（说明用的是新尺寸的图，不是拉伸旧图）
    {
        const QPixmap pm = lb->pixmap();
        if (!pm.isNull())
            std::printf("  当前画面尺寸: %dx%d\n", pm.width(), pm.height());
    }

    // 连续缩放多次：每次都递增 epoch，在途旧结果必须被丢弃
    for (int i = 0; i < 5; ++i) {
        actZOut->trigger();
        QApplication::processEvents(QEventLoop::AllEvents, 2);
    }
    spin(1500);
    {
        const QPixmap pm = lb->pixmap();
        check(!pm.isNull(), "连续缩放后画面仍有效（无崩溃/无空图）");
    }

    section("6b. 页面范围标记：边框 + 视图底色 + 状态栏尺寸");
    // 白底 PDF 铺在白底视图里看不出页面到哪儿为止，这里验证"范围被标出来"：
    //   * 视图底色是浅灰（白纸边缘可辨）
    //   * 上屏的每一页四边都有 1px 内侧边框
    //   * 边框不改变图像尺寸（滚动范围 / 适合宽度高度算出的比例都不受影响）
    //   * 状态栏给出页面尺寸（pt / mm / 英寸）+ 显示像素 + 缩放比例与模式
    {
        auto *sa = w->findChild<QScrollArea *>(QStringLiteral("scrollArea"));
        auto *sb = w->findChild<QStatusBar *>();
        auto *actFitW = w->findChild<QAction *>(QStringLiteral("actionFitWidth"));
        auto *actFitH = w->findChild<QAction *>(QStringLiteral("actionFitHeight"));
        auto *actReal = w->findChild<QAction *>(QStringLiteral("actionActualSize"));
        check(sa && sb && actFitW && actFitH && actReal, "scrollArea/statusBar/3 个缩放动作找到");
        if (sa && sb && actFitW && actFitH && actReal) {
            const QColor vc = sa->viewport()->palette().color(QPalette::Window);
            std::printf("  viewport 底色: %s（期望 %s）\n",
                        qPrintable(vc.name()), qPrintable(kViewportColor.name()));
            check(vc == kViewportColor, "视图底色为浅灰（白纸边缘可辨）");
            check((lb->alignment() & Qt::AlignHCenter) && (lb->alignment() & Qt::AlignVCenter),
                  "页面在视图中居中");

            const QImage img0 = lb->pixmap().toImage();
            check(hasPageFrame(img0), "当前页四边有页面边框（页面范围已标出）");
            check(img0.pixelColor(img0.width() / 2, img0.height() / 2) != kFrameColor,
                  "边框只占最外 1px，未覆盖页面中部");

            const QString msg = sb->currentMessage();
            std::printf("  状态栏: \"%s\"\n", qPrintable(msg));
            check(msg.contains(QStringLiteral("页面尺寸")), "状态栏含「页面尺寸」");
            check(msg.contains(QStringLiteral("pt")) && msg.contains(QStringLiteral("mm"))
                      && msg.contains(QStringLiteral("英寸")),
                  "页面尺寸同时给出 pt / mm / 英寸");
            check(msg.contains(QStringLiteral("显示 %1 × %2 px")
                                   .arg(img0.width()).arg(img0.height())),
                  "状态栏显示像素 == 实际 pixmap 尺寸（边框不改变尺寸）");

            // 换三种比例：边框都在，且状态栏的模式文字跟着变
            actFitW->trigger();
            spin(50);
            waitForRealPage(lb, 20000);
            QString m = sb->currentMessage();
            std::printf("  适合宽度状态栏: \"%s\"\n", qPrintable(m));
            check(hasPageFrame(lb->pixmap().toImage()), "适合宽度后边框仍在");
            check(m.contains(QStringLiteral("适合宽度")), "状态栏模式 = 适合宽度");
            check(m.contains(QStringLiteral("显示 %1 × %2 px")
                                 .arg(lb->pixmap().width()).arg(lb->pixmap().height())),
                  "适合宽度下显示像素与 pixmap 一致");

            actFitH->trigger();
            spin(50);
            waitForRealPage(lb, 20000);
            m = sb->currentMessage();
            std::printf("  适合高度状态栏: \"%s\"\n", qPrintable(m));
            check(hasPageFrame(lb->pixmap().toImage()), "适合高度后边框仍在");
            check(m.contains(QStringLiteral("适合高度")), "状态栏模式 = 适合高度");

            actReal->trigger();
            spin(50);
            waitForRealPage(lb, 20000);
            m = sb->currentMessage();
            std::printf("  实际大小状态栏: \"%s\"\n", qPrintable(m));
            check(hasPageFrame(lb->pixmap().toImage()), "实际大小后边框仍在");
            check(m.contains(QStringLiteral("100%")) && m.contains(QStringLiteral("手动")),
                  "实际大小 = 100% 手动");

            // ---- 三个按钮互斥：任何时刻最多一个按下，且与当前模式一致 ----
            // 统计"此刻有几个按下"的小工具
            auto checkedCount = [&]() {
                int n = 0;
                if (actFitW->isChecked()) ++n;
                if (actFitH->isChecked()) ++n;
                if (actReal->isChecked()) ++n;
                return n;
            };
            auto onlyChecked = [&](QAction *expect) {
                return checkedCount() == 1 && expect->isChecked();
            };

            check(onlyChecked(actReal), "实际大小后：只有「实际大小」按下");
            check(actFitW->isCheckable() && actFitH->isCheckable() && actReal->isCheckable(),
                  "三个动作都是 checkable（可显示按下态）");

            actFitW->trigger();
            spin(50);
            check(onlyChecked(actFitW), "点「适合宽度」后：只有它按下（其余自动弹起）");

            actFitH->trigger();
            spin(50);
            check(onlyChecked(actFitH), "点「适合高度」后：只有它按下");

            // 再点一次已按下的按钮：互斥组不允许弹起，否则会出现"三个都没按"的中间态
            actFitH->trigger();
            spin(50);
            check(onlyChecked(actFitH), "重复点已按下的「适合高度」：保持按下，不会弹起");

            actReal->trigger();
            spin(50);
            check(onlyChecked(actReal), "点「实际大小」后：只有它按下");

            // 手动放大/缩小到非 100%：不属于任何预设模式，三个都不按
            actZIn->trigger();
            spin(50);
            check(checkedCount() == 0, "手动放大到 105%：三个按钮都不按");

            // 再缩回 100%：就是实际大小，「实际大小」重新按下
            actZOut->trigger();
            spin(50);
            check(onlyChecked(actReal), "手动缩回 100%：「实际大小」重新按下");

            // 窗口 resize 只影响「适合」模式；手动 100% 不应被改写
            w->resize(1100, 900);
            QApplication::processEvents();
            spin(50);
            check(onlyChecked(actReal), "手动 100% 下 resize：勾选状态不被改写");
            w->resize(1000, 800);
            QApplication::processEvents();
            spin(50);
        }
    }

    section("7. 跳页（末页 / 首页）");
    QElapsedTimer tLast;
    tLast.start();
    actLast->trigger();
    const qint64 lastTriggerMs = tLast.elapsed();
    std::printf("  触发「末页」占用 UI 线程: %lld ms\n", lastTriggerMs);
    check(lastTriggerMs < 300, "跳末页不阻塞 UI");
    // 末页在 4b 已渲染过并进了缓存，这次可能直接命中 —— 画面本来就该"不变"，
    // 所以不能要求 cacheKey 变化，只要求是真实页 + 页码正确。
    const int lastMs = waitForRealPage(lb, 20000);
    check(lastMs >= 0, "末页是真实渲染页");
    std::printf("  末页上屏等待: %d ms\n", lastMs);
    {
        const QString txt = le ? le->text() : QString();
        std::printf("  末页页码框: \"%s\"（期望 %d/%d）\n", qPrintable(txt), pageCount, pageCount);
        check(txt == QStringLiteral("%1/%2").arg(pageCount).arg(pageCount),
              "末页页码夹紧到最后一页（不越界）");
        dumpFrame(lb, "04_last_page");
    }

    const int firstAgainMs = triggerAndWaitPageChange(actFirst, lb, 20000);
    check(firstAgainMs >= 0, "回首页渲染上屏");
    std::printf("  回首页上屏等待: %d ms\n", firstAgainMs);
    {
        const QString txt = le ? le->text() : QString();
        std::printf("  首页页码框: \"%s\"（期望 1/%d）\n", qPrintable(txt), pageCount);
        check(txt == QStringLiteral("1/%1").arg(pageCount), "回首页页码正确");
    }

    section("8. 关闭文档：后台线程安全收手（无崩溃）");
    inst->stopPlaybackAndWait();
    delete inst;
    inst = nullptr;
    spin(300);
    check(true, "实例销毁后进程仍存活（未崩溃）");

    // 再开一次：验证重新打开不崩（缓存/渲染器状态已复位）
    PluginInterface *inst2 = iface->createInstance();
    check(inst2 != nullptr, "销毁后仍能创建新实例");
    if (inst2) {
        QWidget *w2 = inst2->getPluginWidget();
        w2->show();
        QApplication::processEvents();
        const bool ok2 = inst2->sendFileByPath(pdfPath, QStringLiteral("reopen"));
        check(ok2, "重新打开成功");
        auto *lb2 = w2->findChild<QLabel *>(QStringLiteral("label"));
        const int reopenMs = lb2 ? waitForRealPage(lb2, 15000) : -1;
        check(reopenMs >= 0, "重新打开后首屏渲染上屏");
        std::printf("  重新打开首屏等待: %d ms\n", reopenMs);
        delete inst2;
    }

    section("9. 换文档：旧文档的在途结果不得盖掉新文档（epoch 校验）");
    // 这是 epoch 机制存在的唯一理由：两份 PDF 的第 1 页可能尺寸完全相同（都是 A4），
    // 只比尺寸无法识别"这是上一份文档的图"。必须靠 epoch。
    // 做法：打开 A → 立刻打开 B（A 的首屏渲染可能还在途）→ 确认最终画面是 B 的。
    const QString secondPdf = QString::fromLocal8Bit(qgetenv("FW_PDF_FILE2"));
    if (!secondPdf.isEmpty() && QFileInfo::exists(secondPdf)) {
        PluginInterface *instA = iface->createInstance();
        QWidget *wA = instA->getPluginWidget();
        wA->show();
        QApplication::processEvents();
        check(instA->sendFileByPath(pdfPath, QStringLiteral("docA")),
              "打开文档 A");
        // 不等 A 渲染完，立刻换 B —— 制造"A 的结果在途"的条件
        check(instA->sendFileByPath(secondPdf, QStringLiteral("docB")),
              "A 渲染未完成时立刻换文档 B");

        auto *lbA = wA->findChild<QLabel *>(QStringLiteral("label"));
        auto *leA = wA->findChild<QLineEdit *>();
        const int msB = lbA ? waitForRealPage(lbA, 20000) : -1;
        check(msB >= 0, "换文档后新文档首屏渲染上屏");
        std::printf("  换文档后上屏等待: %d ms\n", msB);

        if (leA) {
            const QString txt = leA->text();
            const int slash = txt.indexOf(QLatin1Char('/'));
            const int cnt = slash > 0 ? txt.mid(slash + 1).toInt() : -1;
            std::printf("  换文档后页码框: \"%s\"（B 的页数应为 %d）\n",
                        qPrintable(txt),
                        int(QFileInfo(secondPdf).size() > 0 ? cnt : -1));
            // A 是 476 页，B 只有几十页；页数不是 476 就说明状态确实换成了 B
            check(cnt > 0 && cnt != 476, "页码状态已切换到文档 B（不是 A 的 476 页）");
        }
        if (lbA) dumpFrame(lbA, "05_after_switch_doc");
        delete instA;
    } else {
        std::printf("  （未提供 FW_PDF_FILE2，跳过换文档测试）\n");
    }

    std::printf("\n========================================\n");
    std::printf("失败项: %d\n", g_fail);
    std::printf("========================================\n");
    return g_fail == 0 ? 0 : 1;
}
