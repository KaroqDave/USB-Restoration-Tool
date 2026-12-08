#include "linux/linux_disk_service.h"
#include "linux/linux_restore.h"
#include "platform/app_folder.h"
#include "platform/logger.h"
#include "linux/linux_device_watch.h"
#include "linux/block_device.h"
#include "linux/linux_enumerate.h"
#include "core/partition_table.h"
#include "core/safety.h"
#include "platform/translations.h"

#include <QCoreApplication>
#include <QFile>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <fcntl.h>
#include <sys/ioctl.h>
// Older glibc mount enums must precede the kernel's mount-flag macros.
#include <sys/mount.h>
#include <sys/stat.h>
#include <linux/fs.h>
#include <linux/loop.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

using namespace usbrestore;

namespace {
constexpr qint64 MiB = 1024 * 1024;
struct Reporter : RestoreReporter {
    int steps = 0;
    QStringList diagnostics;
    void step(const RestoreMessage &) override { ++steps; }
    void detail(const QString &message) override { diagnostics.append(message); }
    bool cancelRequested() const override { return false; }
};

bool loopIsDetached(const QString &path)
{
    BlockDevice device(path);
    if (!device.open(BlockDevice::Access::Inspect)) {
        return false;
    }
    struct loop_info64 info = {};
    return ::ioctl(device.descriptor(), LOOP_GET_STATUS64, &info) < 0 && errno == ENXIO;
}

QString systemTool(const QString &name)
{
    for (const auto &directory : {QStringLiteral("/usr/sbin/"), QStringLiteral("/sbin/")}) {
        if (QFile::exists(directory + name)) {
            return directory + name;
        }
    }
    return {};
}

// Stands in for the USB disk: LoopDevice never scans partitions, but a restore relies on the scan.
int attachScanningLoop(int backing, int sectorSize, QString *path)
{
    const int control = ::open("/dev/loop-control", O_RDWR | O_CLOEXEC);
    const int number = control < 0 ? -1 : ::ioctl(control, LOOP_CTL_GET_FREE);
    if (control >= 0) {
        ::close(control);
    }
    if (number < 0) {
        return -1;
    }
    *path = QStringLiteral("/dev/loop%1").arg(number);
    const int fd = ::open(path->toLocal8Bit().constData(), O_RDWR | O_CLOEXEC);
    struct loop_config config = {};
    config.fd = static_cast<quint32>(backing);
    config.block_size = static_cast<quint32>(sectorSize);
    config.info.lo_flags = LO_FLAGS_PARTSCAN | LO_FLAGS_AUTOCLEAR;
    if (fd >= 0 && ::ioctl(fd, LOOP_CONFIGURE, &config) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

// The literal's embedded NULs included, its terminating one not.
template <qsizetype N> QByteArray bytes(const char (&text)[N])
{
    return QByteArray(text, N - 1);
}

// In 512-byte units whatever the sector size, as sysfs reports it.
quint64 firstPartitionStart(const QString &diskPath)
{
    const QString name = QFileInfo(diskPath).fileName();
    QFile start(QStringLiteral("/sys/block/%1/%1p1/start").arg(name));
    return start.open(QIODevice::ReadOnly) ? start.readAll().trimmed().toULongLong() : 0;
}

PartitionTableRequest mbrTable(qint64 diskSize, int sectorSize, const GptLayout &layout)
{
    PartitionTableRequest table;
    table.style = PartitionStyle::Mbr;
    table.diskSize = static_cast<std::uint64_t>(diskSize);
    table.sectorSize = static_cast<quint32>(sectorSize);
    table.layout = layout;
    table.diskGuid = QByteArray(16, '\x5a');
    return table;
}
} // namespace

class LinuxTests : public QObject {
    Q_OBJECT
  private slots:
    void initTestCase() { QLocale::setDefault(QLocale::c()); }

    void translatesNativeErrorsWhileKeepingEnglishDiagnostics()
    {
        Translations translations;
        QVERIFY(translations.load(Language::German));
        const QLocale locale;
        const RestoreMessage context = restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Could not write to %1"))
                                           .arg(QStringLiteral("/dev/example"));
        const auto message = deviceErrorMessage(context, EIO);
        QVERIFY(message.english.contains(QStringLiteral("the drive stopped answering")));
        QVERIFY(message.display.contains(QStringLiteral("das Laufwerk antwortet nicht mehr")));
        for (const auto &text : {message.english, message.display}) {
            QVERIFY(text.contains(QStringLiteral("/dev/example")));
            QVERIFY(text.contains(QStringLiteral("errno %1").arg(EIO)));
        }
        const auto loop = loopErrorMessage(
            context, EBUSY, restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Try the restore again")));
        QVERIFY(loop.display.contains(QStringLiteral("Loop-Treiber")));
        QVERIFY(loop.english.contains(QStringLiteral("loop driver")));
        const RestoreMessage percentContext =
            restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Could not unmount %1"))
                .arg(QStringLiteral("/run/media/user/%2-%3-%4"));
        const auto percentError = deviceErrorMessage(percentContext, EIO);
        for (const auto &text : {percentError.english, percentError.display}) {
            QVERIFY2(text.contains(QStringLiteral("/run/media/user/%2-%3-%4")), qPrintable(text));
            QVERIFY2(text.contains(QStringLiteral("errno %1").arg(EIO)), qPrintable(text));
        }
        DiskInfo oversizedFat32;
        oversizedFat32.size = 4ull * 1024 * 1024 * 1024 * 1024;
        oversizedFat32.sectorSize = 512;
        QString english, display;
        QVERIFY(!canCreateFileSystemOn(FileSystemType::Fat32, oversizedFat32, &english, &display));
        QVERIFY2(english.contains(QStringLiteral("512-byte sectors")), qPrintable(english));
        QVERIFY2(display.contains(QStringLiteral("Sektoren von 512 Byte")), qPrintable(display));
        // Sizes read as in every other message, not QLocale's "2 TiB".
        QVERIFY2(english.contains(QStringLiteral("larger than 2.00 TB")), qPrintable(english));
        QVERIFY2(display.contains(QStringLiteral("über 2,00 TB")), qPrintable(display));
        QVERIFY2(
            !display.contains(QStringLiteral("%1")) && !display.contains(QStringLiteral("%2")), qPrintable(display));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        BlockDevice missing(dir.filePath(QStringLiteral("missing-device")));
        QVERIFY(!missing.open(BlockDevice::Access::Inspect, &english, &display));
        QVERIFY(english.startsWith(QStringLiteral("Could not open ")));
        QVERIFY(display.contains(QStringLiteral("konnte nicht geöffnet werden")));
        QVERIFY(!missing.verifyIdentity({}, &english, &display));
        QVERIFY(english.contains(QStringLiteral("not open")));
        QVERIFY(display.contains(QStringLiteral("nicht geöffnet")));
        RestoreRequest request;
        request.disk.deviceId = dir.filePath(QStringLiteral("never-opened"));
        request.disk.busType = UsbBusType;
        request.disk.size = 32ull * 1024 * 1024 * 1024;
        request.disk.isReadOnly = true;
        Reporter reporter;
        QVERIFY(!performLinuxRestore(request, reporter, nullptr, &english, &display));
        QVERIFY(english.contains(QStringLiteral("read-only")));
        QVERIFY(display.contains(QStringLiteral("schreibgeschützt")));
        QCOMPARE(reporter.steps, 0);
        QCOMPARE(QLocale(), locale);
    }

    // The GUI normalizes and checks the label, but the backend must not depend on that.
    void refusesAnUnusableLabelBeforeAnyStep()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        RestoreRequest request;
        request.disk.deviceId = dir.filePath(QStringLiteral("never-opened"));
        request.disk.busType = UsbBusType;
        request.disk.size = 32ull * 1024 * 1024 * 1024;
        request.fileSystem = FileSystemType::Fat32;
        request.volumeLabel = QStringLiteral("lowercase");
        Reporter reporter;
        QString english;
        QVERIFY(!performLinuxRestore(request, reporter, nullptr, &english));
        QVERIFY2(english.contains(QStringLiteral("letters A to Z")), qPrintable(english));
        QCOMPARE(reporter.steps, 0);
    }

    void translatesThePrivilegeHint()
    {
        Translations translations;
        QVERIFY(translations.load(Language::German));
        const QString hint = LinuxDiskService().privilegeHint();
        QCOMPARE(
            hint,
            QStringLiteral(
                "USB Restoration Tool kann keine Berechtigung erhalten, um USB-Laufwerke wiederherzustellen.\n\n"
                "Installieren Sie das Programm, damit es beim Start einer Wiederherstellung nach Berechtigung fragen "
                "kann, oder starten Sie es erneut mit sudo:\n\n"
                "    sudo %1")
                .arg(QCoreApplication::applicationFilePath()));
    }

    void capturesErrnoBeforeTranslatingDeviceAndLoopErrors()
    {
        class ErrnoTranslator : public QTranslator {
          public:
            bool isEmpty() const override { return false; }
            QString translate(const char *, const char *source, const char *, int) const override
            {
                errno = ENOSPC;
                return QString::fromUtf8(source);
            }
        } translator;
        QVERIFY(QCoreApplication::installTranslator(&translator));
        const auto remove = qScopeGuard([&]() { QCoreApplication::removeTranslator(&translator); });
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QString english, display;
        BlockDevice missing(dir.filePath(QStringLiteral("missing-device")));
        QVERIFY(!missing.open(BlockDevice::Access::Inspect, &english, &display));
        for (const auto &text : {english, display}) {
            QVERIFY2(text.contains(QStringLiteral("errno %1").arg(ENOENT)), qPrintable(text));
        }
        LoopDevice loop;
        QVERIFY(!loop.configure(-1, 0, MiB, 512, &english, &display));
        for (const auto &text : {english, display}) {
            QVERIFY2(text.contains(QStringLiteral("errno %1").arg(EBADF)), qPrintable(text));
        }
    }

    void clearsOnlyRequestedImageRange_data()
    {
        QTest::addColumn<int>("sectorSize");
        QTest::newRow("512") << 512;
        QTest::newRow("4096") << 4096;
    }

    void clearsOnlyRequestedImageRange()
    {
        QFETCH(int, sectorSize);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("image"));
        QFile image(path);
        QVERIFY(image.open(QIODevice::ReadWrite));
        const qint64 clearBytes = 4 * MiB + sectorSize;
        const QByteArray marker(sectorSize, '\x5a');
        const QByteArray contents(clearBytes + 2 * sectorSize, '\x5a');
        QCOMPARE(image.write(contents), contents.size());
        QVERIFY(image.flush());

        BlockDevice device(path);
        QString error;
        QVERIFY2(device.open(BlockDevice::Access::Exclusive, &error), qPrintable(error));
        QVERIFY(!device.writeZeros(sectorSize + 1, clearBytes, sectorSize, &error));
        QVERIFY(image.seek(0));
        QCOMPARE(image.readAll(), contents);
        QVERIFY2(device.writeZeros(sectorSize, clearBytes, sectorSize, &error), qPrintable(error));
        QVERIFY2(device.flush(&error), qPrintable(error));
        device.close();

        QVERIFY(image.seek(0));
        QCOMPARE(image.read(sectorSize), marker);
        QCOMPARE(image.read(clearBytes), QByteArray(clearBytes, '\0'));
        QCOMPARE(image.readAll(), marker);
    }

    void keepsIdentityAndMountedPartitionsInRestoreScan_data()
    {
        QTest::addColumn<int>("sectorSize");
        QTest::newRow("512") << 512;
        QTest::newRow("4096") << 4096;
    }

    void keepsIdentityAndMountedPartitionsInRestoreScan()
    {
        if (!qEnvironmentVariableIsSet("USBRESTORE_TEST_LOOP")) {
            QSKIP("Set USBRESTORE_TEST_LOOP=1 and run as root for disposable-image loop tests.");
        }
        QVERIFY(::geteuid() == 0);
        QFETCH(int, sectorSize);
        constexpr qint64 DiskBytes = 64 * MiB;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile image(dir.filePath(QStringLiteral("image")));
        QVERIFY(image.open(QIODevice::ReadWrite));
        QVERIFY(image.resize(DiskBytes));
        const GptLayout layout = calculateGptLayout(DiskBytes, sectorSize);
        const QByteArray table = buildMbr(mbrTable(DiskBytes, sectorSize, layout));
        QCOMPARE(image.write(table), table.size());
        QVERIFY(image.flush());

        QString diskPath;
        const int fd = attachScanningLoop(image.handle(), sectorSize, &diskPath);
        QVERIFY(fd >= 0);
        const auto release = qScopeGuard([fd]() {
            ::ioctl(fd, LOOP_CLR_FD, 0);
            ::close(fd);
        });
        const QString partitionPath = diskPath + QStringLiteral("p1");
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(partitionPath), 3000);
        QProcess::execute(QStringLiteral("udevadm"), {QStringLiteral("settle")});
        Reporter reporter;
        QString error;
        const QString tool = systemTool(QStringLiteral("mkfs.ext4"));
        QVERIFY(!tool.isEmpty());
        QVERIFY2(
            formatLinuxPartition(
                FileSystemType::Ext4,
                tool,
                partitionPath,
                QStringLiteral("USB"),
                layout.startOffset / sectorSize,
                reporter,
                &error),
            qPrintable(error));
        const QString mountPath = dir.filePath(QStringLiteral("mounted"));
        QVERIFY(QDir().mkdir(mountPath));
        QCOMPARE(
            ::mount(
                partitionPath.toLocal8Bit().constData(),
                mountPath.toLocal8Bit().constData(),
                "ext4",
                MS_RDONLY | MS_NODEV | MS_NOSUID | MS_NOEXEC,
                nullptr),
            0);
        const auto unmount = qScopeGuard([mountPath]() { ::umount(mountPath.toLocal8Bit().constData()); });

        const QString name = QFileInfo(diskPath).fileName();
        const DiskInfo display = diskInfoFor(name);
        DiskInfo restore = diskInfoFor(name, DiskDetails::Restore);
        QCOMPARE(display.partitionStyle, static_cast<quint16>(PartitionStyle::Mbr));
        QCOMPARE(restore.partitionStyle, static_cast<quint16>(PartitionStyle::Unknown));
        QVERIFY(restore.labels.isEmpty());
        QVERIFY(restore.fileSystems.isEmpty());
        QCOMPARE(restore.deviceId, display.deviceId);
        QCOMPARE(restore.busType, display.busType);
        QCOMPARE(restore.size, display.size);
        QCOMPARE(restore.sectorSize, display.sectorSize);
        QCOMPARE(restore.name, display.name);
        QCOMPARE(restore.path, display.path);
        QCOMPARE(restore.uniqueId, display.uniqueId);
        QCOMPARE(restore.serialNumber, display.serialNumber);
        QVERIFY(restore.deviceSequence == display.deviceSequence);
        QCOMPARE(restore.isReadOnly, display.isReadOnly);
        QCOMPARE(restore.isOffline, display.isOffline);
        QCOMPARE(restore.isBoot, display.isBoot);
        QCOMPARE(restore.isSystem, display.isSystem);
        QCOMPARE(restore.mountPoints, display.mountPoints);
        QVERIFY(restore.mountPoints.contains(mountPath));
        QVERIFY2(isSameRestoreTarget(display, restore, &error), qPrintable(error));
        QVERIFY(!isSafeRestoreTarget(restore, RestoreGuard(), &error));
        QVERIFY(error.contains(QStringLiteral("bus")));

        // Only the test's copy gains a USB bus, to exercise the mount refusal after the loop's bus refusal.
        restore.busType = UsbBusType;
        RestoreGuard guard;
        QVERIFY(isSafeRestoreTarget(restore, guard));
        guard.mountPoints = {mountPath};
        QVERIFY(!isSafeRestoreTarget(restore, guard, &error));
        QVERIFY(error.contains(QStringLiteral("protected")));
    }

