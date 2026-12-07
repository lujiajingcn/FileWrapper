#include "mainwindow.h"
#include "ui_mainwindow.h"
#include <QDebug>
#include <QImage>
#include <QPixmap>
#include <QPainter>
#include <QPen>
#include <QColor>
#include <QFont>
#include <QPalette>
#include <QStatusBar>

namespace {
// 缓存预算：128 MB。按字节而非页数——300% 缩放下 A4 单页约 18 MB，
// 4096 上限时单页 64 MB，按页数定上限会在高缩放下失控。
constexpr qint64 kCacheBudgetBytes = 128LL * 1024 * 1024;
// 预取半径：翻到第 N 页时预渲染 N±2。连续翻页时下一页基本命中。
constexpr int kPrefetchRadius = 2;
// 单页渲染尺寸上限。433 字节的 PDF 也能声明 12000x12000pt，
// 无上限会一次分配 ~1.1GB。
constexpr int kMaxPdfRenderDim = 4096;
// 手动缩放的上下限（与放大/缩小按钮一致）。
constexpr int kMinScale = 20;
constexpr int kMaxScale = 300;
// 「适合宽度/高度」算出的比例允许落在手动区间之外：小窗口下 A4 适合宽度可能 < 20%，
// 大窗口下适合高度可能 > 300%。因此单独给一个更宽的夹紧范围，只防止 0/负数与失控放大。
constexpr int kMinFitScale = 5;
constexpr int kMaxFitScale = 800;
// 视图四周留白：适合宽度/高度时不能贴边，否则滚动条会与内容重叠。
constexpr int kFitMargin = 8;
// 页面边框颜色：必须同时与「白纸」和「灰底视图」都有足够对比度，
// 否则白底 PDF 铺在浅色视图里完全看不出页面边界。
const QColor kPageFrameColor(0x4A, 0x4F, 0x57);
// 视图底色：故意不用白色，让白色页面的边缘自然显现（配合 kPageFrameColor 双保险）。
const QColor kViewportColor(0xD5, 0xD9, 0xDF);
} // namespace

namespace {
// QPdfDocument 的错误码 -> 用户能照做的中文说明。
// 以前这些原因只进 qWarning，界面只剩「空文档」，用户分不清"文件是空的"
// 和"文件损坏/加密/读不到"。
QString pdfErrorText(QPdfDocument::Error err)
{
    switch (err)
    {
    case QPdfDocument::Error::InvalidFileFormat:
        return QStringLiteral("不是有效的 PDF 文件（文件已损坏，或扩展名与实际内容不符）。");
    case QPdfDocument::Error::IncorrectPassword:
        return QStringLiteral("该 PDF 已加密，需要密码才能打开；当前查看器不支持输入密码。");
    case QPdfDocument::Error::UnsupportedSecurityScheme:
        return QStringLiteral("该 PDF 使用了不支持的加密/安全方案，无法显示。");
    case QPdfDocument::Error::FileNotFound:
        return QStringLiteral("PDF 文件不存在或无法读取。");
    case QPdfDocument::Error::DataNotYetAvailable:
        return QStringLiteral("PDF 数据尚未就绪，无法显示。");
    case QPdfDocument::Error::None:
    case QPdfDocument::Error::Unknown:
        break;
    }
    return QStringLiteral("无法解析该 PDF（文件可能已损坏）。");
}
} // namespace

