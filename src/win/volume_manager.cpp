#include "win/volume_manager.h"

#include "core/safety.h"
#include "win/windows_util.h"
#include "win/wmi.h"

#include <QElapsedTimer>
#include <QThread>
#include <QVector>

#include <winioctl.h>

#include <algorithm>

namespace usbrestore {

namespace {

constexpr int RefreshJobTimeoutMs = 60 * 1000;
constexpr int DeleteJobTimeoutMs = 120 * 1000;
constexpr int FormatJobTimeoutMs = 15 * 60 * 1000;
constexpr int DriveLetterTimeoutMs = 10 * 1000;

// From ntddvol.h, which the user-mode SDK headers leave out.
constexpr DWORD IoctlVolumeIsOffline = CTL_CODE(IOCTL_VOLUME_BASE, 4, METHOD_BUFFERED, FILE_ANY_ACCESS);

QString withoutTrailingSlash(QString volumeName)
{
    while (volumeName.endsWith(QLatin1Char('\\'))) {
        volumeName.chop(1);
    }
    return volumeName;
}

QString normalizedVolumePath(QString volumeName)
{
    return volumeName.trimmed().toCaseFolded();
}

QString normalizedLetter(const QString &value)
{
    QString letter = value.trimmed();
    while (letter.endsWith(QLatin1Char('\\'))) {
        letter.chop(1);
    }
    if (letter.endsWith(QLatin1Char(':'))) {
        letter.chop(1);
    }
    return letter.toUpper();
}

QString firstDriveRootFromMultiSz(const wchar_t *paths)
{
    for (const wchar_t *path = paths; path && *path != L'\0'; path += wcslen(path) + 1) {
        const QString current = QString::fromWCharArray(path);
        if (current.size() == 3 && current.at(1) == QLatin1Char(':') && current.endsWith(QLatin1Char('\\'))) {
            return current;
        }
    }
    return {};
}

// The volume's first drive root, or empty when it has none. One call site needs to
// tell "no path" from "could not ask", which is why the success flag is separate.
QString firstDriveRootForVolume(const QString &volumeName, bool *querySucceeded = nullptr)
{
    wchar_t paths[512] = {};
    DWORD required = 0;
    const bool ok =
        GetVolumePathNamesForVolumeNameW(reinterpret_cast<LPCWSTR>(volumeName.utf16()), paths, 512, &required);
    if (querySucceeded) {
        *querySucceeded = ok;
    }
    return ok ? firstDriveRootFromMultiSz(paths) : QString();
}

// Unknown counts as lettered, so the letterless pass only touches a volume that provably has none.
bool mayHaveDriveLetter(const QString &volumeName)
{
    bool queried = false;
    const QString driveRoot = firstDriveRootForVolume(volumeName, &queried);
    return !queried || !driveRoot.isEmpty();
}

// The handle must already be proven to sit on the target disk.
bool lockAndDismount(HANDLE handle, const QString &volumePath, QString *error, QString *displayError)
{
    DWORD unused = 0;
    if (!DeviceIoControl(handle, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &unused, nullptr)) {
        const DWORD code = GetLastError();
        setRestoreError(
            error,
            displayError,
            windowsErrorDetails(
                restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Could not lock volume %1 before restore"))
                    .arg(volumePath),
                code));
        return false;
    }
    if (!DeviceIoControl(handle, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &unused, nullptr)) {
        const DWORD code = GetLastError();
        setRestoreError(
            error,
            displayError,
            windowsErrorDetails(
                restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Could not dismount volume %1 before restore"))
                    .arg(volumePath),
                code));
        return false;
    }
    return true;
}

// Logged success or not: whether Windows queues these as jobs, and how the jobs end, is not documented.
void noteStorageCall(RestoreReporter *reporter, const QString &call, const QString &outcome)
{
    if (reporter && !outcome.isEmpty()) {
        reporter->detail(QStringLiteral("%1 %2").arg(call, outcome));
    }
}

} // namespace

bool VolumeManager::refreshDisk(
    quint32 diskNumber, QString *error, RestoreReporter *reporter, QString *displayError) const
{
    if (!m_storage.isValid()) {
        setRestoreError(error, displayError, m_storage.lastError());
        return false;
    }

    const auto disks = m_storage.query(
        QStringLiteral("SELECT * FROM MSFT_Disk WHERE Number = %1 AND BusType = %2").arg(diskNumber).arg(UsbBusType));
    if (disks.isEmpty()) {
        const RestoreMessage detail = m_storage.lastError();
        setRestoreError(
            error,
            displayError,
            detail.english.isEmpty()
                ? restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Windows did not report USB disk %1."))
                      .arg(diskNumber)
                : detail);
        return false;
    }

    QString outcome;
    RestoreMessage operationError;
    const bool refreshed = m_storage.callMethodAndWait(
        QStringLiteral("MSFT_Disk"),
        disks.first().objectPath(),
        L"Refresh",
        {},
        RefreshJobTimeoutMs,
        &operationError.english,
        &outcome,
        &operationError.display);
    noteStorageCall(reporter, QStringLiteral("MSFT_Disk.Refresh"), outcome);
    if (!refreshed) {
        setRestoreError(error, displayError, operationError);
    }
    return refreshed;
}

bool VolumeManager::deletePartitionsForDisk(
    quint32 diskNumber,
    bool *partitionAtDiskStart,
    QString *error,
    RestoreReporter *reporter,
    QString *displayError) const
{
    if (partitionAtDiskStart) {
        *partitionAtDiskStart = false;
    }
    if (!m_storage.isValid()) {
        setRestoreError(error, displayError, m_storage.lastError());
        return false;
    }

    const auto partitions =
        m_storage.query(QStringLiteral("SELECT * FROM MSFT_Partition WHERE DiskNumber = %1").arg(diskNumber));
    if (partitions.isEmpty()) {
        if (!m_storage.lastError().english.isEmpty()) {
            setRestoreError(error, displayError, m_storage.lastError());
            return false;
        }
        return true;
    }

    for (const WmiObject &partition : partitions) {
        // DeleteObject refuses the partition Windows invents for a "superfloppy"; the empty partition
        // table the caller writes next replaces it, and an isohybrid entry at LBA 0 too.
        if (isPartitionAtDiskStart(partition.optionalUint64Value(L"Offset"))) {
            if (partitionAtDiskStart) {
                *partitionAtDiskStart = true;
            }
            continue;
        }
        QString outcome;
        RestoreMessage operationError;
        const bool deleted = m_storage.callMethodAndWait(
            QStringLiteral("MSFT_Partition"),
            partition.objectPath(),
            L"DeleteObject",
            {},
            DeleteJobTimeoutMs,
            &operationError.english,
            &outcome,
            &operationError.display);
        noteStorageCall(reporter, QStringLiteral("MSFT_Partition.DeleteObject"), outcome);
        if (!deleted) {
            setRestoreError(error, displayError, operationError);
            return false;
        }
    }

    return true;
}

bool VolumeManager::removeMountPointsForDisk(
    quint32 diskNumber, const QStringList &protectedLetters, QString *error, QString *displayError) const
{
    QStringList protectedSet{QStringLiteral("C")};
    for (const QString &letter : protectedLetters) {
        const QString normalized = normalizedLetter(letter);
        if (!normalized.isEmpty() && !protectedSet.contains(normalized)) {
            protectedSet.append(normalized);
        }
    }

    // Query-only first: write access is never requested on a drive not proven to be the target.
    for (const QString &driveName : driveLettersByDisk().value(diskNumber)) {
        const QString letter = normalizedLetter(driveName);
        if (letter < QStringLiteral("D") || protectedSet.contains(letter)) {
            continue;
        }

        const QString devicePath = QStringLiteral("\\\\.\\") + driveName;
        const HANDLE handle = openVolumePath(devicePath, GENERIC_READ | GENERIC_WRITE);
        if (handle == INVALID_HANDLE_VALUE) {
            const DWORD code = GetLastError();
            setRestoreError(
                error,
                displayError,
                windowsErrorDetails(
                    restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Could not open volume %1 before restore"))
                        .arg(devicePath),
                    code));
            return false;
        }

        // The letter could have been reassigned between the two opens.
        if (!volumeHasDiskExtent(handle, diskNumber)) {
            CloseHandle(handle);
            continue;
        }

        if (!lockAndDismount(handle, devicePath, error, displayError)) {
            CloseHandle(handle);
            return false;
        }

        const QString mountPoint = driveName + QLatin1Char('\\');
        if (!DeleteVolumeMountPointW(reinterpret_cast<LPCWSTR>(mountPoint.utf16()))) {
            const DWORD code = GetLastError();
            if (code != ERROR_DIR_NOT_EMPTY && code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND &&
                code != ERROR_NOT_A_REPARSE_POINT) {
                setRestoreError(
                    error,
                    displayError,
                    windowsErrorDetails(
                        restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Could not remove mount point %1"))
                            .arg(mountPoint),
                        code));
                CloseHandle(handle);
                return false;
            }
        }

        CloseHandle(handle);
    }

    return true;
}

bool VolumeManager::dismountUnletteredVolumesOnDisk(
    quint32 diskNumber, QString *error, RestoreReporter *reporter, QString *displayError) const
{
    wchar_t volumeName[MAX_PATH] = {};
    const HANDLE finder = FindFirstVolumeW(volumeName, MAX_PATH);
    if (finder == INVALID_HANDLE_VALUE) {
        return true;
    }

    bool ok = true;
    do {
        const QString name = QString::fromWCharArray(volumeName);
        if (mayHaveDriveLetter(name)) {
            continue;
        }

        // Query-only first: write access is never requested on a volume not proven to be on the target.
        const QString openName = withoutTrailingSlash(name);
        HANDLE handle = openVolumePath(openName, 0);
        if (handle == INVALID_HANDLE_VALUE) {
            continue;
        }
        const bool belongs = volumeHasDiskExtent(handle, diskNumber);
        DWORD unused = 0;
        // An offline volume has no filesystem mounted to dismount.
        const bool offline =
            DeviceIoControl(handle, IoctlVolumeIsOffline, nullptr, 0, nullptr, 0, &unused, nullptr) != 0;
        CloseHandle(handle);
        if (!belongs || offline) {
            continue;
        }

        handle = openVolumePath(openName, GENERIC_READ | GENERIC_WRITE);
        if (handle == INVALID_HANDLE_VALUE) {
            const DWORD code = GetLastError();
            setRestoreError(
                error,
                displayError,
                windowsErrorDetails(
                    restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Could not open volume %1 before restore"))
                        .arg(name),
                    code));
            ok = false;
            break;
        }
        if (!volumeHasDiskExtent(handle, diskNumber)) {
            CloseHandle(handle);
            continue;
        }
        const bool dismounted = lockAndDismount(handle, name, error, displayError);
        CloseHandle(handle);
        if (!dismounted) {
            ok = false;
            break;
        }
        if (reporter) {
            reporter->detail(
                QStringLiteral("Dismounted %1, a volume on disk %2 with no drive letter").arg(name).arg(diskNumber));
        }
    } while (FindNextVolumeW(finder, volumeName, MAX_PATH));

    FindVolumeClose(finder);
    return ok;
}

QStringList VolumeManager::partitionVolumeDevices(quint32 diskNumber) const
{
    QStringList devices;
    // Partition numbers can be sparse, so every slot a GPT allows is asked about.
    for (quint32 partition = 1; partition <= GptEntryCount; ++partition) {
        const QString link = QStringLiteral("Harddisk%1Partition%2").arg(diskNumber).arg(partition);
        wchar_t target[MAX_PATH] = {};
        if (QueryDosDeviceW(reinterpret_cast<LPCWSTR>(link.utf16()), target, MAX_PATH) != 0) {
            devices.append(QString::fromWCharArray(target));
        }
    }
    return devices;
}

bool VolumeManager::waitForVolumesToLeaveDisk(
    const QStringList &devices, quint32 diskNumber, int timeoutMs, RestoreReporter *reporter) const
{
    const auto stillOnDisk = [diskNumber](const QString &device) {
        return volumePathIsOnDisk(QStringLiteral("\\\\?\\GLOBALROOT%1").arg(device), diskNumber);
    };

    QElapsedTimer timer;
    timer.start();
    qint64 lastWaitNote = 0;
    while (std::any_of(devices.cbegin(), devices.cend(), stillOnDisk)) {
        if (timer.elapsed() >= timeoutMs) {
            return false;
        }
        if (reporter && timer.elapsed() - lastWaitNote >= 5000) {
            lastWaitNote = timer.elapsed();
            reporter->detail(
                QStringLiteral("Still waiting for Windows to remove the old volume (%1 s)").arg(lastWaitNote / 1000));
        }
        QThread::msleep(250);
    }
    return true;
}

QString VolumeManager::findVolumeNameForDisk(quint32 diskNumber) const
{
    wchar_t volumeName[MAX_PATH] = {};
    const HANDLE finder = FindFirstVolumeW(volumeName, MAX_PATH);
    if (finder == INVALID_HANDLE_VALUE) {
        return {};
    }

    QString result;
    for (;;) {
        const QString current = QString::fromWCharArray(volumeName);
        if (volumePathIsOnDisk(withoutTrailingSlash(current), diskNumber)) {
            result = current;
            break;
        }

        if (!FindNextVolumeW(finder, volumeName, MAX_PATH)) {
            break;
        }
    }

    FindVolumeClose(finder);
    return result;
}

QString VolumeManager::waitForVolumeOnDisk(
    quint32 diskNumber, int timeoutMs, QString *error, RestoreReporter *reporter, QString *displayError) const
{
    QElapsedTimer timer;
    timer.start();
    qint64 lastWaitNote = 0;
    for (;;) {
        const QString volumeName = findVolumeNameForDisk(diskNumber);
        if (!volumeName.isEmpty()) {
            return volumeName;
        }
        if (timer.elapsed() >= timeoutMs) {
            break;
        }
        if (reporter && timer.elapsed() - lastWaitNote >= 5000) {
            lastWaitNote = timer.elapsed();
            reporter->detail(QStringLiteral("Still waiting for the new volume (%1 s)").arg(lastWaitNote / 1000));
        }
        QThread::msleep(500);
    }

    setRestoreError(
        error,
        displayError,
        restoreText(QT_TRANSLATE_NOOP(
                        "usbrestore::Backend", "Windows did not report a new volume for disk %1 within %2 seconds."))
            .arg(diskNumber, timeoutMs / 1000));
    return {};
}

QString assignDriveLetter(const DriveLetterCalls &calls, int timeoutMs, DWORD *lastError, QString *refusedRoot)
{
    QElapsedTimer timer;
    timer.start();
    DWORD refusal = ERROR_SUCCESS;
    QString refused;
    for (;;) {
        const QString existing = calls.currentRoot();
        if (!existing.isEmpty()) {
            return existing;
        }
        const QString root = calls.freeRoot();
        if (!root.isEmpty()) {
            refusal = calls.assign(root);
            if (refusal == ERROR_SUCCESS) {
                return root;
            }
            refused = root;
        }
        if (timer.elapsed() >= timeoutMs) {
            break;
        }
        QThread::msleep(250);
    }
    if (lastError) {
        *lastError = refusal;
    }
    if (refusedRoot) {
        *refusedRoot = refused;
    }
    return {};
}

namespace {

bool isTransientVolumeQueryError(DWORD error)
{
    switch (error) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_NOT_READY:
    case ERROR_DEV_NOT_EXIST:
    case ERROR_DEVICE_NOT_CONNECTED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
    case ERROR_BUSY:
        return true;
    default:
        return false;
    }
}

} // namespace

