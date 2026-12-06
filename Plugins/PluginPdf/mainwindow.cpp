#include "mainwindow.h"
#include "ui_mainwindow.h"
#include <QDebug>
#include <QImage>
#include <QPixmap>
#include <QPainter>
#include <QColor>
#include <QFont>

namespace {
// 缓存预算：128 MB。按字节而非页数——300% 缩放下 A4 单页约 18 MB，
// 4096 上限时单页 64 MB，按页数定上限会在高缩放下失控。
constexpr qint64 kCacheBudgetBytes = 128LL * 1024 * 1024;
// 预取半径：翻到第 N 页时预渲染 N±2。连续翻页时下一页基本命中。
constexpr int kPrefetchRadius = 2;
// 单页渲染尺寸上限。433 字节的 PDF 也能声明 12000x12000pt，
// 无上限会一次分配 ~1.1GB。
constexpr int kMaxPdfRenderDim = 4096;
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

    // 异步渲染器：官方 QPdfPageRenderer，MultiThreaded 模式自带线程池。
    // 为什么不用手写 QThread + m_doc.render()：PDFium 的文档对象不支持多线程并发访问，
    // 手写方案要么加锁串行化（等于没异步），要么在文档关闭时与渲染线程竞态。
    // QPdfPageRenderer 内部已处理这些，且提供 requestId 便于丢弃过期结果。
    m_renderer = new QPdfPageRenderer(this);
    m_renderer->setRenderMode(QPdfPageRenderer::RenderMode::MultiThreaded);
    connect(m_renderer, &QPdfPageRenderer::pageRendered,
            this, &MainWindow::onPageRendered);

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
    // P2-10：0 页时给出明确的"空文档"文案，并禁用翻页动作；
    // 页码框同样显示"空文档"，避免出现 "1/0" 这种无意义的页码。
    if (m_lbContent) m_lbContent->setText(tr("空文档"));
    updatePageActions();
    setLineEditPageNum();
}

// 打开失败：清掉旧画面并把中文原因留在内容区（插件层 lastError() 同时回报宿主）
void MainWindow::showLoadError(const QString &msg)
{
    m_lastError = msg;
    if (!m_lbContent) return;
    m_lbContent->setPixmap(QPixmap());   // QLabel 的 pixmap 与 text 互斥，先清图再写字
    m_lbContent->setText(msg);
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
    if(m_nScale >= 300)
    {
        return;
    }
    m_nScale += 5;

    // 缩放变了：目标像素尺寸随之改变，在途渲染的结果尺寸已过期，必须作废；
    // 缓存里旧尺寸的图也用不上（拉伸会糊），按新尺寸淘汰掉以免白占预算。
    invalidateRenders();
    if (m_nPageCount > 0)
        m_cache.evictOtherSizes(targetSizeFor(m_nCurPage));
    updatePage();
}

void MainWindow::on_actionZoomOut_triggered()
{
    // 同理，原判断 <20 会让 20% 再减到 15%，越过声明的下限
    if(m_nScale <= 20)
    {
        return;
    }
    m_nScale -= 5;

    invalidateRenders();
    if (m_nPageCount > 0)
        m_cache.evictOtherSizes(targetSizeFor(m_nCurPage));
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

    // 从 pending 移除：无论是否过期，这个请求都结束了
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
            m_lbContent->setPixmap(makeErrorPlaceholder(
                target, tr("第 %1 页渲染失败\n\n文档可能已损坏，或该页内容不受支持。")
                           .arg(pageNumber + 1)));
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

    m_lbContent->setPixmap(QPixmap::fromImage(image));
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

    const QSize target = targetSizeFor(m_nCurPage);
    if (target.isEmpty())
    {
        qWarning() << "[PluginPdf] 第" << (m_nCurPage + 1) << "页尺寸无效，无法渲染";
        m_lbContent->setPixmap(makeErrorPlaceholder(
            target, tr("第 %1 页渲染失败\n\n文档可能已损坏，或该页内容不受支持。")
                       .arg(m_nCurPage + 1)));
        return;
    }

    // 缓存命中：直接上屏，零渲染延迟（这是异步化之后"翻页变快"的来源）
    const QImage cached = m_cache.take(m_nCurPage, target);
    if (!cached.isNull())
    {
        m_lbContent->setPixmap(QPixmap::fromImage(cached));
    }
    else
    {
        // 未命中：先上"正在渲染"占位图，保证页码与画面对应，
        // 渲染完成后由 onPageRendered 替换（见该函数末尾）。
        m_lbContent->setPixmap(makeLoadingPlaceholder(target, m_nCurPage));
        requestRender(m_nCurPage);
    }

    // 无论当前页是否命中，都把邻近页排进队列：连续翻页时下一页基本命中。
    prefetchAround(m_nCurPage);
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