MainWindow::MainWindow(QWidget *parent) :
    QMainWindow(parent),
    m_renderer(nullptr),
    m_cache(kCacheBudgetBytes),
    m_renderEpoch(0),
    ui(new Ui::MainWindow)
{
    ui->setupUi(this);

    m_lbContent = ui->label;
    m_nCurPage = 0;
    m_nPageCount = 0;
    m_nScale = 100;
    m_zoomMode = ZoomMode::Manual;

    // 页面小于视图时居中显示（原来贴左上角，页面范围不直观）。
    m_lbContent->setAlignment(Qt::AlignCenter);

    // 视图底色改成浅灰：白底 PDF 铺在白底视图里看不出页面边界，
    // 灰底 + 页面边框（见 setPagePixmap）才能把"这一页到哪儿为止"标出来。
    if (ui->scrollArea && ui->scrollArea->viewport())
    {
        QPalette pal = ui->scrollArea->viewport()->palette();
        pal.setColor(QPalette::Window, kViewportColor);
        pal.setColor(QPalette::Base, kViewportColor);
        ui->scrollArea->viewport()->setAutoFillBackground(true);
        ui->scrollArea->viewport()->setPalette(pal);
    }
    if (ui->scrollAreaWidgetContents)
    {
        QPalette pal = ui->scrollAreaWidgetContents->palette();
        pal.setColor(QPalette::Window, kViewportColor);
        ui->scrollAreaWidgetContents->setAutoFillBackground(true);
        ui->scrollAreaWidgetContents->setPalette(pal);
    }

    // 异步渲染器：官方 QPdfPageRenderer，MultiThreaded 模式自带线程池。
    // 为什么不用手写 QThread + m_doc.render()：PDFium 的文档对象不支持多线程并发访问，
    // 手写方案要么加锁串行化（等于没异步），要么在文档关闭时与渲染线程竞态。
    // QPdfPageRenderer 内部已处理这些，且提供 requestId 便于丢弃过期结果。
    m_renderer = new QPdfPageRenderer(this);
    m_renderer->setRenderMode(QPdfPageRenderer::RenderMode::MultiThreaded);
    connect(m_renderer, &QPdfPageRenderer::pageRendered,
            this, &MainWindow::onPageRendered);

    // 「适合宽度 / 适合高度 / 实际大小」做成互斥的"当前模式"指示器：
    //   * exclusive 组保证用户点已按下的那个不会把它弹起来（避免出现三个都没按的中间态）
    //   * 真正的勾选状态由 syncZoomActions() 按 m_zoomMode / m_nScale 统一回写，
    //     不依赖 QActionGroup 的自动勾选 —— 手动放大/缩小后必须三个都不按，
    //     这件事自动勾选做不到（它只认"谁被点了"）。
    m_zoomGroup = new QActionGroup(this);
    m_zoomGroup->setExclusive(true);
    m_zoomGroup->addAction(ui->actionFitWidth);
    m_zoomGroup->addAction(ui->actionFitHeight);
    m_zoomGroup->addAction(ui->actionActualSize);
    syncZoomActions();

    //页码
    m_lePageNum = new QLineEdit;
    m_lePageNum->setMaximumWidth(72);
    m_lePageNum->setMaxLength(11);
    ui->mainToolBar->insertWidget(ui->actionLastPage,(QWidget *)m_lePageNum);
    connect(m_lePageNum, &QLineEdit::returnPressed, this, &MainWindow::gotoPage);

    // P2-10：初始就是"空文档"状态：翻页按钮不可用、页码显示"空文档"而不是 1/0，
    // 内容区也不再显示 .ui 里的占位文字 "TextLabel"。
    m_lbContent->setText(tr("空文档"));
    updatePageActions();
    setLineEditPageNum();
    updatePageInfo();
}

MainWindow::~MainWindow()
{
    // 必须先让后台渲染收手，再让 m_doc 析构：否则渲染线程可能仍在访问
    // 一个正在销毁的 QPdfDocument（use-after-free）。
    shutdownRenderer();
    delete m_lePageNum;
    delete ui;
}

// 让在途渲染失效并等线程池收手。
// setDocument(nullptr) 会让 QPdfPageRenderer 停止对该文档的调度；
// 配合 disconnect 保证此后不再有回调进入本对象。
//
// **必须在这里重连**：clearContent() 每次打开新文档前都会调用本函数，
// 若只 disconnect 不重连，第一次 clearContent() 之后 pageRendered 就永久失效，
// 所有渲染结果都收不到 —— 界面会永远停在「正在渲染第 N 页…」占位图上。
// （这个 bug 是端到端实测发现的：单元测试只覆盖缓存类，测不到信号链路。）
void MainWindow::shutdownRenderer()
{
    if (!m_renderer)
        return;
    disconnect(m_renderer, &QPdfPageRenderer::pageRendered,
               this, &MainWindow::onPageRendered);
    m_renderer->setDocument(nullptr);
    m_pending.clear();
    m_epochByRequest.clear();
    ++m_renderEpoch;   // 任何仍在排队的回调都会因 epoch 不匹配而被丢弃

    // 立即恢复连接：本对象还要继续用（析构时除外，那时 delete m_renderer 会自然断开）。
    // 用 Qt::UniqueConnection 防止重复连接堆积。
    connect(m_renderer, &QPdfPageRenderer::pageRendered,
            this, &MainWindow::onPageRendered, Qt::UniqueConnection);
}

