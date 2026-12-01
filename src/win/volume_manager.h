#pragma once

#include "core/disk.h"
#include "platform/disk_service.h"
#include "win/wmi.h"

#include <QString>
#include <QStringList>

#include <functional>

#include <Windows.h>

namespace usbrestore {

// The decisions behind mountVolume() and confirmVolumeOnDisk(), with the Windows calls passed in
// so tests can stage the races. Exposed for tests only.
struct DriveLetterCalls {
    // The volume's first drive root, empty while it has none.
    std::function<QString()> currentRoot;
    // A free drive root, empty when every letter is taken.
    std::function<QString()> freeRoot;
    // ERROR_SUCCESS, or why the volume could not be mounted there.
    std::function<DWORD(const QString &root)> assign;
};

// Windows' automount can give the volume a letter between the check and the assignment, and
// another device can take the chosen letter; both are retried until timeoutMs. Empty on failure,
// with lastError and refusedRoot set to the last refusal, or ERROR_SUCCESS when no letter was free.
QString
assignDriveLetter(const DriveLetterCalls &calls, int timeoutMs, DWORD *lastError, QString *refusedRoot = nullptr);

// isOnDisk opens the volume and says whether it sits on the disk; it sets its argument to the open
// error, or ERROR_SUCCESS when the volume opened. Only an open failure is retried: a volume that
// answers for another disk is refused at once.
bool waitForVolumeOwnership(const std::function<bool(DWORD *openError)> &isOnDisk, int timeoutMs);

class VolumeManager {
  public:
    // The reporters here get one line per WMI call saying whether Windows queued it as a job.
    bool refreshDisk(
        quint32 diskNumber,
        QString *error = nullptr,
        RestoreReporter *reporter = nullptr,
        QString *displayError = nullptr) const;

    // Leaves a partition at the start of the disk for the caller's empty partition table to replace,
    // and says through partitionAtDiskStart whether there was one.
    bool deletePartitionsForDisk(
        quint32 diskNumber,
        bool *partitionAtDiskStart,
        QString *error = nullptr,
        RestoreReporter *reporter = nullptr,
        QString *displayError = nullptr) const;

    // Protected letters (and C:) are never touched, even if Windows claims they live on the target.
    bool removeMountPointsForDisk(
        quint32 diskNumber,
        const QStringList &protectedLetters,
        QString *error = nullptr,
        QString *displayError = nullptr) const;

    // For volumes mounted at a folder or not at all, which the drive-letter pass cannot reach.
    bool dismountUnletteredVolumesOnDisk(
        quint32 diskNumber,
        QString *error = nullptr,
        RestoreReporter *reporter = nullptr,
        QString *displayError = nullptr) const;

    // The volume device behind each partition link, including offline volumes FindFirstVolume skips.
    QStringList partitionVolumeDevices(quint32 diskNumber) const;

    // True once none of the devices is still on the disk; false on timeout.
    bool waitForVolumesToLeaveDisk(
        const QStringList &devices, quint32 diskNumber, int timeoutMs, RestoreReporter *reporter = nullptr) const;

    // Returns the \\?\Volume{...}\ name, empty on timeout. The reporter gets periodic
    // notes because slow media can take most of a minute and silence looks like a stall.
    QString waitForVolumeOnDisk(
        quint32 diskNumber,
        int timeoutMs,
        QString *error = nullptr,
        RestoreReporter *reporter = nullptr,
        QString *displayError = nullptr) const;

    QString mountVolume(const QString &volumeName, QString *error = nullptr, QString *displayError = nullptr) const;

    bool volumePathBelongsToDisk(
        const QString &volumeName, quint32 diskNumber, QString *error = nullptr, QString *displayError = nullptr) const;

    // volumePathBelongsToDisk(), after giving a volume that a disk refresh briefly took away
    // up to timeoutMs to come back.
    bool confirmVolumeOnDisk(
        const QString &volumeName,
        quint32 diskNumber,
        int timeoutMs,
        QString *error = nullptr,
        QString *displayError = nullptr) const;

    // Re-checks first that the volume still sits on diskNumber.
    bool formatVolume(
        const QString &volumeName,
        const QString &driveRoot,
        quint32 diskNumber,
        FileSystemType fileSystem,
        quint32 allocationUnitSize,
        const QString &label,
        QString *error = nullptr,
        RestoreReporter *reporter = nullptr,
        QString *displayError = nullptr) const;

  private:
    QString findVolumeNameForDisk(quint32 diskNumber) const;

    // Owned by one restore on its worker thread; queries and job reads still fetch live objects.
    WmiConnection m_storage;
};

} // namespace usbrestore