    void rejectsInvalidBackingBeforeAllocatingLoop()
    {
        LoopDevice loop;
        QString error;
        QVERIFY(!loop.configure(-1, MiB, MiB, 512, &error));
        QVERIFY(error.contains(QStringLiteral("Try the restore again")));
        QVERIFY(error.endsWith(QStringLiteral(".")));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile file(dir.filePath(QStringLiteral("image")));
        QVERIFY(file.open(QIODevice::ReadWrite));
        QVERIFY(file.resize(MiB));
        QVERIFY(!loop.configure(file.handle(), MiB, MiB, 512, &error));
        QVERIFY(error.contains(QStringLiteral("outside")));
    }

    void recognisesBlockDeviceUevents_data()
    {
        QTest::addColumn<QByteArray>("message");
        QTest::addColumn<bool>("block");
        const QByteArray kernelDisk = bytes(
            "add@/devices/virtual/block/loop3\0ACTION=add\0"
            "DEVPATH=/devices/virtual/block/loop3\0SUBSYSTEM=block\0DEVNAME=loop3\0");
        QTest::newRow("kernel-block") << kernelDisk << true;
        QTest::newRow("kernel-usb") << bytes("add@/devices/usb1\0ACTION=add\0SUBSYSTEM=usb\0") << false;
        QByteArray udev = bytes("libudev\0");
        udev.append(QByteArray(32, '\x07'));
        udev.append(bytes("ACTION=change\0SUBSYSTEM=block\0DEVTYPE=disk\0"));
        QTest::newRow("udev-block") << udev << true;
        QTest::newRow("last-pair-unterminated") << bytes("ACTION=add\0SUBSYSTEM=block") << true;
        QTest::newRow("value-prefix") << bytes("SUBSYSTEM=blockdev\0") << false;
        QTest::newRow("key-suffix") << bytes("XSUBSYSTEM=block\0") << false;
        QTest::newRow("empty") << QByteArray() << false;
    }