VolumeOwnershipResult waitForVolumeOwnership(const std::function<VolumeOwnershipResult()> &query, int timeoutMs)
{
    QElapsedTimer timer;
    timer.start();
    for (;;) {
        const auto result = query();
        if (result.ownership != VolumeOwnership::QueryFailed || !isTransientVolumeQueryError(result.errorCode) ||
            timer.elapsed() >= timeoutMs) {
            return result;
        }
        QThread::msleep(250);
    }
}

QString VolumeManager::mountVolume(const QString &volumeName, QString *error, QString *displayError) const
{
    DriveLetterCalls calls;
    calls.currentRoot = [&volumeName]() { return firstDriveRootForVolume(volumeName); };
    calls.freeRoot = []() { return firstAvailableDriveLetter(GetLogicalDrives()); };
    calls.assign = [&volumeName](const QString &root) -> DWORD {
        if (SetVolumeMountPointW(
                reinterpret_cast<LPCWSTR>(root.utf16()), reinterpret_cast<LPCWSTR>(volumeName.utf16()))) {
            return ERROR_SUCCESS;
        }
        const DWORD code = GetLastError();
        return code == ERROR_SUCCESS ? ERROR_GEN_FAILURE : code;
    };

    DWORD code = ERROR_SUCCESS;
    QString refused;
    const QString root = assignDriveLetter(calls, DriveLetterTimeoutMs, &code, &refused);
    if (!root.isEmpty()) {
        return root;
    }
    if (code == ERROR_SUCCESS) {
        setRestoreError(
            error,
            displayError,
            restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "No available drive letter was found.")));
        return {};
    }
    setRestoreError(
        error,
        displayError,
        windowsErrorDetails(
            restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Could not mount the restored volume at %1"))
                .arg(refused),
            code));
    return {};
}