void MainWindow::clearContent()
{
    // 先让在途渲染失效并收手，再关文档：顺序反了会让渲染线程访问已关闭的 m_doc。
    shutdownRenderer();
    m_cache.clear();

    // 成员声明顺序保证 m_pdfBuf 在 m_doc.close() 时仍然有效
    m_doc.close();
    m_pdfBuf.close();
    m_pdfBuf.setData(QByteArray());
    m_nPageCount = 0;
    m_nCurPage = 0;
    m_lastError.clear();   // 每次打开尝试/清屏都清掉上一次的失败原因
    // 缩放回到手动 100%：新文档的页面尺寸未知，沿用上一份文档算出的「适合」比例
    // 可能让新文档一打开就过大或过小。
    m_zoomMode = ZoomMode::Manual;
    m_nScale = 100;
    syncZoomActions();   // 复位为「实际大小」按下（新文档默认 100%）
    // P2-10：0 页时给出明确的"空文档"文案，并禁用翻页动作；
    // 页码框同样显示"空文档"，避免出现 "1/0" 这种无意义的页码。
    if (m_lbContent) m_lbContent->setText(tr("空文档"));
    updatePageActions();
    setLineEditPageNum();
    updatePageInfo();
}

// 打开失败：清掉旧画面并把中文原因留在内容区（插件层 lastError() 同时回报宿主）
void MainWindow::showLoadError(const QString &msg)
{
    m_lastError = msg;
    if (!m_lbContent) return;
    m_lbContent->setPixmap(QPixmap());   // QLabel 的 pixmap 与 text 互斥，先清图再写字
    m_lbContent->setText(msg);
    if (ui && ui->statusBar)
        ui->statusBar->showMessage(msg);   // 状态栏同步原因，别只留一句"空文档"
}

bool MainWindow::showPdf(char *szBuf, qint64 nFileLen)
{
    // 换文件先清掉上一份的画面/页码/文档：任何失败路径都不会残留旧 PDF 页面。
    // 原实现只在 load 失败时 qWarning，而 updatePage() 在 m_nPageCount<=0 时
    // 直接 return，导致界面仍显示上一个文件的内容。
    clearContent();

    if (szBuf == nullptr || nFileLen <= 0)
        return false;

    // 主程序会在 sendFileData 返回后释放原始缓冲区，因此必须复制一份数据。
    // QBuffer::setData() 会在内部保存副本；QPdfDocument::load(QIODevice*) 对
    // 可随机访问的 QBuffer 是同步的（本机 Qt 6.8.3 实测：load 返回即
    // status=Ready、pageCount 可用），无需等待 statusChanged 信号。
    // 注意该重载返回 void，加载结果只能用 error() / pageCount() 判断。
    m_pdfBuf.setData(QByteArray(szBuf, static_cast<qsizetype>(nFileLen)));
    if (!m_pdfBuf.open(QIODevice::ReadOnly))
    {
        qWarning() << "[PluginPdf] 无法打开内存 PDF 缓冲区.";
        showLoadError(QStringLiteral("无法打开 PDF 内存缓冲区。"));
        return false;
    }

    m_doc.load(&m_pdfBuf);
    if (m_doc.error() != QPdfDocument::Error::None || m_doc.pageCount() <= 0)
    {
        qWarning() << "[PluginPdf] PDF 加载失败, code =" << int(m_doc.error())
                   << ", pageCount =" << m_doc.pageCount();
        showLoadError(m_doc.error() != QPdfDocument::Error::None
                          ? pdfErrorText(m_doc.error())
                          : QStringLiteral("未能读出任何页面（PDF 可能为空或已损坏）。"));
        return false;
    }

    // 文档就绪后交给渲染器：此后渲染走后台线程，UI 不再同步等 render()。
    m_renderer->setDocument(&m_doc);
    m_nPageCount = m_doc.pageCount();
    m_nCurPage = 0;
    gotoPage();
    return true;
}

bool MainWindow::showPdfFile(const QString &sPath)
{
    clearContent();   // 同上：先复位，失败时不会残留旧页面
    if (m_doc.load(sPath) != QPdfDocument::Error::None || m_doc.pageCount() <= 0)
    {
        qWarning() << "[PluginPdf] 按路径加载 PDF 失败:" << sPath << "code =" << int(m_doc.error());
        showLoadError(m_doc.error() != QPdfDocument::Error::None
                          ? pdfErrorText(m_doc.error())
                          : QStringLiteral("未能读出任何页面（PDF 可能为空或已损坏）。"));
        return false;
    }
    m_renderer->setDocument(&m_doc);   // 同内存通道：交给后台渲染器
    m_nPageCount = m_doc.pageCount();
    m_nCurPage = 0;
    gotoPage();
    return true;
}

void MainWindow::on_actionFirstPage_triggered()
{
    if (m_nPageCount <= 0)
        return;
    // P2-10：导航入口一律把页码夹在 [0, pageCount-1]
    m_nCurPage = 0;
    gotoPage();
}

void MainWindow::on_actionPrePage_triggered()
{
    if(m_nPageCount <= 0)
        return;
    m_nCurPage = qBound(0, m_nCurPage - 1, m_nPageCount - 1);
    gotoPage();
}

