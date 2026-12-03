#include "linux/linux_restore.h"

#include "core/capacity_probe.h"
#include "core/partition_table.h"
#include "core/safety.h"
#include "linux/block_device.h"
#include "linux/linux_enumerate.h"
#include "linux/sysfs.h"

#include <QElapsedTimer>
#include <QFileInfo>
#include <QList>
#include <QProcess>
#include <QRandomGenerator>
#include <QStringList>
#include <QThread>

#include <pwd.h>
#include <sys/mount.h>
#include <sys/types.h>

#include <algorithm>
#include <cerrno>
#include <limits>
#include <optional>

namespace usbrestore {

namespace {

constexpr int NewPartitionTimeoutMs = 30 * 1000;

// Fixed directories, not $PATH: this runs as root and the caller may control $PATH.
QByteArray randomGuid()
{
    quint32 words[4] = {};
    QRandomGenerator::system()->fillRange(words);
    QByteArray guid(reinterpret_cast<const char *>(words), 16);
    // RFC 4122 version 4, variant 1: GPT does not check, but other tools expect it.
    guid[7] = static_cast<char>((guid.at(7) & 0x0F) | 0x40);
    guid[8] = static_cast<char>((guid.at(8) & 0x3F) | 0x80);
    return guid;
}

// "sdb" -> "sdb1", but a name ending in a digit takes a "p": "nvme0n1" -> "nvme0n1p1".
QString partitionNameFor(const QString &diskName, int index)
{
    const bool needsSeparator = !diskName.isEmpty() && diskName.back().isDigit();
    return QStringLiteral("%1%2%3").arg(diskName, needsSeparator ? QStringLiteral("p") : QString()).arg(index);
}

bool unmountDisk(const DiskInfo &disk, RestoreReporter &reporter, QString *error, QString *displayError)
{
    const QString diskName = QFileInfo(disk.deviceId).fileName();
    const QVector<MountEntry> mounts = readMounts();
    const QVector<DeviceNumber> owned = deviceNumbersOnDisk(diskName);

    // Deepest first, so a nested mount is released before its parent.
    QVector<MountEntry> ordered = mounts;
    std::sort(ordered.begin(), ordered.end(), [](const MountEntry &left, const MountEntry &right) {
        return left.mountPoint.size() > right.mountPoint.size();
    });

    for (const MountEntry &mount : ordered) {
        if (!owned.contains(mount.device)) {
            continue;
        }
        // The guard ran against a snapshot; ask again of the live mount table.
        if (isProtectedMountPoint(mount.mountPoint, protectedSystemMounts())) {
            setRestoreError(
                error,
                displayError,
                restoreText(QT_TRANSLATE_NOOP(
                                "usbrestore::Backend",
                                "%1 is mounted at %2, which the running system needs. Pick a different "
                                "drive."))
                    .arg(disk.deviceId, mount.mountPoint));
            return false;
        }

        reporter.detail(QStringLiteral("Unmounting %1").arg(mount.mountPoint));
        if (::umount2(mount.mountPoint.toLocal8Bit().constData(), 0) != 0) {
            const int errorNumber = errno;
            if (errorNumber == EINVAL || errorNumber == ENOENT) {
                // Already gone between reading the table and acting on it.
                continue;
            }
            setRestoreError(
                error,
                displayError,
                deviceErrorMessage(
                    restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Could not unmount %1")).arg(mount.mountPoint),
                    errorNumber));
            return false;
        }
    }

    return true;
}

// Owner for a new ext4 root directory, which would otherwise be root:root 0755 and
// unwritable once auto-mounted. Other filesystems take ownership from mount options.
struct DesktopOwner {
    quint32 uid = 0;
    quint32 gid = 0;
};

std::optional<quint32> environmentId(const char *name)
{
    const QByteArray raw = qgetenv(name);
    if (raw.isEmpty()) {
        return std::nullopt;
    }
    bool ok = false;
    const qulonglong value = QString::fromLatin1(raw).toULongLong(&ok);
    if (!ok || value > std::numeric_limits<quint32>::max()) {
        return std::nullopt;
    }
    return static_cast<quint32>(value);
}

// pkexec and sudo set these themselves rather than passing the caller's environment,
// so they are facts, not claims. At worst a spoofed one picks the owner of a disk being erased.
std::optional<DesktopOwner> desktopOwner()
{
    std::optional<quint32> uid = environmentId("PKEXEC_UID");
    if (!uid) {
        uid = environmentId("SUDO_UID");
    }
    if (!uid || *uid == 0) {
        return std::nullopt;
    }

    // pkexec gives no gid; SUDO_GID covers an account with no passwd entry.
    if (const passwd *entry = ::getpwuid(static_cast<uid_t>(*uid))) {
        return DesktopOwner{*uid, static_cast<quint32>(entry->pw_gid)};
    }
    if (const std::optional<quint32> gid = environmentId("SUDO_GID")) {
        return DesktopOwner{*uid, *gid};
    }
    return std::nullopt;
}

} // namespace

bool formatLinuxPartition(
    FileSystemType fileSystem,
    const QString &tool,
    const QString &partitionPath,
    const QString &label,
    std::uint64_t partitionStartSector,
    RestoreReporter &reporter,
    QString *error,
    QString *displayError)
{
    QList<QStringList> attempts;
    switch (fileSystem) {
    case FileSystemType::ExFat:
        // exfatprogs takes -L, exfat-utils -n. Retried only on an unknown-option
        // error, so a real failure is not masked by a second run.
        attempts = {
            {QStringLiteral("-L"), label, partitionPath},
            {QStringLiteral("-n"), label, partitionPath},
        };
        break;
    case FileSystemType::Fat32:
        attempts = {
            {QStringLiteral("-F"),
             QStringLiteral("32"),
             QStringLiteral("-n"),
             label,
             QStringLiteral("-h"),
             QString::number(partitionStartSector),
             partitionPath}};
        break;
    case FileSystemType::Ntfs:
        // -Q skips a zero-fill that takes hours. One form only: -f is the same flag, not a dialect.
        attempts = {
            {QStringLiteral("-Q"),
             QStringLiteral("-L"),
             label,
             QStringLiteral("-p"),
             QString::number(partitionStartSector),
             partitionPath}};
        break;
    case FileSystemType::Ext4: {
        // -F so mkfs does not ask; -m 0 so a USB stick does not reserve 5%
        // of itself for root.
        QStringList arguments = {
            QStringLiteral("-F"), QStringLiteral("-L"), label, QStringLiteral("-m"), QStringLiteral("0")};
        if (const std::optional<DesktopOwner> owner = desktopOwner()) {
            arguments << QStringLiteral("-E") << QStringLiteral("root_owner=%1:%2").arg(owner->uid).arg(owner->gid);
            reporter.detail(
                QStringLiteral("New filesystem will belong to uid %1, gid %2").arg(owner->uid).arg(owner->gid));
        } else {
            reporter.detail(
                QStringLiteral("No unprivileged caller to give the new filesystem to; it will belong to root."));
        }
        arguments << partitionPath;
        attempts = {arguments};
        break;
    }
    }

    // The wrong-flag retry below matches English getopt messages, and the log stays English.
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("LC_ALL"), QStringLiteral("C"));
    QString lastOutput;
    for (const QStringList &arguments : attempts) {
        QProcess process;
        process.setProgram(tool);
        process.setArguments(arguments);
        process.setProcessEnvironment(environment);
        process.setProcessChannelMode(QProcess::MergedChannels);
        process.start();
        if (!process.waitForStarted(10 * 1000)) {
            setRestoreError(
                error,
                displayError,
                restoreText(QT_TRANSLATE_NOOP(
                                "usbrestore::Backend",
                                "Could not run %1, the tool that formats the drive. Check that it is still "
                                "installed and that the system allows it to run, then try again."))
                    .arg(QFileInfo(tool).fileName()));
            return false;
        }
        if (!process.waitForFinished(15 * 60 * 1000)) {
            process.kill();
            process.waitForFinished(5 * 1000);
            setRestoreError(
                error,
                displayError,
                restoreText(
                    QT_TRANSLATE_NOOP(
                        "usbrestore::Backend",
                        "%1 did not finish formatting after 15 minutes and was stopped. The drive may be partly "
                        "formatted: unplug it, plug it back in and run the restore again."))
                    .arg(QFileInfo(tool).fileName()));
            return false;
        }

        lastOutput = QString::fromLocal8Bit(process.readAll()).trimmed();
        if (process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0) {
            reporter.detail(QStringLiteral("%1 %2").arg(tool, arguments.join(QLatin1Char(' '))));
            if (!lastOutput.isEmpty()) {
                reporter.detail(lastOutput);
            }
            return true;
        }

        reporter.detail(QStringLiteral("%1 %2 failed: %3").arg(tool, arguments.join(QLatin1Char(' ')), lastOutput));

        static const QStringList unknownOptionMarkers = {
            QStringLiteral("invalid option"),
            QStringLiteral("unrecognized option"),
            QStringLiteral("unknown option"),
            QStringLiteral("illegal option"),
        };
        bool looksLikeWrongFlag = false;
        for (const QString &marker : unknownOptionMarkers) {
            if (lastOutput.contains(marker, Qt::CaseInsensitive)) {
                looksLikeWrongFlag = true;
                break;
            }
        }
        if (!looksLikeWrongFlag) {
            break;
        }
    }

