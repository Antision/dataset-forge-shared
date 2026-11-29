#include "revealfile.h"

#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QUrl>

#ifdef Q_OS_WIN
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <objbase.h>
#  include <shlobj.h>
#endif

namespace commonui {

void revealInExplorer(const QString& path)
{
    if (path.isEmpty())
        return;
    const QFileInfo info(QDir::cleanPath(QDir::fromNativeSeparators(path)));

#ifdef Q_OS_WIN
    if (info.exists()) {
        const HRESULT hrInit =
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        const bool weInitialized = SUCCEEDED(hrInit);
        if (SUCCEEDED(hrInit) || hrInit == RPC_E_CHANGED_MODE) {
            bool ok = false;
            const std::wstring native =
                QDir::toNativeSeparators(info.absoluteFilePath()).toStdWString();
            PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(native.c_str());
            if (pidl) {
                ok = SUCCEEDED(SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0));
                ILFree(pidl);
            }
            if (weInitialized)
                CoUninitialize();
            if (ok)
                return;
        }
    }
#endif

    // Fallback: open the containing folder. QDesktopServices goes through
    // ShellExecute, so spaces and CJK names are fine; a folder that is gone
    // means there is nothing left to show.
    const QString folder = info.isDir() ? info.absolutePath() : info.absolutePath();
    if (QFileInfo::exists(folder))
        QDesktopServices::openUrl(QUrl::fromLocalFile(folder));
}

} // namespace commonui
