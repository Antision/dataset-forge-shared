#include "datasettypes.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>

namespace datasetkit {

const QStringList& imageExtensions()
{
    static const QStringList list = {
        QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("jpe"),
        QStringLiteral("jfif"), QStringLiteral("jif"), QStringLiteral("jfi"),
        QStringLiteral("png"), QStringLiteral("webp"), QStringLiteral("bmp"),
        QStringLiteral("gif"), QStringLiteral("tif"), QStringLiteral("tiff"),
        QStringLiteral("avif"), QStringLiteral("heic"), QStringLiteral("heif")
    };
    return list;
}

bool isNonStandardJpegExtension(const QString& suffix)
{
    static const QStringList list = {
        QStringLiteral("jpe"), QStringLiteral("jfif"),
        QStringLiteral("jif"), QStringLiteral("jfi")
    };
    QString s = suffix;
    if (s.startsWith(QLatin1Char('.')))
        s.remove(0, 1);
    return list.contains(s, Qt::CaseInsensitive);
}

bool isImageExtension(const QString& suffixOrName)
{
    QString s = suffixOrName;
    if (s.startsWith(QLatin1Char('.')))
        s.remove(0, 1);
    return imageExtensions().contains(s, Qt::CaseInsensitive);
}

bool isCaptionExtension(const QString& suffixOrName)
{
    QString s = suffixOrName;
    if (s.startsWith(QLatin1Char('.')))
        s.remove(0, 1);
    if (s.contains(QLatin1Char('.')))
        s = s.mid(s.lastIndexOf(QLatin1Char('.')) + 1);
    return s.compare(QStringLiteral("txt"), Qt::CaseInsensitive) == 0;
}

QString readTextPrefix(const QString& path, int maxChars)
{
    if (maxChars <= 0)
        return QString();
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return QString();
    // Four bytes per character is the UTF-8 worst case; the extra slack keeps a
    // multi-byte character at the cut from being half-decoded.
    const QByteArray bytes = file.read(qint64(maxChars) * 4 + 16);
    QString text = QString::fromUtf8(bytes);
    if (text.size() > maxChars)
        text.truncate(maxChars);
    return text;
}

bool hasJpegHeader(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const QByteArray head = file.read(3);
    return head.size() == 3
           && uchar(head[0]) == 0xff && uchar(head[1]) == 0xd8 && uchar(head[2]) == 0xff;
}

QString captionPathFor(const QString& imagePath)
{
    const QFileInfo info(imagePath);
    return info.absolutePath() + QLatin1Char('/') + info.completeBaseName()
           + QStringLiteral(".txt");
}

QString stemKeyOf(const QString& fileNameOrPath)
{
    return QFileInfo(fileNameOrPath).completeBaseName().toCaseFolded();
}

QString folderKeyOf(const QString& relativeFolder)
{
    return QDir::cleanPath(relativeFolder.isEmpty() ? QStringLiteral(".")
                                                    : relativeFolder)
        .toCaseFolded();
}

QString normalizedPath(const QString& path)
{
    return QDir::cleanPath(QDir::fromNativeSeparators(path));
}

bool isCaseOnlyRename(const QString& source, const QString& target)
{
    const QString a = normalizedPath(source);
    const QString b = normalizedPath(target);
    if (a == b)
        return false;
    if (a.compare(b, Qt::CaseInsensitive) != 0)
        return false;
    return QFileInfo(a).absolutePath().compare(QFileInfo(b).absolutePath(),
                                               Qt::CaseInsensitive) == 0;
}

bool fileExistsExact(const QString& path)
{
    const QFileInfo info(path);
    if (!info.exists())
        return false;
    const QStringList names =
        QDir(info.absolutePath()).entryList(QDir::Files | QDir::NoDotAndDotDot);
    return names.contains(info.fileName(), Qt::CaseSensitive);
}

QString suffixOf(const QString& fileName)
{
    const QFileInfo info(fileName);
    QString suffix = info.suffix();
    if (suffix.isEmpty()) {
        // "IMG_0001." — Windows itself refuses to create a trailing dot, but a
        // path coming from another system can still carry one.
        return QString();
    }
    return suffix.toLower();
}

} // namespace datasetkit
