#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QMainWindow>
#include <QActionGroup>
#include <QByteArray>
#include <QBuffer>
#include <QHash>
#include <QtPdf/QPdfDocument>
#include <QtPdf/QPdfPageRenderer>
#include <QLabel>
#include <QLineEdit>
#include <QPixmap>
#include <QResizeEvent>
#include <QSize>

#include "pdfpagecache.h"

namespace Ui {
class MainWindow;
}

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow();

    // 内存通道：返回 false 表示加载失败（原因见 lastError() 与内容区提示）
    bool showPdf(char *szBuf, qint64 nFileLen);
    // 大文件按路径加载，QPdfDocument 自行按需读取，避免全量内存副本（P1-2）
    bool showPdfFile(const QString &sPath);
    // 打开失败 / 0 字节时清空内容区并复位页码状态
    void clearContent();
    // 最近一次打开失败的中文原因（成功时为空）；供插件层 lastError() 回报给宿主
    QString lastError() const { return m_lastError; }
    // 新的打开尝试开始时清掉上一次原因（接口约定：插件不得回报陈旧原因）
    void clearLastError() { m_lastError.clear(); }

private slots:
    void on_actionFirstPage_triggered();

    void on_actionPrePage_triggered();

    void on_actionNextPage_triggered();

    void on_actionLastPage_triggered();

    void on_actionZoomIn_triggered();

    void on_actionZoomOut_triggered();

    void on_actionFitWidth_triggered();

    void on_actionFitHeight_triggered();

    void on_actionActualSize_triggered();

private slots:
    void gotoPage();
    // QPdfPageRenderer::pageRendered 的回调：只在 epoch 与尺寸都匹配时才落到界面/缓存
    void onPageRendered(int pageNumber, QSize imageSize, const QImage &image,
                        QPdfDocumentRenderOptions options, quint64 requestId);

protected:
    // 窗口尺寸变化时，FitWidth/FitHeight 需要按新的视图尺寸重算比例。
    void resizeEvent(QResizeEvent *event) override;

private:
    void updatePage();
    void getLineEditPageNum();
    void setLineEditPageNum();
    // 打开失败：把中文原因写进内容区（不能只 qWarning，否则用户只看到"空文档"）
    void showLoadError(const QString &msg);
    // P2-10：空文档状态 —— 翻页按钮按页数/当前页启用，页码显示不出现 "1/0"
    void updatePageActions();
    void clampPageIndex();
    // P2-10：渲染失败时给"当前页"一张错误占位图，避免残留上一页画面
    QPixmap makeErrorPlaceholder(const QSize &size, const QString &msg) const;
    // 缓存未命中时显示的"正在渲染"占位图（与错误占位图区分，避免用户以为文件坏了）
    QPixmap makeLoadingPlaceholder(const QSize &size, int page) const;

    // 把一页画面（真实渲染页 / 占位图）描上页面边框后上屏。
    // 边框画在图像内侧 1px，不改变图像尺寸，因此滚动范围与「适合宽度/高度」
    // 算出的比例都不受影响。白底 PDF 铺在白底视图里看不出页面边界，靠它标出页面范围。
    void setPagePixmap(const QPixmap &page);
    // 状态栏显示当前页的页面尺寸（pt / mm / 英寸）、实际显示像素尺寸、缩放比例与模式。
    // 用户「看不出这页到底多大」时，这里给出可核对的数字。
    void updatePageInfo();

    // 视图可用区域（scrollArea 的 viewport 尺寸）。取不到时返回空 QSize。
    QSize viewportSize() const;
    // 按当前缩放模式把 m_nScale 重新算出来（FitWidth/FitHeight 依赖视图尺寸与页面尺寸）。
    // 返回 false 表示算不出（无文档/页面尺寸无效/视图尺寸不可用），此时保持原比例。
    bool recomputeFitScale();
    // 应用新的缩放比例：作废在途渲染、淘汰旧尺寸缓存、刷新当前页。
    void applyScale(int newScale);
    // 把「适合宽度 / 适合高度 / 实际大小」三个可勾选动作的勾选状态同步成当前缩放模式。
    // 三者互斥（QActionGroup exclusive）：任何时刻最多一个按下；
    // 手动放大/缩小到非 100% 时三个都不按（"当前不是任何一个预设模式"）。
    void syncZoomActions();

    // 当前缩放下的目标像素尺寸；pagePointSize 无效时返回空 QSize
    QSize targetSizeFor(int page) const;
    // 提交一页异步渲染（内部做去重：已在途的页不重复提交）
    void requestRender(int page);
    // 预取当前页 ±kPrefetchRadius 页；跳过已缓存与已在途的
    void prefetchAround(int centerPage);
    // 让所有在途渲染结果失效（换文档/缩放变化/关闭时调用）
    void invalidateRenders();
    // 等后台渲染线程收手后再关文档，避免渲染线程访问已关闭的 m_doc
    void shutdownRenderer();

private:
    // 声明顺序重要：QBuffer 在 QPdfDocument 之前构造、之后析构，
    // 保证 m_doc.close() 时其 QIODevice 仍然有效。
    QBuffer        m_pdfBuf;    // 持有 PDF 数据副本，避免主程序释放原缓冲后 use-after-free
    QPdfDocument   m_doc;
    // 异步渲染器：官方 QPdfPageRenderer（MultiThreaded 自带线程池），
    // 比手写 QThread + 同步 render() 更安全（PDFium 的并发访问由 Qt 内部串行化）。
    QPdfPageRenderer *m_renderer;
    // LRU 页面缓存（按字节预算，避免高缩放下单页撑爆内存）
    PdfPageCache   m_cache;
    // 在途请求：page -> requestId。用于去重（同一页不重复提交）。
    QHash<int, quint64> m_pending;
    // 在途请求的 epoch：requestId -> 提交时的 epoch。回调时按 requestId 取出比对。
    // **按 requestId 而非页码索引**：换文档时两份 PDF 的同页码会互相污染 epoch 记录，
    // 导致新文档的真结果被误判为过期（实测踩过）。
    QHash<quint64, quint64> m_epochByRequest;
    // 每次「换文档 / 缩放 / 清空」递增；回调里比对，不匹配说明结果已过期
    quint64        m_renderEpoch;

    int            m_nPageCount;
    int            m_nCurPage;
    int            m_nScale;
    // 缩放模式：Manual 用 m_nScale；FitWidth/FitHeight 下 m_nScale 由视图尺寸算出，
    // 窗口 resize 时需要重算（见 resizeEvent）。
    enum class ZoomMode { Manual, FitWidth, FitHeight };
    ZoomMode       m_zoomMode;
    // 「适合宽度 / 适合高度 / 实际大小」的互斥组（exclusive）：
    // 用户点已按下的那个不会把它弹起来（否则会出现"三个都没按"的中间态）。
    QActionGroup  *m_zoomGroup;
    QLabel        *m_lbContent;
    QLineEdit     *m_lePageNum;
    QString        m_lastError;   // 最近一次打开失败的原因（中文）

    Ui::MainWindow *ui;
};

#endif // MAINWINDOW_H