    setRestoreError(
        error,
        displayError,
        lastOutput.isEmpty()
            ? restoreText(QT_TRANSLATE_NOOP(
                              "usbrestore::Backend",
                              "%1 failed to format the new volume on %2. Unplug the drive, plug it back in "
                              "and run the restore again."))
                  .arg(QFileInfo(tool).fileName(), partitionPath)
            : restoreText(QT_TRANSLATE_NOOP(
                              "usbrestore::Backend",
                              "%1 failed to format the new volume on %2: %3\n\nUnplug the drive, plug it back in and "
                              "run the restore again."))
                  .arg(QFileInfo(tool).fileName(), partitionPath, lastOutput));
    return false;
}

namespace {

QString resolveFormatTool(FileSystemType fileSystem, QString *error, QString *displayError)
{
    const auto missing = [error, displayError](const RestoreMessage &message) {
        setRestoreError(error, displayError, message);
        return QString();
    };

    struct FormatTool {
        FileSystemType fileSystem;
        // The second name, where there is one, is an older package's.
        const char *names[2];
        const char *missing;
    };
    static const FormatTool tools[] = {
        {FileSystemType::ExFat,
         {"mkfs.exfat", "mkexfatfs"},
         QT_TRANSLATE_NOOP(
             "usbrestore::Backend",
             "mkfs.exfat was not found. Install exfatprogs (Debian/Ubuntu and Fedora: "
             "\"exfatprogs\", Arch: \"exfatprogs\") and try again.")},
        {FileSystemType::Fat32,
         {"mkfs.vfat", "mkfs.fat"},
         QT_TRANSLATE_NOOP("usbrestore::Backend", "mkfs.vfat was not found. Install dosfstools and try again.")},
        {FileSystemType::Ntfs,
         {"mkfs.ntfs", "mkntfs"},
         QT_TRANSLATE_NOOP(
             "usbrestore::Backend",
             "mkfs.ntfs was not found. Install ntfs-3g (Debian/Ubuntu: \"ntfs-3g\", "
             "Fedora: \"ntfsprogs\", Arch: \"ntfs-3g\") and try again.")},
        {FileSystemType::Ext4,
         {"mkfs.ext4", nullptr},
         QT_TRANSLATE_NOOP("usbrestore::Backend", "mkfs.ext4 was not found. Install e2fsprogs and try again.")},
    };

    for (const FormatTool &entry : tools) {
        if (entry.fileSystem != fileSystem) {
            continue;
        }
        for (const char *name : entry.names) {
            const QString tool = name ? findSystemExecutable(QString::fromLatin1(name)) : QString();
            if (!tool.isEmpty()) {
                return tool;
            }
        }
        return missing(restoreText(entry.missing));
    }
    return missing(restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "That filesystem is not supported.")));
}

} // namespace