    void recognisesBlockDeviceUevents()
    {
        QFETCH(QByteArray, message);
        QFETCH(bool, block);
        QCOMPARE(isBlockDeviceUevent(message), block);
    }

    void reportsDiskAndMountChanges()
    {
        if (!qEnvironmentVariableIsSet("USBRESTORE_TEST_LOOP")) {
            QSKIP("Set USBRESTORE_TEST_LOOP=1 and run as root for disposable-image loop tests.");
        }
        QVERIFY(::geteuid() == 0);
        int changes = 0;
        const auto watch = watchLinuxDevices([&changes]() { ++changes; });
        QVERIFY(watch);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile image(dir.filePath(QStringLiteral("image")));
        QVERIFY(image.open(QIODevice::ReadWrite));
        QVERIFY(image.resize(8 * MiB));
        QString diskPath;
        const int fd = attachScanningLoop(image.handle(), 512, &diskPath);
        QVERIFY(fd >= 0);
        {
            const auto release = qScopeGuard([fd]() {
                ::ioctl(fd, LOOP_CLR_FD, 0);
                ::close(fd);
            });
            QTRY_VERIFY_WITH_TIMEOUT(changes > 0, 5000);
        }

        changes = 0;
        const QString mountPoint = dir.filePath(QStringLiteral("mnt"));
        QVERIFY(QDir().mkpath(mountPoint));
        QCOMPARE(::mount("tmpfs", mountPoint.toLocal8Bit().constData(), "tmpfs", 0, "size=1m"), 0);
        const auto unmount = qScopeGuard([&mountPoint]() { ::umount(mountPoint.toLocal8Bit().constData()); });
        QTRY_VERIFY_WITH_TIMEOUT(changes > 0, 5000);
    }

