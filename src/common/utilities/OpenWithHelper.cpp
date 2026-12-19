#include "OpenWithHelper.h"

#include <QApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QInputDialog>
#include <QLoggingCategory>
#include <QMessageBox>
#include <QStringList>
#include <QTemporaryFile>
#include <QTimer>
#include <algorithm>
#include <vector>

#if defined(Q_OS_WIN)
    #include <windows.h>
    #include <shlobj.h>
#elif defined(Q_OS_MACOS)
    #import <AppKit/AppKit.h>
#elif defined(Q_OS_LINUX)
    #include <QDirIterator>
    #include <QMimeDatabase>
    #include <QProcess>
    #include <QSettings>
    #include <QStandardPaths>
#endif

namespace {

Q_LOGGING_CATEGORY(lcOpenWith, "app.openwith")

struct TrackedTempFile {
    QString path;
    QDateTime initialModified;
    qint64 initialSize = -1;

    static TrackedTempFile fromPath(const QString &filePath) {
        QFileInfo info(filePath);
        return {filePath, info.lastModified(), info.size()};
    }

    bool wasModifiedExternally() const {
        QFileInfo info(path);
        if (!info.exists()) {
            return false;
        }
        return info.lastModified() != initialModified || info.size() != initialSize;
    }
};

#if defined(Q_OS_WIN)

bool isFileOpenByOtherApp(const QString& filePath) {
    HANDLE h = CreateFileW(
        reinterpret_cast<LPCWSTR>(filePath.utf16()),
        GENERIC_READ,
        0, // Exclusive access: fails with ERROR_SHARING_VIOLATION if any handle is open
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);

    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return false;
    }

    return GetLastError() == ERROR_SHARING_VIOLATION;
}

class WinTempFileReaper {
public:
    static WinTempFileReaper& instance() {
        static WinTempFileReaper reaper;
        return reaper;
    }

    void track(const QString& filePath) {
        const auto alreadyTracked = std::any_of(m_files.begin(), m_files.end(),
            [&filePath](const TrackedTempFile& f) { return f.path == filePath; });
        if (alreadyTracked) {
            return;
        }

        m_files.push_back(TrackedTempFile::fromPath(filePath));
        qCDebug(lcOpenWith) << "Tracking temp file (" << m_files.size() << "active):" << filePath;

        if (!m_timer.isActive()) {
            QMetaObject::invokeMethod(&m_timer, "start", Qt::QueuedConnection);
        }
    }

    void sweep() {
        m_files.erase(
            std::remove_if(m_files.begin(), m_files.end(), [](const TrackedTempFile& entry) {
                if (!QFileInfo::exists(entry.path)) {
                    qCDebug(lcOpenWith) << "Temp file already removed externally:" << entry.path;
                    return true;
                }

                // 1. Check if still open by external app
                if (isFileOpenByOtherApp(entry.path)) {
                    qCDebug(lcOpenWith) << "Temp file still open in external app, will retry:" << entry.path;
                    return false;
                }

                // 2. Check if modified after external app closed it
                if (entry.wasModifiedExternally()) {
                    qCInfo(lcOpenWith) << "Abandoning deletion of modified temp file:" << entry.path;
                    return true;
                }

                // 3. Delete if closed and unmodified
                if (DeleteFileW(reinterpret_cast<LPCWSTR>(entry.path.utf16())) != 0) {
                    qCDebug(lcOpenWith) << "Deleted unmodified temp file:" << entry.path;
                    return true;
                }

                const DWORD err = GetLastError();
                qCWarning(lcOpenWith) << "Failed to delete closed temp file:" << entry.path << "Win32 error:" << err;
                return false;
                }),
            m_files.end());

        if (m_files.empty() && m_timer.isActive()) {
            m_timer.stop();
        }
    }

private:
    WinTempFileReaper() {
        m_timer.setInterval(15000);
        QObject::connect(&m_timer, &QTimer::timeout, [this]() { sweep(); });
        qAddPostRoutine([]() {
            qCDebug(lcOpenWith) << "Running final temp file sweep on exit";
            WinTempFileReaper::instance().sweep();
            });
    }

    QTimer m_timer;
    std::vector<TrackedTempFile> m_files;
};

#else // macOS & Linux (POSIX)

std::vector<TrackedTempFile> &posixTrackedFiles() {
    static std::vector<TrackedTempFile> files;
    return files;
}

void cleanupPosixFilesOnExit() {
    qCDebug(lcOpenWith) << "Cleaning up" << posixTrackedFiles().size() << "tracked temp file(s) on exit";
    for (const TrackedTempFile &entry : posixTrackedFiles()) {
        if (!QFileInfo::exists(entry.path)) {
            qCDebug(lcOpenWith) << "Temp file already removed externally:" << entry.path;
            continue;
        }
        if (entry.wasModifiedExternally()) {
            qCInfo(lcOpenWith) << "Abandoning deletion of modified temp file:" << entry.path;
            continue;
        }
        if (QFile::remove(entry.path)) {
            qCDebug(lcOpenWith) << "Deleted unmodified temp file:" << entry.path;
        } else {
            qCWarning(lcOpenWith) << "Failed to delete temp file on exit:" << entry.path;
        }
    }
    posixTrackedFiles().clear();
}