bool canCreateFileSystemOn(FileSystemType fileSystem, const DiskInfo &disk, QString *reason, QString *displayReason)
{
    const auto refuse = [reason, displayReason](const RestoreMessage &text) {
        setRestoreError(reason, displayReason, text);
        return false;
    };

    switch (fileSystem) {
    case FileSystemType::ExFat:
    case FileSystemType::Ntfs:
    case FileSystemType::Ext4:
        return true;
    case FileSystemType::Fat32: {
        // The partition, not the disk, is what mkfs.vfat formats.
        const std::uint64_t length = calculateGptLayout(disk.size, disk.sectorSize).length;
        const std::uint64_t maximum = maximumMkfsFat32VolumeBytes(disk.sectorSize);
        const std::uint64_t minimum = minimumMkfsFat32VolumeBytes(disk.sectorSize);
        if (maximum == 0 || minimum == 0) {
            return refuse(
                restoreText(QT_TRANSLATE_NOOP(
                                "usbrestore::Backend", "A disk with %1-byte sectors cannot be formatted as FAT32."))
                    .arg(disk.sectorSize));
        }
        if (length > maximum) {
            return refuse(restoreText(QT_TRANSLATE_NOOP(
                                          "usbrestore::Backend",
                                          "FAT32 cannot address a volume larger than %1 with %2-byte sectors, and "
                                          "the rest of the drive would be left unused. Choose exFAT or NTFS."))
                              .arg(formatByteSizeMessage(maximum), disk.sectorSize));
        }
        if (length < minimum) {
            return refuse(restoreText(QT_TRANSLATE_NOOP(
                                          "usbrestore::Backend",
                                          "This drive is too small for a valid FAT32 filesystem; it needs at least "
                                          "%1. Choose exFAT."))
                              .arg(formatByteSizeMessage(minimum)));
        }
        return true;
    }
    }
    return refuse(restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "That filesystem is not supported.")));
}

