#include "fonts.h"

#include <QFontDatabase>
#include <QStringList>

const QString& appFontFamily()
{
    static const QString family = [] {
        // Ubuntu three characters (Light/Regular/Bold) are registered together and merged into "Ubuntu" family:
        // The main font weight is Light. Where bold is required, the true Bold can be hit instead of synthetic bold.
        // Common first (the shared copy); the old per-program prefixes stay as
        // fallbacks for a program still bundling its own copy.
        static const char* const kPrefixes[] = {":/common/fonts/", ":/res/fonts/", ":/fonts/"};
        for (const char* prefix : kPrefixes) {
            int loaded = 0;
            for (const char* file : {"Ubuntu-Light.ttf", "Ubuntu-Regular.ttf", "Ubuntu-Bold.ttf"})
                if (QFontDatabase::addApplicationFont(QString::fromLatin1(prefix) + QLatin1String(file)) >= 0)
                    ++loaded;
            if (loaded == 3)
                return QStringLiteral("Ubuntu");
        }
        return QStringLiteral("Segoe UI");
    }();
    return family;
}