bool VolumeManager::confirmVolumeOnDisk(
    const QString &volumeName, quint32 diskNumber, int timeoutMs, QString *error, QString *displayError) const
{
    const QString path = withoutTrailingSlash(volumeName);
    const auto result = waitForVolumeOwnership([&]() { return queryVolumeOwnership(path, diskNumber); }, timeoutMs);
    if (result.ownership == VolumeOwnership::Matches) {
        return true;
    }
    if (result.ownership == VolumeOwnership::QueryFailed) {
        setRestoreError(
            error,
            displayError,
            windowsErrorDetails(
                restoreText(
                    QT_TRANSLATE_NOOP("usbrestore::Backend", "Could not verify which disk holds the restored volume")),
                result.errorCode));
        return false;
    }

    setRestoreError(
        error,
        displayError,
        restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "The restored volume no longer belongs to disk %1."))
            .arg(diskNumber));
    return false;
}

bool verifyFormattedVolume(
    const FormattedVolumeCalls &calls,
    const QString &volumeName,
    const QString &driveRoot,
    const QString &fileSystem,
    const QString &label)
{
    QString currentFileSystem;
    QString currentLabel;
    if (!calls.readInformation(volumeName, &currentFileSystem, &currentLabel) ||
        currentFileSystem.compare(fileSystem, Qt::CaseInsensitive) != 0) {
        return false;
    }
    if (currentLabel.compare(label, Qt::CaseInsensitive) != 0 && !calls.writeLabel(volumeName, label)) {
        return false;
    }
    // A drive letter can be reassigned while format runs or while the label is being set.
    return withoutTrailingSlash(normalizedVolumePath(calls.volumeAtDriveRoot(driveRoot))) ==
           withoutTrailingSlash(normalizedVolumePath(volumeName));
}