void MainWindow::on_actionNextPage_triggered()
{
    if(m_nPageCount <= 0)
        return;
    m_nCurPage = qBound(0, m_nCurPage + 1, m_nPageCount - 1);
    gotoPage();
}

void MainWindow::on_actionLastPage_triggered()
{
    if(m_nPageCount <= 0)
        return;
    m_nCurPage = m_nPageCount - 1;
    gotoPage();
}

void MainWindow::on_actionZoomIn_triggered()
{
    // 原判断是 >300，从 300 还能再加到 305%，越过声明的上限；改为 >= 停在 300%
    if(m_nScale >= kMaxScale)
    {
        return;
    }
    // 手动缩放后退出「适合」模式：否则窗口一 resize 又会被重算回适合比例。
    m_zoomMode = ZoomMode::Manual;
    applyScale(m_nScale + 5);
}

void MainWindow::on_actionZoomOut_triggered()
{
    // 同理，原判断 <20 会让 20% 再减到 15%，越过声明的下限
    if(m_nScale <= kMinScale)
    {
        return;
    }
    m_zoomMode = ZoomMode::Manual;
    applyScale(m_nScale - 5);
}

// 把三个可勾选动作的勾选状态同步成当前缩放模式（三者互斥）：
//   * FitWidth / FitHeight  → 对应按钮按下
//   * Manual 且比例 == 100% → 「实际大小」按下（100% 就是实际大小）
//   * Manual 且比例 != 100% → 三个都不按（当前是手动缩放，不属于任何预设）
//
// 为什么状态要在这里统一回写，而不能只靠 QActionGroup 的自动勾选：
// 自动勾选只认"用户点了谁"，而「放大/缩小」把模式改回手动后必须三个都不按，
// 「实际大小」也要在比例恰好回到 100% 时才重新按下 —— 这两件事只能由状态推导。
//
// 写之前临时关掉 exclusive：Qt 的互斥组对**程序** setChecked(false) 的行为在
// 不同版本上并不一致，关掉再写可保证"三个都不按"一定生效，写完立即恢复互斥。
void MainWindow::syncZoomActions()
{
    if (!ui || !m_zoomGroup)
        return;

    const bool bWasExclusive = m_zoomGroup->isExclusive();
    if (bWasExclusive)
        m_zoomGroup->setExclusive(false);

    ui->actionFitWidth->setChecked(m_zoomMode == ZoomMode::FitWidth);
    ui->actionFitHeight->setChecked(m_zoomMode == ZoomMode::FitHeight);
    ui->actionActualSize->setChecked(m_zoomMode == ZoomMode::Manual && m_nScale == 100);

    if (bWasExclusive)
        m_zoomGroup->setExclusive(true);
}

// 应用新的缩放比例。缩放变了：目标像素尺寸随之改变，在途渲染的结果尺寸已过期，
// 必须作废；缓存里旧尺寸的图也用不上（拉伸会糊），按新尺寸淘汰掉以免白占预算。
void MainWindow::applyScale(int newScale)
{
    const int clamped = qBound(kMinFitScale, newScale, kMaxFitScale);
    if (clamped == m_nScale && m_nPageCount > 0)
    {
        // 比例没变（例如适合宽度算出的值与当前一致）：无需作废重渲染。
        return;
    }
    m_nScale = clamped;

    invalidateRenders();
    if (m_nPageCount > 0)
        m_cache.evictOtherSizes(targetSizeFor(m_nCurPage));
    syncZoomActions();
    updatePage();
}

// scrollArea 的 viewport 尺寸，即真正能用来显示页面的区域。
QSize MainWindow::viewportSize() const
{
    if (!ui || !ui->scrollArea)
        return QSize();
    QWidget *vp = ui->scrollArea->viewport();
    if (!vp)
        return QSize();
    return vp->size();
}

