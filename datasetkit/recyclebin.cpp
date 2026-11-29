#include "recyclebin.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStorageInfo>

#ifdef Q_OS_WIN
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <shlobj.h>
#  include <shobjidl.h>
#endif

namespace datasetkit {

namespace {

#ifdef Q_OS_WIN

class ComApartment
{
public:
    ComApartment()
    {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED
                                                       | COINIT_DISABLE_OLE1DDE);
        m_initialized = SUCCEEDED(hr);
        m_usable = SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE;
    }
    ~ComApartment()
    {
        if (m_initialized)
            CoUninitialize();
    }
    bool usable() const { return m_usable; }

private:
    bool m_initialized = false;
    bool m_usable = false;
};

QString hresultText(HRESULT hr)
{
    wchar_t* buffer = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM
            | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, DWORD(hr), MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
    QString message;
    if (length && buffer)
        message = QString::fromWCharArray(buffer, int(length)).trimmed();
    if (buffer)
        LocalFree(buffer);
    if (message.isEmpty())
        message = QStringLiteral("HRESULT 0x%1").arg(quint32(hr), 8, 16, QLatin1Char('0'));
    return message;
}

/// Runs a prepared IFileOperation and reports whether anything was left behind.
bool performOperation(IFileOperation* operation, const QStringList& paths,
                      QString* error, bool* cancelled)
{
    const HRESULT performed = operation->PerformOperations();
    BOOL aborted = FALSE;
    operation->GetAnyOperationsAborted(&aborted);
    if (cancelled)
        *cancelled = aborted != FALSE;

    QStringList leftBehind;
    for (const QString& path : paths) {
        if (QFileInfo::exists(path))
            leftBehind.append(QDir::toNativeSeparators(path));
    }

    if (performed != S_OK || !leftBehind.isEmpty()) {
        if (error) {
            QString text = performed == S_OK
                               ? QStringLiteral("Some files were not removed")
                               : hresultText(performed);
            if (!leftBehind.isEmpty())
                text += QStringLiteral(": ") + leftBehind.join(QStringLiteral(", "));
            *error = text;
        }
        return false;
    }
    return true;
}

#endif // Q_OS_WIN

} // namespace

bool RecycleBin::isAvailableFor(const QString& path)
{
#ifdef Q_OS_WIN
    QStorageInfo storage(path);
    if (!storage.isValid() || !storage.isReady())
        return false;
    const QString root = storage.rootPath();
    if (root.isEmpty())
        return false;
    const UINT type = GetDriveTypeW(reinterpret_cast<LPCWSTR>(root.utf16()));
    if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE)
        return false;                       // network / optical / RAM disk: no bin
    if (!QFileInfo::exists(root + QStringLiteral("$Recycle.Bin")))
        return false;
    SHQUERYRBINFO info;
    info.cbSize = sizeof(info);
    return SHQueryRecycleBinW(reinterpret_cast<LPCWSTR>(root.utf16()), &info) == S_OK;
#else
    Q_UNUSED(path);
    return false;
#endif
}

TrashResult RecycleBin::trash(const QStringList& paths)
{
    TrashResult result;
#ifdef Q_OS_WIN
    QStringList existing;
    for (const QString& path : paths)
        if (QFileInfo::exists(path))
            existing.append(QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath()));
    if (existing.isEmpty()) {
        result.error = QStringLiteral("Nothing to remove");
        return result;
    }

    for (const QString& path : existing) {
        if (!isAvailableFor(path)) {
            result.recycleUnavailable = true;
            result.error = QStringLiteral("The recycle bin is not available for %1")
                               .arg(QDir::toNativeSeparators(QFileInfo(path).absolutePath()));
            return result;
        }
    }

    ComApartment com;
    if (!com.usable()) {
        result.error = QStringLiteral("COM could not be initialized");
        return result;
    }

    IFileOperation* operation = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL,
                                  IID_PPV_ARGS(&operation));
    if (FAILED(hr) || !operation) {
        result.error = hresultText(hr);
        return result;
    }

    // WANTNUKEWARNING + no NOCONFIRMATION: the shell may still ask before a
    // permanent delete. FOF_ALLOWUNDO is what actually sends the files to the bin.
    operation->SetOperationFlags(FOF_ALLOWUNDO | FOF_WANTNUKEWARNING
                                 | FOF_NOCONFIRMMKDIR);
    operation->SetOwnerWindow(nullptr);

    for (const QString& path : existing) {
        IShellItem* item = nullptr;
        hr = SHCreateItemFromParsingName(reinterpret_cast<LPCWSTR>(path.utf16()),
                                         nullptr, IID_PPV_ARGS(&item));
        if (FAILED(hr) || !item) {
            result.error = QStringLiteral("Cannot open %1: %2").arg(path, hresultText(hr));
            operation->Release();
            return result;
        }
        hr = operation->DeleteItem(item, nullptr);
        item->Release();
        if (FAILED(hr)) {
            result.error = QStringLiteral("Cannot queue %1: %2").arg(path, hresultText(hr));
            operation->Release();
            return result;
        }
    }

    bool cancelled = false;
    const bool ok = performOperation(operation, existing, &result.error, &cancelled);
    operation->Release();
    result.ok = ok;
    result.cancelled = cancelled;
    if (ok)
        result.trashed = existing;
    return result;
#else
    Q_UNUSED(paths);
    result.error = QStringLiteral("Not supported on this platform");
    return result;
#endif
}

TrashResult RecycleBin::deletePermanently(const QStringList& paths)
{
    TrashResult result;
    for (const QString& path : paths) {
        if (!QFileInfo::exists(path)) {
            result.error = QStringLiteral("Does not exist: %1")
                               .arg(QDir::toNativeSeparators(path));
            return result;
        }
    }
    for (const QString& path : paths) {
        if (!QFile::remove(path)) {
            result.error = QStringLiteral("Could not delete %1")
                               .arg(QDir::toNativeSeparators(path));
            return result;
        }
        if (QFileInfo::exists(path)) {
            result.error = QStringLiteral("Delete verification failed for %1")
                               .arg(QDir::toNativeSeparators(path));
            return result;
        }
        result.trashed.append(path);
    }
    result.ok = true;
    return result;
}

} // namespace datasetkit
