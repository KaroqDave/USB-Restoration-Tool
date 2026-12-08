#include "platform/app_folder.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace usbrestore {

namespace {

QString &testFolder()
{
    static QString folder;
    return folder;
}

} // namespace

QString appFolder()
{
    if (!testFolder().isEmpty()) {
        return testFolder();
    }
    const QString executableFolder = QCoreApplication::applicationDirPath();
#ifdef Q_OS_LINUX
    // The AppImage runtime sets both; only trust them when this executable really runs from APPDIR.
    const QString appImage = qEnvironmentVariable("APPIMAGE");
    const QString appDir = qEnvironmentVariable("APPDIR");
    if (!appImage.isEmpty() && !appDir.isEmpty() && QFileInfo(appImage).isFile() &&
        (executableFolder == appDir || executableFolder.startsWith(QDir::cleanPath(appDir) + QLatin1Char('/')))) {
        return QFileInfo(appImage).absolutePath();
    }
#endif
    return executableFolder;
}

bool canWriteInAppFolder()
{
    const QString folder = appFolder();
    const QFileInfo info(folder);
    if (folder.isEmpty() || !info.isDir() || !info.isWritable()) {
        return false;
    }
#ifdef Q_OS_UNIX
    if (::geteuid() == 0) {
        // A root-owned folder is a system one, such as /usr/bin for the installed packages.
        struct stat folderStat = {};
        if (::stat(QFile::encodeName(folder).constData(), &folderStat) != 0 || folderStat.st_uid == 0 ||
            (folderStat.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
            return false;
        }
    }
#endif
    return true;
}

void giveToAppFolderOwner(const QString &path)
{
#ifdef Q_OS_UNIX
    if (::geteuid() != 0) {
        return;
    }
    struct stat folderStat = {};
    if (::stat(QFile::encodeName(appFolder()).constData(), &folderStat) != 0 || folderStat.st_uid == 0) {
        return;
    }
    // Best effort, and lchown so a link put in its place is not followed.
    const int ignored = ::lchown(QFile::encodeName(path).constData(), folderStat.st_uid, folderStat.st_gid);
    Q_UNUSED(ignored);
#else
    Q_UNUSED(path);
#endif
}

void setAppFolderForTesting(const QString &folder)
{
    testFolder() = folder;
}

} // namespace usbrestore