// 按当前缩放模式重算 m_nScale。
// 适合宽度/高度以「当前页」的页面尺寸为基准：同一份 PDF 各页尺寸可能不同，
// 换页后由 updatePage() 再次调用本函数，保证每页都铺满对应方向。
bool MainWindow::recomputeFitScale()
{
    if (m_zoomMode == ZoomMode::Manual)
        return false;
    if (m_nPageCount <= 0 || m_nCurPage < 0 || m_nCurPage >= m_nPageCount)
        return false;

    const QSizeF pt = m_doc.pagePointSize(m_nCurPage);
    if (pt.isEmpty())
        return false;

    const QSize vp = viewportSize();
    if (vp.isEmpty())
        return false;   // 视图还没布局好（构造初期），保持原比例等下次 resize

    // 预留边距，并扣掉可能出现的滚动条厚度：适合宽度后页面通常比视图高，
    // 纵向滚动条会占掉宽度，不预留会导致"铺满"后又出现横向滚动条。
    const int availW = vp.width()  - 2 * kFitMargin;
    const int availH = vp.height() - 2 * kFitMargin;
    if (availW <= 0 || availH <= 0)
        return false;

    const qreal base = (m_zoomMode == ZoomMode::FitWidth) ? pt.width() : pt.height();
    const qreal avail = (m_zoomMode == ZoomMode::FitWidth) ? qreal(availW) : qreal(availH);
    if (base <= 0.0 || avail <= 0.0)
        return false;

    // pagePointSize 单位是 point，100% 对应 1pt = 1px（沿用 targetSizeFor 的 72dpi 基准）。
    const int scale = qRound(avail / base * 100.0);
    const int clamped = qBound(kMinFitScale, scale, kMaxFitScale);
    if (clamped == m_nScale)
        return true;    // 比例未变，调用方无需重渲染

    m_nScale = clamped;
    invalidateRenders();
    if (m_nPageCount > 0)
        m_cache.evictOtherSizes(targetSizeFor(m_nCurPage));
    return true;
}

void MainWindow::on_actionFitWidth_triggered()
{
    if (m_nPageCount <= 0)
        return;
    m_zoomMode = ZoomMode::FitWidth;
    // 先同步勾选：recomputeFitScale() 可能返回 false（视图未布局好/页面尺寸无效），
    // 那种情况下不会走 updatePage()，按钮仍必须反映用户刚选的模式。
    syncZoomActions();
    if (recomputeFitScale())
    {
        syncZoomActions();
        updatePage();
    }
}

void MainWindow::on_actionFitHeight_triggered()
{
    if (m_nPageCount <= 0)
        return;
    m_zoomMode = ZoomMode::FitHeight;
    syncZoomActions();
    if (recomputeFitScale())
    {
        syncZoomActions();
        updatePage();
    }
}

void MainWindow::on_actionActualSize_triggered()
{
    if (m_nPageCount <= 0)
        return;
    // 实际大小 = 100%，并退出「适合」模式（否则 resize 会把它重算掉）。
    m_zoomMode = ZoomMode::Manual;
    syncZoomActions();   // 比例本来就是 100% 时 applyScale 会提前返回，这里先落状态
    applyScale(100);
    syncZoomActions();
}

void MainWindow::resizeEvent(QResizeEvent *event)
{
    QMainWindow::resizeEvent(event);
    // 只有「适合」模式才需要跟随窗口尺寸；手动缩放保持用户选定的比例。
    if (m_zoomMode == ZoomMode::Manual || m_nPageCount <= 0)
        return;
    if (recomputeFitScale())
        updatePage();
}

void MainWindow::gotoPage()
{
    getLineEditPageNum();
    // P2-10：页码在统一出口夹紧，任何导航路径（按钮 / 页码输入框 / 刷新）都不会越界
    clampPageIndex();
    updatePageActions();
    setLineEditPageNum();
    updatePage();
}

void MainWindow::clampPageIndex()
{
    if (m_nPageCount > 0)
        m_nCurPage = qBound(0, m_nCurPage, m_nPageCount - 1);
    else
        m_nCurPage = 0;
}

void MainWindow::updatePageActions()
{
    // P2-10：0 页（空文档/加载失败）时四个翻页动作全部禁用
    const bool bHasDoc = (m_nPageCount > 0);
    ui->actionFirstPage->setEnabled(bHasDoc);
    ui->actionPrePage->setEnabled(bHasDoc);
    ui->actionNextPage->setEnabled(bHasDoc);
    ui->actionLastPage->setEnabled(bHasDoc);
    // 缩放类动作同样依赖"有页面"：无文档时算不出任何比例
    ui->actionZoomIn->setEnabled(bHasDoc);
    ui->actionZoomOut->setEnabled(bHasDoc);
    ui->actionFitWidth->setEnabled(bHasDoc);
    ui->actionFitHeight->setEnabled(bHasDoc);
    ui->actionActualSize->setEnabled(bHasDoc);
    if (m_lePageNum)
        m_lePageNum->setEnabled(bHasDoc);
}

QPixmap MainWindow::makeErrorPlaceholder(const QSize &size, const QString &msg) const
{
    // 目标尺寸过小/无效时退回 A4@72dpi，保证提示文字可读
    QSize sz = size;
    if (sz.width() < 240 || sz.height() < 240)
        sz = QSize(595, 842);
    QPixmap pm(sz);
    pm.fill(QColor(255, 255, 255));
    QPainter painter(&pm);
    painter.setPen(QColor(176, 32, 32));
    QFont font = painter.font();
    font.setPointSizeF(qMax(10.0, qMin(sz.width(), sz.height()) / 30.0));
    painter.setFont(font);
    painter.drawText(pm.rect().adjusted(16, 16, -16, -16),
                     Qt::AlignCenter | Qt::TextWordWrap, msg);
    painter.end();
    return pm;
}