bool formatAndRereadPartitionTable(
    const RestoreRequest &request,
    const QString &formatTool,
    std::uint64_t partitionStartSector,
    BlockDevice &device,
    LoopDevice &formatter,
    RestoreStepCounter &steps,
    RestoreReporter &reporter,
    std::uint64_t *diskSequence,
    QString *error,
    QString *displayError)
{
    reportPlannedStep(steps, reporter, RestoreStep::Format, request);
    if (!formatter.prepareForFormatting(error, displayError) ||
        !formatLinuxPartition(
            request.fileSystem,
            formatTool,
            formatter.path(),
            request.volumeLabel,
            partitionStartSector,
            reporter,
            error,
            displayError) ||
        !formatter.detach(error, displayError)) {
        formatter.detach(nullptr);
        // The new table is already on the disk; the kernel must not keep the old partitions over it.
        QString rereadError;
        if (!device.flush(&rereadError) || !device.rereadPartitionTable(&rereadError)) {
            reporter.detail(rereadError);
        }
        return false;
    }

    reportPlannedStep(steps, reporter, RestoreStep::RereadPartitionTable, request);
    if (!device.flush(error, displayError) || !device.rereadPartitionTable(error, displayError)) {
        return false;
    }
    // The instance the kernel just scanned the new table on; a media change earlier must not fail the restore.
    if (!device.diskSequence(diskSequence)) {
        setRestoreError(
            error,
            displayError,
            restoreText(QT_TRANSLATE_NOOP(
                            "usbrestore::Backend",
                            "The drive %1 was formatted, but it could not be re-identified afterwards. "
                            "Unplug it, plug it back in and check that it shows one new partition."))
                .arg(request.disk.deviceId));
        return false;
    }
    return true;
}

