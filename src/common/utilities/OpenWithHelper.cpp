#include "OpenWithHelper.h"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QInputDialog>
#include <QMessageBox>
#include <QStringList>
#include <QTemporaryFile>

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

QStringList &exportedTempFiles() {
    static QStringList files;
    return files;
}

void cleanupExportedTempFiles() {
    for (const QString &path : qAsConst(exportedTempFiles())) {
        QFile::remove(path);
    }
    exportedTempFiles().clear();
}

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
        return false;
    }

    static bool cleanupRegistered = []() {
        qAddPostRoutine(cleanupExportedTempFiles);
        return true;
    }();
    Q_UNUSED(cleanupRegistered);

    const QString templatePath = QDir::tempPath() + QLatin1String("/qt_openwith_XXXXXX.png");
    QTemporaryFile tempFile(templatePath);
    tempFile.setAutoRemove(false);

    if (!tempFile.open()) {
        QMessageBox::warning(parent, QObject::tr("Error"), QObject::tr("Could not create temporary image file."));
        return false;
    }

    const QString filePath = tempFile.fileName();
    tempFile.close();

    if (!image.save(filePath, "PNG")) {
        QFile::remove(filePath);
        QMessageBox::warning(parent, QObject::tr("Error"), QObject::tr("Could not save temporary image."));
        return false;
    }

    if (!openFileWith(filePath, parent)) {
        QFile::remove(filePath); // Clean up immediately if canceled or failed
        return false;
    }

    exportedTempFiles().append(filePath);
    return true;
}

bool openFileWith(const QString &filePath, QWidget *parent) 
{
    if (filePath.isEmpty() || !QFileInfo::exists(filePath)) {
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
    return SUCCEEDED(hr);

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
        return false;
    }

    bool launched = false;
    @autoreleasepool {
        NSURL *fileUrl = [NSURL fileURLWithPath:filePath.toNSString()];
        NSURL *appUrl = [NSURL fileURLWithPath:appPath.toNSString()];
        if (@available(macOS 10.15, *)) {
            NSWorkspaceOpenConfiguration *config = [NSWorkspaceOpenConfiguration configuration];
            [[NSWorkspace sharedWorkspace] openURLs:@[fileUrl]
                               withApplicationAtURL:appUrl
                                      configuration:config
                                  completionHandler:nil];
            launched = true;
        } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            launched = [[NSWorkspace sharedWorkspace] openFile:filePath.toNSString() withApplication:appPath.toNSString()];
#pragma clang diagnostic pop
        }
    }
    return launched;

#elif defined(Q_OS_LINUX)
    const auto apps = linuxCandidates(filePath);
    QStringList names;
    for (const auto &app : apps) {
        names << app.name;
    }
    const QString customLabel = QObject::tr("Custom Command...");
    names << customLabel;

    bool ok = false;
    const QString chosen = QInputDialog::getItem(
        parent, QObject::tr("Open With"), QObject::tr("Choose an application:"), names, 0, false, &ok);
    if (!ok || chosen.isEmpty()) {
        return false;
    }

    if (chosen == customLabel) {
        const QString bin = QFileDialog::getOpenFileName(
            parent, QObject::tr("Select Executable"), QStringLiteral("/usr/bin"));
        return !bin.isEmpty() && QProcess::startDetached(bin, {filePath});
    }

    for (const auto &app : apps) {
        if (app.name == chosen) {
            if (QProcess::startDetached(QStringLiteral("gio"), {QStringLiteral("launch"), app.idOrExec, filePath})) {
                return true;
            }
            return QProcess::startDetached(QStringLiteral("gtk-launch"), {QFileInfo(app.idOrExec).fileName(), filePath});
        }
    }
    return false;

#else
    Q_UNUSED(filePath);
    Q_UNUSED(parent);
    return false;
#endif
}

} // namespace utilities
