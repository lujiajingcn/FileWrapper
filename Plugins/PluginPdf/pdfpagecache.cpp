#include "pdfpagecache.h"

PdfPageCache::PdfPageCache(qint64 maxBytes)
    : m_maxBytes(maxBytes > 0 ? maxBytes : 128LL * 1024 * 1024)
{
}

quint64 PdfPageCache::makeKey(int page, const QSize &size)
{
    // 页码占高 32 位；尺寸宽高各 16 位。kMaxPdfRenderDim=4096 < 65536，不会溢出。
    // 页码用 quint32 存储，负数（不应出现）会被折叠成大数但仍唯一。
    const quint64 p = static_cast<quint32>(page);
    const quint64 w = static_cast<quint64>(qBound(0, size.width(),  0xFFFF));
    const quint64 h = static_cast<quint64>(qBound(0, size.height(), 0xFFFF));
    return (p << 32) | (w << 16) | h;
}

qint64 PdfPageCache::imageBytes(const QImage &image)
{
    if (image.isNull())
        return 0;
    // sizeInBytes() 反映真实占用（含可能的 padding）；失败时兜底按 4 字节/像素估算。
    const qint64 n = image.sizeInBytes();
    if (n > 0)
        return n;
    return static_cast<qint64>(image.width()) * image.height() * 4;
}

QImage PdfPageCache::take(int page, const QSize &size)
{
    const quint64 key = makeKey(page, size);
    auto it = m_entries.find(key);
    if (it == m_entries.end())
        return QImage();

    // 命中：移到 LRU 队尾（最近使用）
    m_lruOrder.removeAll(key);
    m_lruOrder.append(key);
    return it->image;
}

bool PdfPageCache::contains(int page, const QSize &size) const
{
    return m_entries.contains(makeKey(page, size));
}

void PdfPageCache::insert(int page, const QSize &size, const QImage &image)
{
    if (image.isNull())
        return;

    const quint64 key = makeKey(page, size);
    const qint64 bytes = imageBytes(image);

    // 覆盖旧条目：先减掉旧字节数
    auto it = m_entries.find(key);
    if (it != m_entries.end())
    {
        m_usedBytes -= it->bytes;
        m_lruOrder.removeAll(key);
        m_entries.erase(it);
    }

    // 单页本身就超预算：不缓存（否则会挤掉所有其它页，且下次仍要重新渲染）
    if (bytes > m_maxBytes)
        return;

    m_entries.insert(key, Entry{image, bytes});
    m_usedBytes += bytes;
    m_lruOrder.append(key);

    evictToFit();
}

void PdfPageCache::evictToFit()
{
    // 从 LRU 队首（最久未用）开始淘汰，直到不超预算。
    while (m_usedBytes > m_maxBytes && !m_lruOrder.isEmpty())
    {
        const quint64 victim = m_lruOrder.takeFirst();
        auto it = m_entries.find(victim);
        if (it != m_entries.end())
        {
            m_usedBytes -= it->bytes;
            m_entries.erase(it);
        }
    }
    if (m_usedBytes < 0)
        m_usedBytes = 0;   // 防御：理论上不会为负
}

int PdfPageCache::evictOtherSizes(const QSize &size)
{
    int removed = 0;
    // 从后往前遍历：removeAt 后索引不失效
    for (int i = m_lruOrder.size() - 1; i >= 0; --i)
    {
        const quint64 key = m_lruOrder.at(i);
        // 还原 key 里的宽高：低 32 位是 w<<16|h
        const int w = static_cast<int>((key >> 16) & 0xFFFF);
        const int h = static_cast<int>(key & 0xFFFF);
        if (w == size.width() && h == size.height())
            continue;

        auto it = m_entries.find(key);
        if (it != m_entries.end())
        {
            m_usedBytes -= it->bytes;
            m_entries.erase(it);
        }
        m_lruOrder.removeAt(i);
        ++removed;
    }
    if (m_usedBytes < 0)
        m_usedBytes = 0;
    return removed;
}

void PdfPageCache::clear()
{
    m_entries.clear();
    m_lruOrder.clear();
    m_usedBytes = 0;
}