QPixmap MainWindow::makeLoadingPlaceholder(const QSize &size, int page) const
{
    // 与错误占位图区分：灰色文字 + "正在渲染"，用户不会误以为文件坏了。
    QSize sz = size;
    if (sz.width() < 240 || sz.height() < 240)
        sz = QSize(595, 842);
    QPixmap pm(sz);
    pm.fill(QColor(255, 255, 255));
    QPainter painter(&pm);
    painter.setPen(QColor(120, 128, 140));
    QFont font = painter.font();
    font.setPointSizeF(qMax(10.0, qMin(sz.width(), sz.height()) / 34.0));
    painter.setFont(font);
    painter.drawText(pm.rect().adjusted(16, 16, -16, -16),
                     Qt::AlignCenter | Qt::TextWordWrap,
                     tr("正在渲染第 %1 页…").arg(page + 1));
    painter.end();
    return pm;
}

// 把一页画面描上边框后上屏。
// 边框画在图像**内侧** 1px（drawRect(0,0,w-1,h-1) 配 1px 画笔正好落在首末像素行/列上），
// 图像尺寸不变 ⇒ 滚动范围、适合宽度/高度算出的比例、缓存键都不受影响。
// 注意必须在**上屏时**画，不能画进缓存里的 QImage：缓存是按尺寸复用的，
// 边框只是显示层的标记，不该污染原始渲染结果。
void MainWindow::setPagePixmap(const QPixmap &page)
{
    if (!m_lbContent)
        return;
    if (page.isNull())
    {
        m_lbContent->setPixmap(QPixmap());
        return;
    }

    QPixmap framed(page.size());
    framed.fill(Qt::white);
    QPainter painter(&framed);
    painter.drawPixmap(0, 0, page);
    painter.setPen(QPen(kPageFrameColor, 1));
    painter.drawRect(0, 0, framed.width() - 1, framed.height() - 1);
    painter.end();

    m_lbContent->setPixmap(framed);
}

// 状态栏：当前页的页面尺寸（pt / mm / 英寸）+ 实际显示像素 + 缩放比例与模式。
// 页面尺寸取自 QPdfDocument::pagePointSize()（单位 point，1/72 英寸），是文档自带的真值，
// 与当前缩放无关；显示像素才是缩放后的结果。两者并列，用户能直接核对"这页到底多大"。
void MainWindow::updatePageInfo()
{
    if (!ui || !ui->statusBar)
        return;

    if (m_nPageCount <= 0 || m_nCurPage < 0 || m_nCurPage >= m_nPageCount)
    {
        ui->statusBar->showMessage(tr("空文档"));
        return;
    }

    QString mode;
    switch (m_zoomMode)
    {
    case ZoomMode::FitWidth:  mode = tr("适合宽度"); break;
    case ZoomMode::FitHeight: mode = tr("适合高度"); break;
    case ZoomMode::Manual:    mode = tr("手动");     break;
    }

    QString msg = tr("第 %1 / %2 页").arg(m_nCurPage + 1).arg(m_nPageCount);

    const QSizeF pt = m_doc.pagePointSize(m_nCurPage);
    if (!pt.isEmpty())
    {
        // point -> mm / inch：1 inch = 72 pt = 25.4 mm
        const qreal mmW = pt.width()  * 25.4 / 72.0;
        const qreal mmH = pt.height() * 25.4 / 72.0;
        const qreal inW = pt.width()  / 72.0;
        const qreal inH = pt.height() / 72.0;
        msg += tr(" ｜ 页面尺寸 %1 × %2 pt（%3 × %4 mm，%5 × %6 英寸）")
                   .arg(QString::number(pt.width(),  'f', 1))
                   .arg(QString::number(pt.height(), 'f', 1))
                   .arg(QString::number(mmW, 'f', 0))
                   .arg(QString::number(mmH, 'f', 0))
                   .arg(QString::number(inW, 'f', 2))
                   .arg(QString::number(inH, 'f', 2));
    }

    const QSize px = targetSizeFor(m_nCurPage);
    if (!px.isEmpty())
        msg += tr(" ｜ 显示 %1 × %2 px").arg(px.width()).arg(px.height());

    msg += tr(" ｜ 缩放 %1%（%2）").arg(m_nScale).arg(mode);
    ui->statusBar->showMessage(msg);
}

