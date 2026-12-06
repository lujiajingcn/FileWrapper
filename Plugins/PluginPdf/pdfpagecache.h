#ifndef PDFPAGECACHE_H
#define PDFPAGECACHE_H

#include <QHash>
#include <QImage>
#include <QList>
#include <QSize>

// ============================================================================
// PdfPageCache —— 按「页码 + 目标尺寸」索引的 LRU 页面缓存（字节预算）
//
// **为什么按字节而不是按页数**：单页像素尺寸随缩放变化很大。100% 缩放下 A4 约
// 595x842x4 ≈ 2 MB，300% 缩放可达 1785x2526x4 ≈ 18 MB，4096 上限时单页 64 MB。
// 按「最多 12 页」这类页数上限，300% 缩放能吃掉 200+ MB，而 100% 缩放又浪费配额。
// 按字节预算才能在两种缩放下都有合理行为。
//
// **为什么 key 要带尺寸**：缩放变化后同一页的像素尺寸不同，旧尺寸的图不能当命中
// 用（拉伸会糊）。带尺寸的 key 让缩放后自然失效，不需要额外的「清空全部」逻辑。
//
// 淘汰策略：LRU（最近最少使用）。命中时把 key 移到队尾；超预算时从队首淘汰。
// ============================================================================
class PdfPageCache
{
public:
    explicit PdfPageCache(qint64 maxBytes = 128LL * 1024 * 1024);

    // 取页；命中返回图像副本（QImage 隐式共享，拷贝成本可忽略），未命中返回空图。
    // 命中会把该 key 移到 LRU 队尾。
    QImage take(int page, const QSize &size);

    // 写入页。同一 key 重复写入会覆盖并重新计费。
    void insert(int page, const QSize &size, const QImage &image);

    // 是否已缓存该页（不改变 LRU 顺序）
    bool contains(int page, const QSize &size) const;

    // 当前占用字节数
    qint64 usedBytes() const { return m_usedBytes; }
    qint64 maxBytes() const { return m_maxBytes; }
    int    count() const { return m_entries.size(); }

    // 清空（换文档 / 关闭时调用）
    void clear();

    // 丢弃所有「尺寸不等于 size」的条目：缩放变化后调用，避免旧尺寸图占着预算。
    // 返回被丢弃的条目数。
    int evictOtherSizes(const QSize &size);

private:
    struct Entry
    {
        QImage image;
        qint64 bytes = 0;
    };

    // key 用 (page << 32 | size 编码) 避免自定义 qHash；尺寸用宽高各 16 位。
    // 尺寸上限 kMaxPdfRenderDim=4096 < 65536，不会溢出。
    static quint64 makeKey(int page, const QSize &size);
    // 估算 QImage 占用的字节数（宽*高*每像素字节，兜底用 QImage::sizeInBytes）
    static qint64 imageBytes(const QImage &image);

    void evictToFit();

    qint64                    m_maxBytes;
    qint64                    m_usedBytes = 0;
    QHash<quint64, Entry>     m_entries;
    QList<quint64>            m_lruOrder;   // 队首=最久未用，队尾=最近使用
};

#endif // PDFPAGECACHE_H