#endif

#if defined(Q_OS_MACOS) || defined(Q_OS_LINUX)
struct AppEntry {
    QString name;
    QString idOrExec;
};
#endif

#if defined(Q_OS_MACOS)
QList<AppEntry> macCandidates(const QString &filePath) {
    QList<AppEntry> list;
    @autoreleasepool {
        NSURL *fileUrl = [NSURL fileURLWithPath:filePath.toNSString()];
        NSArray<NSURL *> *urls = [[NSWorkspace sharedWorkspace] URLsForApplicationsToOpenURL:fileUrl];
        for (NSURL *appUrl in urls) {
            NSString *name = [[NSFileManager defaultManager] displayNameAtPath:appUrl.path];
            list.append({QString::fromNSString(name), QString::fromNSString(appUrl.path)});
        }
    }
    return list;
}
#elif defined(Q_OS_LINUX)
QList<AppEntry> linuxCandidates(const QString &filePath) {
    QList<AppEntry> results;
    const QString mime = QMimeDatabase().mimeTypeForFile(filePath).name();

    for (const QString &dir : QStandardPaths::standardLocations(QStandardPaths::ApplicationsLocation)) {
        QDirIterator it(dir, {"*.desktop"}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString desktopPath = it.next();
            QSettings desktop(desktopPath, QSettings::IniFormat);
            desktop.beginGroup(QStringLiteral("Desktop Entry"));

            if (desktop.value(QStringLiteral("NoDisplay")).toBool() ||
                desktop.value(QStringLiteral("Hidden")).toBool()) {
                continue;
            }

            const QStringList mimes = desktop.value(QStringLiteral("MimeType")).toString().split(';', Qt::SkipEmptyParts);
            if (mimes.contains(mime)) {
                results.append({desktop.value(QStringLiteral("Name")).toString(), desktopPath});
            }
        }
    }
    return results;
}
#endif

} // namespace

namespace utilities
{

bool openImageWith(const QImage &image, QWidget *parent)
{
    if (image.isNull()) {
        qCWarning(lcOpenWith) << "openImageWith called with null QImage";
        return false;
    }

    const QString templatePath = QDir::tempPath() + QLatin1String("/qt_openwith_XXXXXX.png");
    QTemporaryFile tempFile(templatePath);
    tempFile.setAutoRemove(false);

    if (!tempFile.open()) {
        qCWarning(lcOpenWith) << "Failed to create temp file with template:" << templatePath << "Error:" << tempFile.errorString();
        QMessageBox::warning(parent, QObject::tr("Error"), QObject::tr("Could not create temporary image file."));
        return false;
    }

    const QString filePath = tempFile.fileName();
    tempFile.close();

    if (!image.save(filePath, "PNG")) {
        qCWarning(lcOpenWith) << "Failed to save QImage to temp file:" << filePath;
        QFile::remove(filePath);
        QMessageBox::warning(parent, QObject::tr("Error"), QObject::tr("Could not save temporary image."));
        return false;
    }

    qCDebug(lcOpenWith) << "Saved temporary image:" << filePath << "(" << QFileInfo(filePath).size() << "bytes)";

    TrackedTempFile tracked = TrackedTempFile::fromPath(filePath);

    if (!openFileWith(filePath, parent)) {
        qCDebug(lcOpenWith) << "Open With canceled or failed, immediately removing temp file:" << filePath;
        QFile::remove(filePath);
        return false;
    }

#if defined(Q_OS_WIN)
    WinTempFileReaper::instance().track(filePath);
#else
    static bool cleanupRegistered = []() {
        qAddPostRoutine(cleanupPosixFilesOnExit);
        return true;
    }();
    Q_UNUSED(cleanupRegistered);

    posixTrackedFiles().push_back(std::move(tracked));
    qCDebug(lcOpenWith) << "Tracked temp file for exit cleanup:" << filePath;
#endif

    return true;
}

bool openFileWith(const QString &filePath, QWidget *parent)
{
    if (filePath.isEmpty() || !QFileInfo::exists(filePath)) {
        qCWarning(lcOpenWith) << "openFileWith called with missing or empty path:" << filePath;
        return false;
    }

#if defined(Q_OS_WIN)
    const QString nativePath = QDir::toNativeSeparators(filePath);
    const std::wstring wPath = nativePath.toStdWString();

    OPENASINFO info = {};
    info.pcszFile = wPath.c_str();
    info.pcszClass = nullptr;
    info.oaifInFlags = OAIF_EXEC;

    HWND hwnd = parent ? reinterpret_cast<HWND>(parent->winId()) : nullptr;
    const HRESULT hr = SHOpenWithDialog(hwnd, &info);
    if (FAILED(hr)) {
        if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
            qCDebug(lcOpenWith) << "User canceled SHOpenWithDialog for:" << filePath;
        } else {
            qCWarning(lcOpenWith) << "SHOpenWithDialog failed for:" << filePath << "HRESULT:" << Qt::hex << hr;
        }
        return false;
    }
    qCInfo(lcOpenWith) << "Launched external app via SHOpenWithDialog for:" << filePath;
    return true;

#elif defined(Q_OS_MACOS)
    const auto apps = macCandidates(filePath);
    QStringList names;
    for (const auto &app : apps) {
        names << app.name;
    }
    const QString otherLabel = QObject::tr("Other Application...");
    names << otherLabel;