bool probeLinuxCapacity(
    BlockDevice &device, const DiskInfo &disk, RestoreReporter &reporter, QString *error, QString *displayError)
{
    const CapacityProbe probe = planCapacityProbe(disk.size, disk.sectorSize);
    if (probe.offsets.isEmpty()) {
        reporter.detail(QStringLiteral("Capacity check skipped: %1 is too small to probe").arg(disk.deviceId));
        return true;
    }
    QString ioError;
    QString ioDisplayError;
    CapacityProbeDevice calls;
    calls.write = [&](std::uint64_t offset, const QByteArray &block) {
        return device.writeAt(offset, block, &ioError, &ioDisplayError);
    };
    calls.flush = [&]() { return device.flush(&ioError, &ioDisplayError, BlockDevice::CacheInvalidation::Required); };
    calls.read = [&](std::uint64_t offset, QByteArray *block) {
        return device.readAt(offset, static_cast<qsizetype>(probe.blockBytes), block, &ioError, &ioDisplayError);
    };
    int lastQuarter = 0;
    calls.progress = [&](int done, int total) {
        const int quarter = done * 4 / total;
        if (quarter > lastQuarter && quarter < 4) {
            lastQuarter = quarter;
            reporter.detail(QStringLiteral("Capacity check %1% done").arg(quarter * 25));
        }
    };

    CapacityVerdict verdict;
    CapacityProbeFailure failure;
    if (!runCapacityProbe(probe, QRandomGenerator::system()->generate64(), calls, &verdict, &failure)) {
        failure.mediaError = isMediaErrorNumber(device.lastIoErrorNumber());
        reporter.detail(QStringLiteral("Capacity check stopped at byte %1: %2").arg(failure.offset).arg(ioError));
        setRestoreError(
            error,
            displayError,
            suggestsCounterfeit(failure)
                ? RestoreMessage{
                      capacityProbeIoRefusal(disk.deviceId, disk.size, failure, ioError),
                      capacityProbeIoRefusal(disk.deviceId, disk.size, failure, ioDisplayError.isEmpty() ? ioError : ioDisplayError, TextMode::Display)}
                : RestoreMessage{ioError, ioDisplayError.isEmpty() ? ioError : ioDisplayError});
        return false;
    }
    reporter.detail(QStringLiteral("Capacity check wrote and read back %1 blocks of %2 bytes: %3")
                        .arg(probe.offsets.size())
                        .arg(probe.blockBytes)
                        .arg(
                            verdict.genuine ? QStringLiteral("all intact")
                                            : QStringLiteral("%1 lost, %2 found under another offset")
                                                  .arg(verdict.lostBlocks)
                                                  .arg(verdict.misplacedBlocks)));
    if (!verdict.genuine) {
        setRestoreError(
            error,
            displayError,
            RestoreMessage{
                capacityProbeRefusal(disk.deviceId, disk.size, verdict),
                capacityProbeRefusal(disk.deviceId, disk.size, verdict, TextMode::Display)});
        return false;
    }
    return true;
}

bool waitForNewPartition(
    const QString &diskName,
    std::uint64_t diskSequence,
    int timeoutMs,
    RestoreReporter &reporter,
    QString *partitionPath,
    QString *error,
    QString *displayError)
{
    const QString path = devicePathFor(partitionNameFor(diskName, 1));
    QString lastError;
    QString lastDisplayError;
    bool appeared = false;
    QElapsedTimer timer;
    timer.start();
    qint64 lastWaitNote = 0;
    while (true) {
        if (QFileInfo::exists(path)) {
            appeared = true;
            // Reopened every attempt: a re-read can replace the node with a new device number.
            BlockDevice partition(path);
            if (partition.open(BlockDevice::Access::Inspect, &lastError, &lastDisplayError) &&
                partition.verifyPartitionOf(diskName, std::nullopt, &lastError, &lastDisplayError)) {
                if (!partition.verifyPartitionOf(diskName, diskSequence, error, displayError)) {
                    return false;
                }
                if (partitionPath) {
                    *partitionPath = path;
                }
                return true;
            }
        }
        if (timer.elapsed() >= timeoutMs) {
            break;
        }
        QThread::msleep(250);
        // Slow media can take tens of seconds, and silence reads as a stall.
        if (timer.elapsed() - lastWaitNote >= 5000) {
            lastWaitNote = timer.elapsed();
            reporter.detail(QStringLiteral("Still waiting for %1 (%2 s)").arg(path).arg(lastWaitNote / 1000));
        }
    }

    if (appeared) {
        if (error) {
            *error = lastError;
        }
        if (displayError) {
            *displayError = lastDisplayError;
        }
        return false;
    }
    setRestoreError(
        error,
        displayError,
        restoreText(QT_TRANSLATE_NOOP(
                        "usbrestore::Backend",
                        "The new partition did not appear on %1 within %2 seconds. Unplug the drive, "
                        "plug it back in and run the restore again."))
            .arg(devicePathFor(diskName), timeoutMs / 1000));
    return false;
}

