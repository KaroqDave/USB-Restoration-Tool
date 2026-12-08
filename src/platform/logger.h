#pragma once

#include <QFile>
#include <QMutex>
#include <QObject>
#include <QString>

namespace usbrestore {

// Kept in appFolder() and nowhere else. Where that folder cannot be written, nothing is written:
// the Activity window still shows the session.
class Logger : public QObject {
    Q_OBJECT
  public:
    explicit Logger(QObject *parent = nullptr);

    void log(const QString &message);

    void logFileOnly(const QString &message);

    // Empty when no log file is kept.
    QString path() const;
    bool isOpen() const;

  signals:
    void lineWritten(const QString &message);

  private:
    void writeLine(const QString &message);
    bool openAt(const QString &directory);

    QFile m_file;
    QString m_path;
    QMutex m_mutex;
};

} // namespace usbrestore
