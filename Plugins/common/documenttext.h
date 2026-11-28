#ifndef DOCUMENTTEXT_H
#define DOCUMENTTEXT_H

// 文档预览插件（Word / RTF / Sheet / Slides）共用的纯文本/数字辅助函数。
// 这些函数原先在四个文件里逐字复制；收敛到 common 避免口径漂移。
// 放在具名 namespace，各插件在自己的匿名 namespace 里 using 需要的符号，
// 调用点保持不变。

#include <QChar>
#include <QString>

namespace DocText {

// HTML 文本转义（& < >）
inline QString esc(const QString &s)
{
    QString r;
    r.reserve(s.size() + 16);
    for (const QChar ch : s)
    {
        switch (ch.unicode())
        {
        case '&': r += QLatin1String("&amp;"); break;
        case '<': r += QLatin1String("&lt;");  break;
        case '>': r += QLatin1String("&gt;");  break;
        default:  r += ch;                     break;
        }
    }
    return r;
}

// HTML 属性值转义：在 esc 基础上额外转义引号（拼进 style="..." 的字体名等）
inline QString escAttr(const QString &s)
{
    QString r = esc(s);
    r.replace(QLatin1Char('"'), QLatin1String("&quot;"));
    r.replace(QLatin1Char('\''), QLatin1String("&#39;"));
    return r;
}

// 数字 -> 去掉多余小数位的字符串（用于 CSS）
inline QString fmtNum(double v)
{
    QString s = QString::number(v, 'f', 2);
    while (s.endsWith(QLatin1Char('0'))) s.chop(1);
    if (s.endsWith(QLatin1Char('.')))     s.chop(1);
    return s;
}

// 字体名只保留安全字符，避免内容里的怪字符破坏 style 属性
inline QString sanitizeFontFamily(const QString &f)
{
    QString r;
    const QString t = f.trimmed();
    for (const QChar ch : t)
    {
        if (ch.isLetterOrNumber() || ch == QLatin1Char(' ') || ch == QLatin1Char('-')
            || ch == QLatin1Char('_') || ch.isMark() || ch.unicode() > 0x2000)
            r += ch;
    }
    return r.trimmed();
}

// Qt 6.9.3 的富文本导入器只认 px 的 margin-* / text-indent：输出统一按 px（1pt = 96/72 px）
constexpr double kPtToPx = 96.0 / 72.0;

} // namespace DocText

#endif // DOCUMENTTEXT_H