bool performLinuxRestore(
    const RestoreRequest &request,
    RestoreReporter &reporter,
    RestoreResult *result,
    QString *error,
    QString *displayError)
{
    DiskInfo disk = request.disk;
    if (!checkRestoreError(
            error,
            displayError,
            [&](QString *text, TextMode mode) { return isSafeRestoreTarget(disk, request.guard, text, mode); }) ||
        !checkRestoreError(error, displayError, [&](QString *text, TextMode mode) {
            return checkVolumeLabel(request.volumeLabel, request.fileSystem, text, mode);
        })) {
        return false;
    }

    // Before anything is overwritten, so a missing mkfs leaves the disk intact.
    const QString formatTool = resolveFormatTool(request.fileSystem, error, displayError);
    if (formatTool.isEmpty()) {
        return false;
    }

    RestoreStepCounter steps(linuxRestorePlan());
    reportPlannedStep(steps, reporter, RestoreStep::VerifyDisk, request);
    DiskInfo currentDisk;
    if (!refreshUsbDisk(disk.deviceId, &currentDisk, error, DiskDetails::Restore, displayError)) {
        return false;
    }
    if (!checkRestoreError(
            error,
            displayError,
            [&](QString *text, TextMode mode) { return isSameRestoreTarget(disk, currentDisk, text, mode); }) ||
        !checkRestoreError(error, displayError, [&](QString *text, TextMode mode) {
            return isSafeRestoreTarget(currentDisk, request.guard, text, mode);
        })) {
        return false;
    }
    disk = currentDisk;

    // Repeats the GUI's check on the re-derived disk; a caller could skip the GUI.
    if (!checkRestoreError(
            error,
            displayError,
            [&](QString *text, TextMode mode) { return canCreatePartitionLayout(request.style, disk, text, mode); }) ||
        !canCreateFileSystemOn(request.fileSystem, disk, error, displayError)) {
        return false;
    }

    // Before unmounting, so a wrong device is caught after only a read-only open.
    reportPlannedStep(steps, reporter, RestoreStep::IdentifyDevice, request);
    {
        BlockDevice inspect(disk.deviceId);
        if (!inspect.open(BlockDevice::Access::Inspect, error, displayError) ||
            !inspect.verifyIdentity(disk, error, displayError)) {
            return false;
        }
    }

    if (reporter.cancelRequested()) {
        return false;
    }

    reportPlannedStep(steps, reporter, RestoreStep::Unmount, request);
    if (!unmountDisk(disk, reporter, error, displayError)) {
        return false;
    }

    // Retried because the desktop automounter can remount the stick between the
    // umount and the open, which O_EXCL then refuses.
    reportPlannedStep(steps, reporter, RestoreStep::OpenExclusive, request);
    BlockDevice device(disk.deviceId);
    QString openError;
    QString displayOpenError;
    bool opened = false;
    for (int attempt = 0; attempt < 3 && !opened; ++attempt) {
        if (attempt > 0) {
            reporter.detail(
                QStringLiteral("The drive is still in use; unmounting it and trying again (attempt %1 of 3)")
                    .arg(attempt + 1));
            if (!unmountDisk(disk, reporter, error, displayError)) {
                return false;
            }
            QThread::msleep(500);
        }
        openError.clear();
        opened = device.open(BlockDevice::Access::Exclusive, &openError, &displayOpenError);
    }
    if (!opened) {
        setRestoreError(error, displayError, {openError, displayOpenError});
        return false;
    }
    if (!device.verifyIdentity(disk, error, displayError)) {
        return false;
    }

    if (reporter.cancelRequested()) {
        return false;
    }

    PartitionTableRequest tableRequest;
    tableRequest.style = request.style;
    tableRequest.fileSystem = request.fileSystem;
    tableRequest.diskSize = disk.size;
    tableRequest.sectorSize = disk.sectorSize;
    tableRequest.layout = calculateGptLayout(disk.size, disk.sectorSize);
    tableRequest.diskGuid = randomGuid();
    tableRequest.partitionGuid = randomGuid();
    tableRequest.partitionName = request.volumeLabel;
    if (!checkRestoreError(error, displayError, [&](QString *text, TextMode mode) {
            return isWritablePartitionRequest(tableRequest, text, mode);
        })) {
        return false;
    }

    // Establish the formatter route before erasing; the exclusive loop claim prevents
    // an automounter from mounting an old filesystem exposed by this mapping.
    LoopDevice formatter;
    if (!formatter.configure(
            device.descriptor(),
            tableRequest.layout.startOffset,
            tableRequest.layout.length,
            disk.sectorSize,
            error,
            displayError)) {
        return false;
    }
    if (reporter.cancelRequested()) {
        return false;
    }
    if (!device.verifyIdentity(disk, error, displayError)) {
        return false;
    }

    // No cancellation past here: a half-written table is worse than a finished one.
    reportPlannedStep(steps, reporter, RestoreStep::ProbeCapacity, request);
    if (!probeLinuxCapacity(device, disk, reporter, error, displayError)) {
        return false;
    }

    reportPlannedStep(steps, reporter, RestoreStep::ClearSignatures, request);
    const SignatureClearRange clear = signatureClearRange(disk.size, disk.sectorSize);
    if (clear.bytes == 0) {
        setRestoreError(
            error,
            displayError,
            restoreText(QT_TRANSLATE_NOOP(
                            "usbrestore::Backend",
                            "%1 reports too little space to clear its old partition signatures. Unplug the drive, "
                            "plug it back "
                            "in and select it again; if it still reports a tiny size, the drive is damaged."))
                .arg(disk.deviceId));
        return false;
    }
    if (!device.writeZeros(0, clear.bytes, clear.sectorSize, error, displayError) ||
        !device.writeZeros(clear.tailOffset, clear.bytes, clear.sectorSize, error, displayError)) {
        return false;
    }

    reportPlannedStep(steps, reporter, RestoreStep::WritePartitionTable, request);
    if (request.style == PartitionStyle::Gpt) {
        if (!device.writeAt(0, buildGptPrimary(tableRequest), error, displayError) ||
            !device.writeAt(gptBackupOffset(tableRequest), buildGptBackup(tableRequest), error, displayError)) {
            return false;
        }
    } else {
        if (!device.writeAt(0, buildMbr(tableRequest), error, displayError)) {
            return false;
        }
    }

    if (!device.flush(error, displayError)) {
        return false;
    }
    std::uint64_t diskSequence = 0;
    if (!formatAndRereadPartitionTable(
            request,
            formatTool,
            tableRequest.layout.startOffset / disk.sectorSize,
            device,
            formatter,
            steps,
            reporter,
            &diskSequence,
            error,
            displayError)) {
        return false;
    }
    // udev will not create the partition node while the disk is held exclusively.
    device.close();

    reportPlannedStep(steps, reporter, RestoreStep::WaitForPartition, request);
    QString partitionPath;
    if (!waitForNewPartition(
            QFileInfo(disk.deviceId).fileName(),
            diskSequence,
            NewPartitionTimeoutMs,
            reporter,
            &partitionPath,
            error,
            displayError)) {
        return false;
    }

    reportPlannedStep(steps, reporter, RestoreStep::Complete, request);
    if (result) {
        // Not mounted here: a root mount would leave a volume the user cannot write to.
        result->location = partitionPath;
    }
    return true;
}

} // namespace usbrestore