// 当前缩放下某页的目标像素尺寸；pagePointSize 无效时返回空 QSize。
QSize MainWindow::targetSizeFor(int page) const
{
    if (page < 0 || page >= m_nPageCount)
        return QSize();
    // pagePointSize() 返回页面尺寸（单位 point，1/72 inch）。沿用原 QtPdfium
    // 的 72dpi 基准：100% 缩放时 A4 约为 595x842 像素，保持视觉尺寸不变。
    // 直接按目标分辨率渲染，比先渲染再缩放更清晰。
    const QSizeF pt = m_doc.pagePointSize(page);
    if (pt.isEmpty())
        return QSize();

    const qreal factor = qreal(m_nScale) / 100.0;
    QSize target(qMax(1, qRound(pt.width()  * factor)),
                 qMax(1, qRound(pt.height() * factor)));
    // 单页渲染尺寸上限：无上限时畸形页面声明会一次分配 ~1.1GB。
    if (target.width() > kMaxPdfRenderDim || target.height() > kMaxPdfRenderDim)
        target.scale(kMaxPdfRenderDim, kMaxPdfRenderDim, Qt::KeepAspectRatio);
    return target;
}

void MainWindow::invalidateRenders()
{
    // 递增 epoch：所有在途回调都会因 epoch 不匹配被丢弃。
    // 清空 pending 允许同一页按新尺寸重新提交（否则会被"已在途"去重挡掉）。
    ++m_renderEpoch;
    m_pending.clear();
    m_epochByRequest.clear();
}

void MainWindow::requestRender(int page)
{
    if (!m_renderer || page < 0 || page >= m_nPageCount)
        return;
    const QSize target = targetSizeFor(page);
    if (target.isEmpty())
        return;
    // 已在途：交给原来的请求，避免重复提交把线程池占满
    if (m_pending.contains(page))
        return;

    const quint64 reqId = m_renderer->requestPage(page, target);
    m_pending.insert(page, reqId);
    // 记下提交时的 epoch：回调时按 requestId 取出比对，不一致说明这期间发生过
    // 换文档/缩放/清屏。按 requestId 而非页码索引，避免跨文档同页码互相污染。
    m_epochByRequest.insert(reqId, m_renderEpoch);
}

void MainWindow::prefetchAround(int centerPage)
{
    // 先当前页（用户正在等），再由近及远：即使线程池只有 1 个线程，
    // 当前页也会最先完成。
    static const int kOrder[] = {0, 1, -1, 2, -2};
    for (int delta : kOrder)
    {
        if (delta > kPrefetchRadius || delta < -kPrefetchRadius)
            continue;
        const int page = centerPage + delta;
        if (page < 0 || page >= m_nPageCount)
            continue;
        const QSize target = targetSizeFor(page);
        if (target.isEmpty() || m_cache.contains(page, target))
            continue;   // 已缓存：不需要再渲染
        requestRender(page);
    }
}

void MainWindow::onPageRendered(int pageNumber, QSize imageSize, const QImage &image,
                                QPdfDocumentRenderOptions options, quint64 requestId)
{
    Q_UNUSED(options);

    // 渲染结果回来了，但它可能已经过期：
    //   * 换文档 / 缩放 / 清屏 → epoch 已变
    //   * 文档已关闭 → pageCount 归零
    // 这两种情况都必须丢弃，否则旧文档/旧尺寸的图会盖掉新画面。
    if (m_nPageCount <= 0 || pageNumber < 0 || pageNumber >= m_nPageCount)
        return;

    // 从 pending 移除：无论是否过期，这个请求都结束了。
    // **必须核对 requestId，不能按页码无条件 remove**：缩放/清屏走
    // invalidateRenders() 时会清空 pending，同一页随后按新尺寸重新提交并写入
    // pending[page] = 新 reqId；这时旧请求的过期回调到达，按页码 remove 就会把
    // 新请求的 pending 删掉 —— requestRender 的「已在途」去重失效，重复提交渲染。
    // （画面正确性仍由下面按 requestId 的 epoch 校验保护，这里修的是去重与冗余渲染。）
    if (m_pending.value(pageNumber) == requestId)
        m_pending.remove(pageNumber);

    // epoch 比对：请求提交时记下的 epoch 与当前不一致 → 这是在途的旧请求，丢弃。
    //
    // **必须按 requestId 索引，不能按页码**：换文档时两份 PDF 的同一页会互相污染 ——
    // A 的过期回调到达时按页码 take，会把 B 刚写入的 epoch 记录取走并"通过"校验，
    // 等 B 的真结果回来时记录已被消耗，take 返回默认值 0 被误判为过期，
    // 画面就永久停在占位图上（实测踩到：换文档后一直显示"正在渲染第 1 页…"）。
    // requestId 全局唯一且随信号回传，天然不会串。
    const quint64 reqEpoch = m_epochByRequest.take(requestId);
    if (reqEpoch != m_renderEpoch)
        return;

    if (image.isNull())
    {
        qWarning() << "[PluginPdf] 第" << (pageNumber + 1) << "页渲染失败（返回空图）";
        // 只有当前页的失败才画错误占位图；预取页失败静默（不打扰用户）
        if (pageNumber == m_nCurPage)
        {
            const QSize target = targetSizeFor(pageNumber);
            setPagePixmap(makeErrorPlaceholder(
                target, tr("第 %1 页渲染失败\n\n文档可能已损坏，或该页内容不受支持。")
                           .arg(pageNumber + 1)));
            updatePageInfo();
        }
        return;
    }

    // 尺寸与当前缩放不一致 → 说明这是缩放前的旧请求结果，丢弃。
    // （epoch 已在缩放时递增，这里再比一次尺寸是双保险）
    const QSize expected = targetSizeFor(pageNumber);
    if (expected != imageSize)
        return;

    // 写入缓存（预取页也进缓存，这是预取的意义所在）
    m_cache.insert(pageNumber, imageSize, image);

    // 只有当前页才更新界面；预取页只入缓存，等用户翻过去时直接命中
    if (pageNumber != m_nCurPage)
        return;

    setPagePixmap(QPixmap::fromImage(image));
    updatePageInfo();
}

