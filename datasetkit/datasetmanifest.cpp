#include "datasetmanifest.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>

namespace datasetkit {

QString manifestDirectory(const QString& root)
{
    const QString dir = QDir(root).absoluteFilePath(QStringLiteral(".dataset_forge"));
    QDir().mkpath(dir);
    return QDir::cleanPath(dir);
}

QString manifestTimestamp()
{
    return QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
}

bool writeManifest(const QString& root, const QString& operation,
                   const QJsonObject& body, QString* path, QString* error)
{
    QJsonObject document = body;
    document.insert(QStringLiteral("schema"), 1);
    document.insert(QStringLiteral("operation"), operation);
    document.insert(QStringLiteral("root"), QDir::toNativeSeparators(root));
    if (!document.contains(QStringLiteral("finished")))
        document.insert(QStringLiteral("finished"),
                        QDateTime::currentDateTime().toString(Qt::ISODate));

    const QString directory = manifestDirectory(root);
    QString fileName = QStringLiteral("%1-%2.json").arg(operation, manifestTimestamp());
    QString target = QDir(directory).absoluteFilePath(fileName);
    for (int attempt = 2; QFileInfo::exists(target) && attempt < 100; ++attempt) {
        fileName = QStringLiteral("%1-%2-%3.json")
                       .arg(operation, manifestTimestamp())
                       .arg(attempt);
        target = QDir(directory).absoluteFilePath(fileName);
    }

    QSaveFile file(target);
    if (!file.open(QIODevice::WriteOnly)) {
        if (error)
            *error = QStringLiteral("Cannot write manifest %1: %2")
                         .arg(QDir::toNativeSeparators(target), file.errorString());
        return false;
    }
    const QByteArray data = QJsonDocument(document).toJson(QJsonDocument::Indented);
    if (file.write(data) != data.size() || !file.commit()) {
        if (error)
            *error = QStringLiteral("Cannot commit manifest %1: %2")
                         .arg(QDir::toNativeSeparators(target), file.errorString());
        return false;
    }
    if (path)
        *path = target;
    return true;
}

} // namespace datasetkit