    // An unplugged or busy drive must not be called counterfeit; only errors the drive returns are.
    void tellsMediaErrorsFromAMissingOrHeldDevice()
    {
        for (const int code : {EIO, ENOSPC, EREMOTEIO, ENODATA}) {
            QVERIFY2(isMediaErrorNumber(code), qPrintable(QString::number(code)));
        }
        for (const int code : {0, ENODEV, ENXIO, EBUSY, EACCES, EPERM, EROFS, EBADF, EINVAL}) {
            QVERIFY2(!isMediaErrorNumber(code), qPrintable(QString::number(code)));
        }
    }

    void refusesToVerifyCapacityWhenTheReadCacheCannotBeCleared()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile image(dir.filePath(QStringLiteral("image")));
        QVERIFY(image.open(QIODevice::ReadWrite));
        QVERIFY(image.resize(8 * MiB));
        image.close();

        // A regular file accepts writes and fsync but does not support BLKFLSBUF.
        BlockDevice device(image.fileName());
        QString error;
        QVERIFY2(device.open(BlockDevice::Access::Exclusive, &error), qPrintable(error));
        DiskInfo disk;
        disk.deviceId = image.fileName();
        disk.size = 8 * MiB;
        disk.sectorSize = 512;
        Reporter reporter;
        QVERIFY(!probeLinuxCapacity(device, disk, reporter, &error));
        QVERIFY2(error.contains(QStringLiteral("Could not clear the read cache")), qPrintable(error));
        QVERIFY(device.flush());
    }

    // As root, in a folder its user owns, the app must not be redirected or leave files only root
    // can delete.
    void guardsTheAppFolderWhenRunningAsRoot()
    {
        if (::geteuid() != 0) {
            QSKIP("Only root refuses folders others can write to.");
        }
        QTemporaryDir parent;
        QVERIFY(parent.isValid());
        const QString folder = parent.filePath(QStringLiteral("app"));
        QVERIFY(QDir().mkpath(folder));
        setAppFolderForTesting(folder);
        const auto restore = qScopeGuard([]() { setAppFolderForTesting(QString()); });

        QCOMPARE(::chmod(QFile::encodeName(folder).constData(), 0777), 0);
        QVERIFY(!canWriteInAppFolder());
        QCOMPARE(::chmod(QFile::encodeName(folder).constData(), 0755), 0);
        // Still root's, like /usr/bin for an installed package.
        QVERIFY(!canWriteInAppFolder());
        constexpr uid_t Nobody = 65534;
        QCOMPARE(::chown(QFile::encodeName(folder).constData(), Nobody, Nobody), 0);
        QVERIFY(canWriteInAppFolder());

        const QString target = parent.filePath(QStringLiteral("target"));
        QFile original(target);
        QVERIFY(original.open(QIODevice::WriteOnly));
        QCOMPARE(original.write("keep"), 4);
        original.close();
        const QString logPath = QDir(folder).filePath(QStringLiteral("usb-restoration-tool.log"));
        QVERIFY(QFile::link(target, logPath));
        {
            Logger logger;
            logger.log(QStringLiteral("Redirected?"));
            QVERIFY(!logger.isOpen());
        }
        QVERIFY(original.open(QIODevice::ReadOnly));
        QCOMPARE(original.readAll(), QByteArray("keep"));
        original.close();

        QVERIFY(QFile::remove(logPath));
        {
            Logger logger;
            logger.log(QStringLiteral("Kept"));
            QVERIFY(logger.isOpen());
        }
        struct stat logStat = {};
        QCOMPARE(::lstat(QFile::encodeName(logPath).constData(), &logStat), 0);
        QCOMPARE(logStat.st_uid, Nobody);
    }

    void passesAGenuineDriveThroughTheCapacityProbe()
    {
        if (!qEnvironmentVariableIsSet("USBRESTORE_TEST_LOOP")) {
            QSKIP("Set USBRESTORE_TEST_LOOP=1 and run as root for disposable-image loop tests.");
        }
        QVERIFY(::geteuid() == 0);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile image(dir.filePath(QStringLiteral("image")));
        QVERIFY(image.open(QIODevice::ReadWrite));
        QVERIFY(image.resize(64 * MiB));
        QString diskPath;
        const int fd = attachScanningLoop(image.handle(), 512, &diskPath);
        QVERIFY(fd >= 0);
        const auto release = qScopeGuard([fd]() {
            ::ioctl(fd, LOOP_CLR_FD, 0);
            ::close(fd);
        });

        BlockDevice device(diskPath);
        QString error;
        QVERIFY2(device.open(BlockDevice::Access::Exclusive, &error), qPrintable(error));
        DiskInfo disk;
        disk.deviceId = diskPath;
        disk.size = 64 * MiB;
        disk.sectorSize = 512;
        Reporter reporter;
        QVERIFY2(probeLinuxCapacity(device, disk, reporter, &error), qPrintable(error));
        const QString log = reporter.diagnostics.join(QLatin1Char('\n'));
        QVERIFY2(log.contains(QStringLiteral("all intact")), qPrintable(log));
        // Through the O_DIRECT twin, not one O_SYNC flush per block.
        QVERIFY2(!log.contains(QStringLiteral("writes synchronously")), qPrintable(log));
    }

    // A 64 MiB device-mapper drive holding only 32 MiB. Its second half either maps back onto the
    // first, as a wrapping controller does, or fails every access, as others do.
    void refusesACounterfeitDriveThroughTheCapacityProbe_data()
    {
        QTest::addColumn<QString>("secondHalf");
        QTest::newRow("wraps") << QStringLiteral("linear %2 0");
        QTest::newRow("fails") << QStringLiteral("error");
    }

    void refusesACounterfeitDriveThroughTheCapacityProbe()
    {
        QFETCH(QString, secondHalf);
        if (!qEnvironmentVariableIsSet("USBRESTORE_TEST_LOOP")) {
            QSKIP("Set USBRESTORE_TEST_LOOP=1 and run as root for disposable-image loop tests.");
        }
        QVERIFY(::geteuid() == 0);
        const QString dmsetup = systemTool(QStringLiteral("dmsetup"));
        if (dmsetup.isEmpty()) {
            QSKIP("dmsetup is not installed.");
        }
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile image(dir.filePath(QStringLiteral("image")));
        QVERIFY(image.open(QIODevice::ReadWrite));
        QVERIFY(image.resize(32 * MiB));
        QString loopPath;
        const int fd = attachScanningLoop(image.handle(), 512, &loopPath);
        QVERIFY(fd >= 0);
        const auto release = qScopeGuard([fd]() {
            ::ioctl(fd, LOOP_CLR_FD, 0);
            ::close(fd);
        });

        const QString name = QStringLiteral("usbrestore-fake-%1").arg(::getpid());
        const QString half = QString::number(32 * MiB / 512);
        QProcess create;
        create.start(dmsetup, {QStringLiteral("create"), name});
        QVERIFY(create.waitForStarted());
        create.write(QStringLiteral("0 %1 linear %2 0\n%1 %1 ")
                         .append(secondHalf)
                         .append(QLatin1Char('\n'))
                         .arg(half, loopPath)
                         .toLatin1());
        create.closeWriteChannel();
        QVERIFY(create.waitForFinished(15000));
        if (create.exitCode() != 0) {
            QSKIP(qPrintable(QStringLiteral("device-mapper is unavailable: %1")
                                 .arg(QString::fromLocal8Bit(create.readAllStandardError()).trimmed())));
        }
        // udev probes the device after the test closes it; removing it mid-probe is refused as busy.
        const auto remove = qScopeGuard([&dmsetup, &name]() {
            QProcess::execute(QStringLiteral("udevadm"), {QStringLiteral("settle")});
            QProcess::execute(dmsetup, {QStringLiteral("remove"), QStringLiteral("--retry"), name});
        });
        const QString fakePath = QStringLiteral("/dev/mapper/") + name;
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(fakePath), 5000);

        QString error;
        {
            BlockDevice device(fakePath);
            QVERIFY2(device.open(BlockDevice::Access::Exclusive, &error), qPrintable(error));
            QCOMPARE(device.sizeInBytes(), std::uint64_t(64 * MiB));
            DiskInfo disk;
            disk.deviceId = fakePath;
            disk.size = 64 * MiB;
            disk.sectorSize = 512;
            Reporter reporter;
            QVERIFY(!probeLinuxCapacity(device, disk, reporter, &error));
        }
        QVERIFY2(error.contains(QStringLiteral("counterfeit"), Qt::CaseInsensitive), qPrintable(error));
        QVERIFY2(error.contains(formatByteSize(32 * MiB)), qPrintable(error));
        QVERIFY2(error.contains(QStringLiteral("no longer intact")), qPrintable(error));
    }

    // The errno a syscall reports is not what the person holding the drive needs.
    void explainsDeviceFailuresInPlainLanguage()
    {
        const QString busy = deviceErrorMessage(QStringLiteral("Could not open /dev/sdb"), EBUSY).english;
        QVERIFY(busy.startsWith(QStringLiteral("Could not open /dev/sdb: another program still has it open")));
        QVERIFY(busy.contains(QStringLiteral("unmount every partition")));

        // A worn stick that turns read-only fails writes with EPERM; the advice is not about privileges.
        for (const int code : {EPERM, EACCES, EROFS}) {
            const QString readOnly = deviceErrorMessage(QStringLiteral("Could not write to /dev/sdb"), code).english;
            QVERIFY(readOnly.contains(QStringLiteral("write-protect switch")));
            QVERIFY(readOnly.contains(QStringLiteral("read-only")));
            QVERIFY(!readOnly.contains(QStringLiteral("root")));
        }

        const QString gone = deviceErrorMessage(QStringLiteral("Could not write to /dev/sdb"), ENXIO).english;
        QVERIFY(gone.contains(QStringLiteral("no longer there")));
        QVERIFY(gone.contains(QStringLiteral("Plug it back in")));

        QVERIFY(deviceErrorMessage(QStringLiteral("Could not write to /dev/sdb"), ENOSPC)
                    .english.contains(QStringLiteral("smaller than it claims")));

        // Anything not mapped above still reports strerror() so no cause is hidden, and still says what to do.
        const QString other = deviceErrorMessage(QStringLiteral("Could not open /dev/sdb"), ETIMEDOUT).english;
        QVERIFY(other.contains(QString::fromLocal8Bit(std::strerror(ETIMEDOUT))));
        QVERIFY(other.contains(QStringLiteral("plug it back in")));

        // The errno comes before the advice, and every message ends as a sentence.
        for (const int code : {EBUSY, EPERM, EACCES, EROFS, EIO, ENXIO, ENODEV, ENOSPC, ETIMEDOUT}) {
            const QString text = deviceErrorMessage(QStringLiteral("Could not write to /dev/sdb"), code).english;
            QVERIFY2(text.contains(QStringLiteral("(errno %1). ").arg(code)), qPrintable(text));
            QVERIFY2(text.endsWith(QLatin1Char('.')), qPrintable(text));
        }
    }

    // Loop mapping failures belong to the kernel loop driver, not the USB stick.
    void explainsLoopFailuresInPlainLanguage()
    {
        const QString noLoop =
            loopErrorMessage(
                QStringLiteral("Could not reach the Linux loop driver at /dev/loop-control, which formatting needs"),
                ENODEV,
                QStringLiteral("Make sure the loop module is loaded (modprobe loop) and try again"))
                .english;
        QCOMPARE(
            noLoop,
            QStringLiteral(
                "Could not reach the Linux loop driver at /dev/loop-control, which formatting needs: the loop driver "
                "is not available (errno %1). Make sure the loop module is loaded (modprobe loop) and try again.")
                .arg(ENODEV));

        const QString busyLoop =
            loopErrorMessage(
                QStringLiteral("Could not set up the temporary area used to format the drive"),
                EBUSY,
                QStringLiteral(
                    "Close other disk tools that may be holding loop devices, such as GNOME Disks, and try again"))
                .english;
        QVERIFY(busyLoop.contains(QStringLiteral("loop driver is busy")));
        QVERIFY(!busyLoop.contains(QStringLiteral("another program still has it open")));

        // The write underneath the mapping reached the drive, so EIO is the one case that blames it.
        const QString failedWrite = loopErrorMessage(
                                        QStringLiteral("Could not finish writing the new volume to the drive"),
                                        EIO,
                                        QStringLiteral("Unplug the drive, plug it back in and try again"))
                                        .english;
        QVERIFY(failedWrite.contains(QStringLiteral("the drive failed while writing")));
        QVERIFY(!failedWrite.contains(QStringLiteral("loop")));
    }

    // mkfs fails for its own reasons too, so its failure says nothing about the drive.
    void reportsFormatterFailuresWithoutDiagnosingDriveDamage()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString tool = dir.filePath(QStringLiteral("mkfs-test"));
        const QString partitionPath = dir.filePath(QStringLiteral("volume"));
        const QString diagnostic = QStringLiteral("Unsupported feature in formatter configuration");
        Reporter reporter;
        Translations translations;
        QVERIFY(translations.load(Language::German));

        for (const bool withOutput : {true, false}) {
            reporter.diagnostics.clear();
            QFile script(tool);
            QVERIFY(script.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QByteArray contents = "#!/bin/sh\n";
            if (withOutput) {
                contents += "printf '%s\\n' '" + diagnostic.toUtf8() + "' >&2\n";
            }
            contents += "exit 1\n";
            QCOMPARE(script.write(contents), contents.size());
            script.close();
            QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

            QString error, displayError;
            QVERIFY(!formatLinuxPartition(
                FileSystemType::ExFat,
                tool,
                partitionPath,
                QStringLiteral("USB"),
                2048,
                reporter,
                &error,
                &displayError));
            QVERIFY2(displayError.contains(QStringLiteral("konnte das neue Volume")), qPrintable(displayError));
            QVERIFY(displayError.contains(partitionPath));
            QCOMPARE(displayError.contains(diagnostic), withOutput);
            QVERIFY(reporter.diagnostics.last().contains(QStringLiteral("failed: ")));
            QCOMPARE(reporter.diagnostics.last().contains(diagnostic), withOutput);
            QVERIFY2(error.contains(QStringLiteral("mkfs-test failed to format")), qPrintable(error));
            QVERIFY2(error.contains(partitionPath), qPrintable(error));
            QCOMPARE(error.contains(diagnostic), withOutput);
            QVERIFY2(error.contains(QStringLiteral("run the restore again")), qPrintable(error));
            QVERIFY2(!error.contains(QStringLiteral("damaged")), qPrintable(error));
        }
    }

    // 1.7.1 asked LOOP_CTL_GET_FREE again after an EBUSY claim and got the same node all 8 times.
    void skipsLoopNodeClaimedElsewhere()
    {
        if (!qEnvironmentVariableIsSet("USBRESTORE_TEST_LOOP")) {
            QSKIP("Set USBRESTORE_TEST_LOOP=1 and run as root for disposable-image loop tests.");
        }
        QVERIFY(::geteuid() == 0);
        const int control = ::open("/dev/loop-control", O_RDWR | O_CLOEXEC);
        QVERIFY(control >= 0);
        const int number = ::ioctl(control, LOOP_CTL_GET_FREE);
        ::close(control);
        QVERIFY(number >= 0);
        const QString busyPath = QStringLiteral("/dev/loop%1").arg(number);
        const int claim = ::open(busyPath.toLocal8Bit().constData(), O_RDWR | O_EXCL | O_CLOEXEC);
        QVERIFY(claim >= 0);
        const auto release = qScopeGuard([claim]() { ::close(claim); });

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile image(dir.filePath(QStringLiteral("image")));
        QVERIFY(image.open(QIODevice::ReadWrite));
        QVERIFY(image.resize(8 * MiB));
        QString error;
        LoopDevice loop;
        QVERIFY2(loop.configure(image.handle(), MiB, 6 * MiB, 512, &error), qPrintable(error));
        QVERIFY(!loop.path().isEmpty());
        QVERIFY(loop.path() != busyPath);
        QVERIFY2(loop.detach(&error), qPrintable(error));
        QVERIFY(loop.path().isEmpty());
    }

    void releasesMappingsOnEarlyExit_data()
    {
        QTest::addColumn<int>("stage");
        QTest::addColumn<int>("sectorSize");
        const QStringList stages = {
            QStringLiteral("cancel-before-erasure"),
            QStringLiteral("formatter-failed"),
            QStringLiteral("formatter-not-started"),
        };
        for (int stage = 0; stage < stages.size(); ++stage) {
            for (int sector : {512, 4096}) {
                QTest::newRow(qPrintable(stages[stage] + QString::number(sector))) << stage << sector;
            }
        }
    }

    void releasesMappingsOnEarlyExit()
    {
        if (!qEnvironmentVariableIsSet("USBRESTORE_TEST_LOOP")) {
            QSKIP("Set USBRESTORE_TEST_LOOP=1 and run as root for disposable-image loop tests.");
        }
        QVERIFY(::geteuid() == 0);
        QFETCH(int, stage);
        QFETCH(int, sectorSize);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile image(dir.filePath(QStringLiteral("image")));
        QVERIFY(image.open(QIODevice::ReadWrite));
        const QByteArray contents(8 * MiB, 'X');
        QCOMPARE(image.write(contents), contents.size());
        QVERIFY(image.flush());

        QString error;
        LoopDevice backing;
        QVERIFY2(backing.configure(image.handle(), 0, contents.size(), sectorSize, &error), qPrintable(error));
        QVERIFY2(backing.prepareForFormatting(&error), qPrintable(error));
        QString formatterPath;
        const auto leaveRestoreScope = [&]() {
            BlockDevice disk(backing.path());
            if (!disk.open(BlockDevice::Access::Exclusive, &error)) {
                return false;
            }
            LoopDevice formatter;
            if (!formatter.configure(disk.descriptor(), MiB, 6 * MiB, sectorSize, &error)) {
                return false;
            }
            formatterPath = formatter.path();
            // Cancellation exits with the old contents intact and the formatter claim still held.
            if (stage == 0) {
                return true;
            }
            if (!formatter.prepareForFormatting(&error)) {
                return false;
            }
            Reporter reporter;
            const QString tool =
                stage == 1 ? QStringLiteral("/bin/false") : dir.filePath(QStringLiteral("missing-mkfs"));
            QString formatError;
            const bool formatted = formatLinuxPartition(
                FileSystemType::ExFat,
                tool,
                formatter.path(),
                QStringLiteral("USB"),
                MiB / sectorSize,
                reporter,
                &formatError);
            error = formatError;
            return !formatted &&
                   formatError.contains(stage == 1 ? QStringLiteral("failed") : QStringLiteral("Could not run"));
        };
        QVERIFY2(leaveRestoreScope(), qPrintable(error));

        QTRY_VERIFY_WITH_TIMEOUT(loopIsDetached(formatterPath), 3000);
        for (const QString &path : {formatterPath, backing.path()}) {
            BlockDevice reclaimed(path);
            QTRY_VERIFY_WITH_TIMEOUT(reclaimed.open(BlockDevice::Access::Exclusive, &error), 3000);
        }
        QVERIFY2(backing.detach(&error), qPrintable(error));
        QVERIFY(image.seek(0));
        QCOMPARE(image.readAll(), contents);
    }

    void formatsPinnedImageDespitePathReplacement_data()
    {
        QTest::addColumn<int>("filesystem");
        QTest::addColumn<int>("sectorSize");
        QTest::addColumn<bool>("blockBacking");
        for (const auto type :
             {FileSystemType::ExFat, FileSystemType::Fat32, FileSystemType::Ntfs, FileSystemType::Ext4}) {
            for (int sector : {512, 4096}) {
                for (bool block : {false, true}) {
                    QTest::newRow(qPrintable(
                        fileSystemTypeToken(type) + QString::number(sector) +
                        (block ? QStringLiteral("-block") : QStringLiteral("-file"))))
                        << int(type) << sector << block;
                }
            }
        }
    }

    void formatsPinnedImageDespitePathReplacement()
    {
        if (!qEnvironmentVariableIsSet("USBRESTORE_TEST_LOOP")) {
            QSKIP("Set USBRESTORE_TEST_LOOP=1 and run as root for disposable-image loop tests.");
        }
        QVERIFY(::geteuid() == 0);
        QFETCH(int, filesystem);
        QFETCH(int, sectorSize);
        QFETCH(bool, blockBacking);
        const auto type = static_cast<FileSystemType>(filesystem);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("image"));
        QFile original(path);
        QVERIFY(original.open(QIODevice::ReadWrite));
        QVERIFY(original.resize(514 * MiB));
        const QByteArray marker("UNTOUCHED");
        QCOMPARE(original.write(marker), marker.size());
        QVERIFY(original.seek(513 * MiB));
        QCOMPARE(original.write(marker), marker.size());
        QVERIFY(original.flush());

        QString error;
        LoopDevice backingLoop;
        if (blockBacking) {
            QVERIFY2(backingLoop.configure(original.handle(), 0, 514 * MiB, sectorSize, &error), qPrintable(error));
            QVERIFY2(backingLoop.prepareForFormatting(&error), qPrintable(error));
        }
        BlockDevice backingBlock(backingLoop.path());
        if (blockBacking) {
            QVERIFY2(backingBlock.open(BlockDevice::Access::Exclusive, &error), qPrintable(error));
        }
        LoopDevice loop;
        const int backingFd = blockBacking ? backingBlock.descriptor() : original.handle();
        QVERIFY2(loop.configure(backingFd, MiB, 512 * MiB, sectorSize, &error), qPrintable(error));
        const QByteArray loopPath = loop.path().toLocal8Bit();
        const int otherClaim = ::open(loopPath.constData(), O_RDWR | O_EXCL | O_CLOEXEC);
        if (otherClaim >= 0) {
            ::close(otherClaim);
        }
        QCOMPARE(otherClaim, -1);
        // Replace the original pathname after verification; only its old open file may be written.
        QVERIFY(QFile::rename(path, dir.filePath(QStringLiteral("selected-image"))));
        QFile replacement(path);
        QVERIFY(replacement.open(QIODevice::ReadWrite));
        QCOMPARE(replacement.write(marker), marker.size());
        QVERIFY(replacement.flush());
        QVERIFY2(loop.prepareForFormatting(&error), qPrintable(error));
        const int fd = ::open(loopPath.constData(), O_RDONLY | O_CLOEXEC);
        QVERIFY(fd >= 0);
        int actualSector = 0;
        const int geometry = ::ioctl(fd, BLKSSZGET, &actualSector);
        ::close(fd);
        QCOMPARE(geometry, 0);
        QCOMPARE(actualSector, sectorSize);

        const QString toolName = QStringLiteral("mkfs.%1").arg(
            type == FileSystemType::Fat32 ? QStringLiteral("fat") : fileSystemTypeToken(type));
        const QString tool = systemTool(toolName);
        QVERIFY2(!tool.isEmpty(), qPrintable(toolName));
        Reporter reporter;
        QVERIFY2(
            formatLinuxPartition(type, tool, loop.path(), QStringLiteral("USB"), MiB / sectorSize, reporter, &error),
            qPrintable(error));
        QProcess probe;
        probe.start(
            QStringLiteral("/usr/sbin/blkid"),
            {QStringLiteral("-p"),
             QStringLiteral("-o"),
             QStringLiteral("value"),
             QStringLiteral("-s"),
             QStringLiteral("TYPE"),
             loop.path()});
        QVERIFY(probe.waitForFinished(30000));
        QCOMPARE(probe.exitCode(), 0);
        QCOMPARE(
            QString::fromUtf8(probe.readAllStandardOutput()).trimmed(),
            type == FileSystemType::Fat32 ? QStringLiteral("vfat") : fileSystemTypeToken(type));
        QVERIFY2(loop.detach(&error), qPrintable(error));
        QVERIFY(loop.path().isEmpty());
        backingBlock.close();
        QVERIFY2(backingLoop.detach(&error), qPrintable(error));
        QVERIFY(original.seek(0));
        QCOMPARE(original.read(marker.size()), marker);
        QVERIFY(original.seek(513 * MiB));
        QCOMPARE(original.read(marker.size()), marker);
        QVERIFY(replacement.seek(0));
        QCOMPARE(replacement.readAll(), marker);
        QVERIFY(original.seek(MiB));
        const QByteArray boot = original.read(512);
        if (type == FileSystemType::Fat32 || type == FileSystemType::Ntfs) {
            const auto *bytes = reinterpret_cast<const unsigned char *>(boot.constData() + 28);
            const quint32 hidden =
                quint32(bytes[0]) | (quint32(bytes[1]) << 8) | (quint32(bytes[2]) << 16) | (quint32(bytes[3]) << 24);
            QCOMPARE(hidden, quint32(MiB / sectorSize));
        }
    }

    void rereadsPartitionTableAfterFormatting_data()
    {
        QTest::addColumn<int>("sectorSize");
        QTest::addColumn<bool>("formatSucceeds");
        for (int sector : {512, 4096}) {
            for (bool succeeds : {true, false}) {
                QTest::newRow(qPrintable(
                    QString::number(sector) +
                    (succeeds ? QStringLiteral("-formatted") : QStringLiteral("-mkfs-failed"))))
                    << sector << succeeds;
            }
        }
    }

    // 1.7.1 returned before BLKRRPART when mkfs failed, leaving the old partitions over the
    // new table, and checked the new partition against the sequence sampled before erasure.
    void rereadsPartitionTableAfterFormatting()
    {
        if (!qEnvironmentVariableIsSet("USBRESTORE_TEST_LOOP")) {
            QSKIP("Set USBRESTORE_TEST_LOOP=1 and run as root for disposable-image loop tests.");
        }
        QVERIFY(::geteuid() == 0);
        QFETCH(int, sectorSize);
        QFETCH(bool, formatSucceeds);
        constexpr qint64 DiskBytes = 64 * MiB;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile image(dir.filePath(QStringLiteral("image")));
        QVERIFY(image.open(QIODevice::ReadWrite));
        QVERIFY(image.resize(DiskBytes));
        const QByteArray oldTable = buildMbr(mbrTable(DiskBytes, sectorSize, {2 * MiB, 2 * MiB}));
        QCOMPARE(image.write(oldTable), oldTable.size());
        QVERIFY(image.flush());

        QString diskPath;
        const int scanningFd = attachScanningLoop(image.handle(), sectorSize, &diskPath);
        QVERIFY(scanningFd >= 0);
        const auto release = qScopeGuard([scanningFd]() {
            ::ioctl(scanningFd, LOOP_CLR_FD, 0);
            ::close(scanningFd);
        });
        // Slow runners can take over 3 s to scan the table after the previous row released this loop number.
        QTRY_COMPARE_WITH_TIMEOUT(firstPartitionStart(diskPath), quint64(2 * MiB / 512), 15000);
        // udev probing the old partition would hold it open and make BLKRRPART fail with EBUSY.
        QProcess::execute(QStringLiteral("udevadm"), {QStringLiteral("settle")});

        QString error;
        BlockDevice device(diskPath);
        QVERIFY2(device.open(BlockDevice::Access::Exclusive, &error), qPrintable(error));
        const PartitionTableRequest newTable =
            mbrTable(DiskBytes, sectorSize, calculateGptLayout(DiskBytes, static_cast<quint32>(sectorSize)));
        QVERIFY2(device.writeAt(0, buildMbr(newTable), &error), qPrintable(error));
        QVERIFY2(device.flush(&error), qPrintable(error));
        LoopDevice formatter;
        QVERIFY2(
            formatter.configure(
                device.descriptor(), newTable.layout.startOffset, newTable.layout.length, sectorSize, &error),
            qPrintable(error));
        const QString formatterPath = formatter.path();

        RestoreRequest request;
        request.disk.deviceId = diskPath;
        request.fileSystem = FileSystemType::ExFat;
        request.volumeLabel = QStringLiteral("USB");
        const QString tool = formatSucceeds ? systemTool(QStringLiteral("mkfs.exfat")) : QStringLiteral("/bin/false");
        QVERIFY(!tool.isEmpty());
        RestoreStepCounter steps(linuxRestorePlan());
        for (RestoreStep step : linuxRestorePlan()) {
            if (step == RestoreStep::Format) {
                break;
            }
            steps.advance(step);
        }
        Reporter reporter;
        std::uint64_t sequence = 0;
        const bool formatted = formatAndRereadPartitionTable(
            request,
            tool,
            newTable.layout.startOffset / static_cast<std::uint64_t>(sectorSize),
            device,
            formatter,
            steps,
            reporter,
            &sequence,
            &error);
        QCOMPARE(formatted, formatSucceeds);
        QCOMPARE(firstPartitionStart(diskPath), quint64(newTable.layout.startOffset / 512));
        QTRY_VERIFY_WITH_TIMEOUT(loopIsDetached(formatterPath), 3000);
        if (!formatSucceeds) {
            QVERIFY2(error.contains(QStringLiteral("failed")), qPrintable(error));
            return;
        }

        std::uint64_t current = 0;
        QVERIFY(device.diskSequence(&current));
        QCOMPARE(sequence, current);
        // Closing the writable descriptor makes udev re-read the table, removing and re-adding p1.
        device.close();
        const QString diskName = QFileInfo(diskPath).fileName();
        QString partitionPath;
        QVERIFY2(waitForNewPartition(diskName, sequence, 15000, reporter, &partitionPath, &error), qPrintable(error));
        QCOMPARE(partitionPath, diskPath + QStringLiteral("p1"));

        // Waiting out udev must not wait out a disk that was swapped for another.
        QElapsedTimer timer;
        timer.start();
        QVERIFY(!waitForNewPartition(diskName, sequence + 1, 15000, reporter, nullptr, &error));
        QVERIFY2(error.contains(QStringLiteral("different disk")), qPrintable(error));
        QVERIFY2(timer.elapsed() < 10000, qPrintable(QString::number(timer.elapsed())));
    }

    void reportsPartitionThatNeverAppeared()
    {
        Reporter reporter;
        QString error;
        QString partitionPath;
        QVERIFY(
            !waitForNewPartition(QStringLiteral("usbrestore-test-missing"), 1, 0, reporter, &partitionPath, &error));
        QVERIFY(partitionPath.isEmpty());
        QVERIFY2(error.contains(QStringLiteral("did not appear on /dev/usbrestore-test-missing")), qPrintable(error));
    }
};

QTEST_GUILESS_MAIN(LinuxTests)
#include "test_linux.moc"