void MainWindow::updatePage()
{
    // P2-10：空文档由 clearContent() 显示"空文档"占位，这里不再渲染
    if (m_nPageCount <= 0)
        return;

    // 页码越界时先夹紧并同步页码框，保证"显示的页码"和"渲染的页"一致
    if (m_nCurPage < 0 || m_nCurPage >= m_nPageCount)
    {
        clampPageIndex();
        setLineEditPageNum();
    }

    // 「适合宽度/高度」以当前页尺寸为基准：各页尺寸可能不同，翻页后需重算。
    // 放在夹紧之后，保证用的是真正要显示的那一页。
    recomputeFitScale();

    const QSize target = targetSizeFor(m_nCurPage);
    if (target.isEmpty())
    {
        qWarning() << "[PluginPdf] 第" << (m_nCurPage + 1) << "页尺寸无效，无法渲染";
        setPagePixmap(makeErrorPlaceholder(
            target, tr("第 %1 页渲染失败\n\n文档可能已损坏，或该页内容不受支持。")
                       .arg(m_nCurPage + 1)));
        updatePageInfo();
        return;
    }

    // 缓存命中：直接上屏，零渲染延迟（这是异步化之后"翻页变快"的来源）
    const QImage cached = m_cache.take(m_nCurPage, target);
    if (!cached.isNull())
    {
        setPagePixmap(QPixmap::fromImage(cached));
    }
    else
    {
        // 未命中：先上"正在渲染"占位图，保证页码与画面对应，
        // 渲染完成后由 onPageRendered 替换（见该函数末尾）。
        setPagePixmap(makeLoadingPlaceholder(target, m_nCurPage));
        requestRender(m_nCurPage);
    }

    // 无论当前页是否命中，都把邻近页排进队列：连续翻页时下一页基本命中。
    prefetchAround(m_nCurPage);

    // 页面尺寸/显示像素/缩放模式：每次换页或换比例后都要刷新
    updatePageInfo();
    // 翻页可能触发 recomputeFitScale() 改比例，勾选状态跟着走
    syncZoomActions();
}

void MainWindow::getLineEditPageNum()
{
    QString sPageNum = m_lePageNum->text();
    if(sPageNum.isEmpty())
        return;
    int nIndex = sPageNum.indexOf("/");
    if(nIndex != -1)
        return;
    // toInt() 失败会返回 0，直接减 1 会把当前页改成 -1（空文档下显示 0/0）。
    // 只接受合法的正整数页码，其余输入保持当前页不变。
    bool ok = false;
    const int typed = sPageNum.toInt(&ok);
    if (!ok || typed < 1)
        return;
    m_nCurPage = typed - 1;
    // 限制页码到有效范围
    if (m_nPageCount > 0)
    {
        if (m_nCurPage < 0) m_nCurPage = 0;
        if (m_nCurPage >= m_nPageCount) m_nCurPage = m_nPageCount - 1;
    }
}

void MainWindow::setLineEditPageNum()
{
    if (!m_lePageNum)
        return;
    // P2-10：0 页时显示"空文档"，不再出现 "1/0"
    if (m_nPageCount <= 0)
    {
        m_lePageNum->setText(tr("空文档"));
        return;
    }
    QString sLePageNum = QString("%1/%2").arg(QString::number(m_nCurPage + 1)).arg(QString::number(m_nPageCount));
    m_lePageNum->setText(sLePageNum);
}
