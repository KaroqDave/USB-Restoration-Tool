#include "platform/logger.h"

#include "platform/app_folder.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QMutexLocker>
#include <QTextStream>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <unistd.h>
#endif

namespace usbrestore {

namespace {

constexpr auto LogFileName = "usb-restoration-tool.log";

// Rolled over to a single .1 backup past this; a restore writes a few dozen lines.
constexpr qint64 MaxLogBytes = 1024 * 1024;

} // namespace

Logger::Logger(QObject *parent) : QObject(parent)
{
    if (canWriteInAppFolder()) {
        openAt(appFolder());
    }
}

bool Logger::openAt(const QString &directory)
{
    const QString path = QDir(directory).filePath(QString::fromLatin1(LogFileName));
    if (QFileInfo(path).size() > MaxLogBytes) {
        const QString rolled = path + QStringLiteral(".1");
        QFile::remove(rolled);
        QFile::rename(path, rolled);
    }

#ifdef Q_OS_UNIX
    // Possibly root in a folder its user owns: a link planted in the log's place is not followed.
    const int descriptor =
        ::open(QFile::encodeName(path).constData(), O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (descriptor < 0) {
        return false;
    }
    if (!m_file.open(descriptor, QIODevice::Append | QIODevice::Text, QFileDevice::AutoCloseHandle)) {
        ::close(descriptor);
        return false;
    }
#else
    m_file.setFileName(path);
    if (!m_file.open(QIODevice::Append | QIODevice::Text)) {
        m_file.setFileName(QString());
        return false;
    }
#endif
    m_path = path;
    giveToAppFolderOwner(path);
    return true;
}

void Logger::log(const QString &message)
{
    writeLine(message);
    emit lineWritten(message);
}

void Logger::logFileOnly(const QString &message)
{
    writeLine(message);
}

void Logger::writeLine(const QString &message)
{
    QMutexLocker locker(&m_mutex);
    if (!m_file.isOpen()) {
        return;
    }

    QTextStream stream(&m_file);
    stream << QStringLiteral("[%1] %2").arg(QDateTime::currentDateTime().toString(Qt::ISODateWithMs), message)
           << Qt::endl;
    m_file.flush();
}

QString Logger::path() const
{
    return m_path;
}

bool Logger::isOpen() const
{
    return m_file.isOpen();
}

} // namespace usbrestore