    bool ok = false;
    const QString chosen = QInputDialog::getItem(
        parent, QObject::tr("Open With"), QObject::tr("Choose an application:"), names, 0, false, &ok);
    if (!ok || chosen.isEmpty()) {
        qCDebug(lcOpenWith) << "User canceled application picker on macOS";
        return false;
    }

    QString appPath;
    if (chosen == otherLabel) {
        appPath = QFileDialog::getOpenFileName(
            parent, QObject::tr("Select Application"), QStringLiteral("/Applications"), QStringLiteral("Applications (*.app)"));
    } else {
        for (const auto &app : apps) {
            if (app.name == chosen) {
                appPath = app.idOrExec;
                break;
            }
        }
    }
    if (appPath.isEmpty()) {
        qCDebug(lcOpenWith) << "No application selected on macOS";
        return false;
    }
    bool launched = false;
    @autoreleasepool{
    NSURL * fileUrl = [NSURL fileURLWithPath : filePath.toNSString()];
    NSURL* appUrl = [NSURL fileURLWithPath : appPath.toNSString()];
    if (@available(macOS 10.15,*)) {
    NSWorkspaceOpenConfiguration* config = [NSWorkspaceOpenConfiguration configuration];
    [[NSWorkspace sharedWorkspace]openURLs:@[fileUrl]
    withApplicationAtURL:appUrl
    configuration : config
    completionHandler : nil];
    launched = true;
    }
     else {
  #pragma clang diagnostic push
  #pragma clang diagnostic ignored "-Wdeprecated-declarations"
  launched = [[NSWorkspace sharedWorkspace]openFile:filePath.toNSString() withApplication : appPath.toNSString()];
  #pragma clang diagnostic pop
  }
    }
        if (launched) {
            qCInfo(lcOpenWith) << "Launched" << appPath << "for:" << filePath;
        }
        else {
            qCWarning(lcOpenWith) << "Failed to launch" << appPath << "for:" << filePath;
        }
    return launched;
#elif defined(Q_OS_LINUX)
    const auto apps = linuxCandidates(filePath);
    QStringList names;
    for (const auto& app : apps) {
        names << app.name;
    }
    const QString customLabel = QObject::tr("Custom Command...");
    names << customLabel;
    bool ok = false;
    const QString chosen = QInputDialog::getItem(
        parent, QObject::tr("Open With"), QObject::tr("Choose an application:"), names, 0, false, &ok);
    if (!ok || chosen.isEmpty()) {
        qCDebug(lcOpenWith) << "User canceled application picker on Linux";
        return false;
    }
    if (chosen == customLabel) {
        const QString bin = QFileDialog::getOpenFileName(
            parent, QObject::tr("Select Executable"), QStringLiteral("/usr/bin"));
        if (bin.isEmpty()) {
            return false;
        }
        const bool okLaunch = QProcess::startDetached(bin, { filePath });
        if (okLaunch) {
            qCInfo(lcOpenWith) << "Launched custom executable" << bin << "for:" << filePath;
        }
        else {
            qCWarning(lcOpenWith) << "Failed to launch custom executable" << bin << "for:" << filePath;
        }
        return okLaunch;
    }
    for (const auto& app : apps) {
        if (app.name == chosen) {
            if (QProcess::startDetached(QStringLiteral("gio"), { QStringLiteral("launch"), app.idOrExec, filePath })) {
                qCInfo(lcOpenWith) << "Launched" << app.idOrExec << "via gio for:" << filePath;
                return true;
            }
            const QString desktopId = QFileInfo(app.idOrExec).fileName();
            if (QProcess::startDetached(QStringLiteral("gtk-launch"), { desktopId, filePath })) {
                qCInfo(lcOpenWith) << "Launched" << desktopId << "via gtk-launch for:" << filePath;
                return true;
            }
            qCWarning(lcOpenWith) << "Failed to launch desktop entry" << app.idOrExec << "for:" << filePath;
            return false;
        }
    }
    return false;
#else
    Q_UNUSED(filePath);
    Q_UNUSED(parent);
    qCWarning(lcOpenWith) << "openFileWith is not supported on this platform";
    return false;
#endif
}

} // namespace utilities