bool VolumeManager::formatVolume(
    const QString &volumeName,
    const QString &driveRoot,
    quint32 diskNumber,
    FileSystemType fileSystem,
    quint32 allocationUnitSize,
    const QString &label,
    QString *error,
    RestoreReporter *reporter,
    QString *displayError) const
{
    // MSFT_Volume.Format's FileSystem values, kept apart from the display names so rewording one cannot
    // break formatting. ext4 has no Windows formatter, and anything else is refused rather than guessed.
    const QString formatName = [&]() -> QString {
        switch (fileSystem) {
        case FileSystemType::Fat32:
            return QStringLiteral("FAT32");
        case FileSystemType::Ntfs:
            return QStringLiteral("NTFS");
        case FileSystemType::ExFat:
            return QStringLiteral("exFAT");
        case FileSystemType::Ext4:
            break;
        }
        return {};
    }();
    if (formatName.isEmpty()) {
        setRestoreError(
            error,
            displayError,
            restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Windows cannot format a volume as %1."))
                .arg(fileSystemTypeName(fileSystem)));
        return false;
    }
    if (fileSystem == FileSystemType::Fat32 && allocationUnitSize == 0) {
        setRestoreError(
            error,
            displayError,
            restoreText(QT_TRANSLATE_NOOP(
                "usbrestore::Backend", "No valid FAT32 allocation unit was selected before formatting.")));
        return false;
    }

    if (!confirmVolumeOnDisk(volumeName, diskNumber, 0, error, displayError)) {
        return false;
    }

    if (!m_storage.isValid()) {
        setRestoreError(error, displayError, m_storage.lastError());
        return false;
    }

    const QString targetPath = normalizedVolumePath(volumeName);
    WmiObject targetVolume;
    RestoreMessage queryError;
    QElapsedTimer timer;
    timer.start();
    while (!targetVolume.isValid() && timer.elapsed() < 30 * 1000) {
        const auto volumes = m_storage.query(QStringLiteral("SELECT * FROM MSFT_Volume"));
        if (!m_storage.lastError().english.isEmpty()) {
            queryError = m_storage.lastError();
        }

        for (const WmiObject &volume : volumes) {
            if (normalizedVolumePath(volume.stringValue(L"Path")) == targetPath) {
                targetVolume = volume;
                break;
            }
        }

        if (!targetVolume.isValid()) {
            QThread::msleep(250);
        }
    }

    if (!targetVolume.isValid()) {
        setRestoreError(
            error,
            displayError,
            queryError.english.isEmpty()
                ? restoreText(QT_TRANSLATE_NOOP(
                                  "usbrestore::Backend", "Windows did not report the restored volume for disk %1."))
                      .arg(diskNumber)
                : queryError);
        return false;
    }

    // Labelling afterwards would leave the drive briefly mounted under the old filesystem's name.
    QVector<QPair<QString, QVariant>> inputs = {
        {QStringLiteral("FileSystem"), formatName},
        {QStringLiteral("FileSystemLabel"), label},
        {QStringLiteral("Full"), false},
        {QStringLiteral("Force"), true},
    };
    if (fileSystem == FileSystemType::Fat32) {
        inputs.append({QStringLiteral("AllocationUnitSize"), allocationUnitSize});
    }
    QString outcome;
    RestoreMessage operationError;
    const bool formatted = m_storage.callMethodAndWait(
        QStringLiteral("MSFT_Volume"),
        targetVolume.objectPath(),
        L"Format",
        inputs,
        FormatJobTimeoutMs,
        &operationError.english,
        &outcome,
        &operationError.display);
    noteStorageCall(reporter, QStringLiteral("MSFT_Volume.Format"), outcome);
    if (!formatted) {
        setRestoreError(error, displayError, operationError);
        return false;
    }

    FormattedVolumeCalls calls;
    calls.readInformation = [](const QString &name, QString *fileSystem, QString *label) {
        wchar_t volumeLabel[MAX_PATH + 1] = {};
        wchar_t fileSystemName[MAX_PATH + 1] = {};
        if (!GetVolumeInformationW(
                reinterpret_cast<LPCWSTR>(name.utf16()),
                volumeLabel,
                MAX_PATH,
                nullptr,
                nullptr,
                nullptr,
                fileSystemName,
                MAX_PATH)) {
            return false;
        }
        *fileSystem = QString::fromWCharArray(fileSystemName);
        *label = QString::fromWCharArray(volumeLabel);
        return true;
    };
    calls.writeLabel = [this, diskNumber](const QString &name, const QString &newLabel) {
        return confirmVolumeOnDisk(name, diskNumber, 0) &&
               SetVolumeLabelW(reinterpret_cast<LPCWSTR>(name.utf16()), reinterpret_cast<LPCWSTR>(newLabel.utf16()));
    };
    calls.volumeAtDriveRoot = [](const QString &root) {
        wchar_t name[MAX_PATH + 1] = {};
        return GetVolumeNameForVolumeMountPointW(reinterpret_cast<LPCWSTR>(root.utf16()), name, MAX_PATH + 1)
                   ? QString::fromWCharArray(name)
                   : QString();
    };

    timer.restart();
    while (timer.elapsed() < 60 * 1000) {
        if (verifyFormattedVolume(calls, volumeName, driveRoot, formatName, label)) {
            return true;
        }
        QThread::msleep(500);
    }

    setRestoreError(
        error,
        displayError,
        restoreText(QT_TRANSLATE_NOOP(
                        "usbrestore::Backend",
                        "The format completed, but Windows did not report a %1 volume labelled %2 at %3."))
            .arg(formatName, label, driveRoot));
    return false;
}

} // namespace usbrestore
