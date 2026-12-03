#include "win/wmi.h"
#include "win/windows_device_watch.h"
#include "win/windows_disk_service.h"
#include "win/raw_disk.h"
#include "win/volume_manager.h"
#include "win/windows_util.h"
#include "platform/translations.h"

#include <QElapsedTimer>
#include <QtTest/QtTest>

#include <limits>

using namespace usbrestore;

namespace {

// An in-memory class exercises WMI coercion without a storage provider or a disk.
WmiObject inputInstance(CIMTYPE type)
{
    IWbemClassObject *rawClass = nullptr;
    if (FAILED(CoCreateInstance(
            CLSID_WbemClassObject,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_IWbemClassObject,
            reinterpret_cast<void **>(&rawClass)))) {
        return {};
    }
    const WmiObject inputClass(rawClass);
    _variant_t name(L"UsbRestoreTestInputs");
    if (FAILED(rawClass->Put(L"__CLASS", 0, &name, 0))) {
        return {};
    }
    _variant_t empty;
    empty.vt = VT_NULL;
    if (FAILED(rawClass->Put(L"Value", 0, &empty, type))) {
        return {};
    }
    IWbemClassObject *instance = nullptr;
    if (FAILED(rawClass->SpawnInstance(0, &instance))) {
        return {};
    }
    return WmiObject(instance);
}

WmiObject storageJob(std::optional<quint32> state, std::optional<quint32> errorCode)
{
    IWbemClassObject *raw = nullptr;
    if (FAILED(CoCreateInstance(
            CLSID_WbemClassObject,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_IWbemClassObject,
            reinterpret_cast<void **>(&raw)))) {
        return {};
    }
    WmiObject job(raw);
    _variant_t name(L"ReviewStorageJob");
    raw->Put(L"__CLASS", 0, &name, 0);
    _variant_t value;
    value.vt = VT_NULL;
    if (state) {
        value = _variant_t(static_cast<long>(*state));
    }
    if (FAILED(raw->Put(L"JobState", 0, &value, CIM_UINT32))) {
        return {};
    }
    value.Clear();
    value.vt = VT_NULL;
    if (errorCode) {
        value = _variant_t(static_cast<long>(*errorCode));
    }
    if (FAILED(raw->Put(L"ErrorCode", 0, &value, CIM_UINT32))) {
        return {};
    }
    return job;
}

} // namespace

class WmiTests : public QObject {
    Q_OBJECT
  private slots:
    void initTestCase()
    {
        QLocale::setDefault(QLocale::c());
        m_comInitialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        QVERIFY(m_comInitialized);
    }

    void cleanupTestCase()
    {
        if (m_comInitialized) {
            CoUninitialize();
        }
    }

    // The window class outlives the first watch, so the second must reuse it.
    void watchesDevicesMoreThanOnce()
    {
        for (int i = 0; i < 2; ++i) {
            const auto watch = watchWindowsDevices([]() {});
            QVERIFY(watch);
        }
    }

    // A volume Windows has not finished removing refuses writes with ACCESS_DENIED; that must not
    // be read as a counterfeit drive running out.
    void tellsMediaErrorsFromRefusedOrMissingDevices()
    {
        for (const DWORD code :
             {DWORD(ERROR_IO_DEVICE),
              DWORD(ERROR_CRC),
              DWORD(ERROR_SECTOR_NOT_FOUND),
              DWORD(ERROR_WRITE_FAULT),
              DWORD(ERROR_READ_FAULT),
              DWORD(ERROR_GEN_FAILURE)}) {
            QVERIFY2(isMediaErrorCode(code), qPrintable(QString::number(code)));
        }
        for (const DWORD code :
             {DWORD(ERROR_SUCCESS),
              DWORD(ERROR_ACCESS_DENIED),
              DWORD(ERROR_SHARING_VIOLATION),
              DWORD(ERROR_LOCK_VIOLATION),
              DWORD(ERROR_NOT_READY),
              DWORD(ERROR_DEVICE_NOT_CONNECTED),
              DWORD(ERROR_NO_SUCH_DEVICE),
              DWORD(ERROR_FILE_NOT_FOUND)}) {
            QVERIFY2(!isMediaErrorCode(code), qPrintable(QString::number(code)));
        }
    }

    void retriesNotReadyOnlyUntilTheFirstRawWriteLands()
    {
        RawWriteRetry retry;
        int attempts = 0;
        int waits = 0;
        DWORD written = 0;
        const auto wait = [&]() { ++waits; };
        const auto retryThenWrite = [&](DWORD *count) -> DWORD {
            if (++attempts < 3) {
                return ERROR_NOT_READY;
            }
            *count = 64 * 1024;
            return ERROR_SUCCESS;
        };
        QCOMPARE(retry.write(retryThenWrite, wait, &written), DWORD(ERROR_SUCCESS));
        QCOMPARE(written, DWORD(64 * 1024));
        QCOMPARE(attempts, 3);
        QCOMPARE(waits, 2);
        QCOMPARE(retry.notReadyRetries(), 2);

        const auto notReady = [](DWORD *) -> DWORD { return ERROR_NOT_READY; };
        QCOMPARE(retry.write(notReady, wait, &written), DWORD(ERROR_NOT_READY));
        QCOMPARE(written, DWORD(0));
        QCOMPARE(waits, 2);
    }

    void boundsRawWriteRetriesAndRejectsOtherErrorsImmediately()
    {
        RawWriteRetry retry;
        int waits = 0;
        DWORD written = 0;
        const auto wait = [&]() { ++waits; };
        const auto denied = [](DWORD *) -> DWORD { return ERROR_ACCESS_DENIED; };
        QCOMPARE(retry.write(denied, wait, &written), DWORD(ERROR_ACCESS_DENIED));
        QCOMPARE(waits, 0);

        const auto notReady = [](DWORD *) -> DWORD { return ERROR_NOT_READY; };
        QCOMPARE(retry.write(notReady, wait, &written), DWORD(ERROR_NOT_READY));
        QCOMPARE(waits, 10);
        QCOMPARE(retry.notReadyRetries(), 10);
    }

    void translatesNativeErrorsWhileKeepingEnglishDiagnostics()
    {
        Translations translations;
        QVERIFY(translations.load(Language::German));
        const auto context =
            restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Could not clear old signatures on disk %1")).arg(7);
        for (const DWORD code :
             {ERROR_WRITE_PROTECT, ERROR_IO_DEVICE, ERROR_NOT_READY, ERROR_SHARING_VIOLATION, ERROR_BAD_COMMAND}) {
            const auto message = windowsDeviceErrorMessage(context, code);
            QVERIFY(message.english.startsWith(QStringLiteral("Could not clear old signatures on disk 7")));
            QVERIFY(message.display.startsWith(QStringLiteral("Alte Signaturen auf Datenträger 7")));
            QVERIFY(message.english.contains(QString::number(code)));
            QVERIFY(message.display.contains(QString::number(code)));
        }
        const QString diagnostic = QStringLiteral("MSFT_Volume.Format: HRESULT 0x80070005");
        const auto error = windowsRestoreErrorMessage(context, diagnostic);
        QVERIFY(error.english.contains(diagnostic));
        QVERIFY(error.display.contains(diagnostic));
        QVERIFY(error.display.contains(QStringLiteral("starten Sie die Wiederherstellung erneut")));
        const auto reordered = restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Could not %1 on disk %2"))
                                   .arg(
                                       restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "format as %1"))
                                           .arg(QStringLiteral("FAT32-%2")),
                                       7);
        QCOMPARE(reordered.english, QStringLiteral("Could not format as FAT32-%2 on disk 7"));
        QCOMPARE(
            reordered.display,
            QStringLiteral(
                "Auf Datenträger 7 konnte folgende Aktion nicht ausgeführt werden: als FAT32-%2 formatieren"));
        const auto percentDevice = windowsDeviceErrorMessage(
            restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Could not open volume %1 before restore"))
                .arg(QStringLiteral("\\\\?\\Volume{%2-%3-%4}")),
            ERROR_WRITE_PROTECT);
        for (const auto &text : {percentDevice.english, percentDevice.display}) {
            QVERIFY2(text.contains(QStringLiteral("\\\\?\\Volume{%2-%3-%4}")), qPrintable(text));
            QVERIFY2(text.contains(QString::number(ERROR_WRITE_PROTECT)), qPrintable(text));
        }
        RawDisk unopened(7);
        QString english, display;
        QVERIFY(!unopened.verifyIdentity({}, &english, &display));
        QVERIFY(english.contains(QStringLiteral("drive is not open")));
        QVERIFY(display.contains(QStringLiteral("nicht geöffnet")));
        QCOMPARE(
            WindowsDiskService().privilegeHint(),
            QStringLiteral(
                "USB Restoration Tool benötigt Administratorrechte, um USB-Laufwerke wiederherzustellen.\n\n"
                "Schließen Sie dieses Fenster und starten Sie die Anwendung erneut. Bestätigen Sie dabei die "
                "Windows-Berechtigungsabfrage."));
    }

    void refusesOversizedMbrBeforeAnyBackendStep()
    {
        struct Reporter : RestoreReporter {
            int steps = 0;
            void step(const RestoreMessage &) override { ++steps; }
            void detail(const QString &) override {}
            bool cancelRequested() const override { return false; }
        } reporter;
        Translations translations;
        QVERIFY(translations.load(Language::German));
        WindowsDiskService service;
        RestoreRequest request;
        request.disk.deviceId = QStringLiteral("synthetic-review-device");
        request.disk.size = 4ull * 1024 * 1024 * 1024 * 1024;
        request.disk.busType = UsbBusType;
        request.disk.sectorSize = 512;
        request.style = PartitionStyle::Mbr;
        request.fileSystem = FileSystemType::ExFat;
        QString error, displayError;
        QVERIFY(!service.restore(request, reporter, nullptr, &error, &displayError));
        QCOMPARE(reporter.steps, 0);
        QVERIFY(error.contains(QStringLiteral("MBR cannot address")));
        QVERIFY(displayError.contains(QStringLiteral("MBR kann eine Partition")));
    }

    // The GUI normalizes and checks the label, but the backend must not depend on that.
    void refusesAnUnusableLabelBeforeAnyBackendStep()
    {
        struct Reporter : RestoreReporter {
            int steps = 0;
            void step(const RestoreMessage &) override { ++steps; }
            void detail(const QString &) override {}
            bool cancelRequested() const override { return false; }
        } reporter;
        WindowsDiskService service;
        RestoreRequest request;
        request.disk.deviceId = QStringLiteral("synthetic-review-device");
        request.disk.size = 32ull * 1024 * 1024 * 1024;
        request.disk.busType = UsbBusType;
        request.disk.sectorSize = 512;
        request.fileSystem = FileSystemType::Ntfs;
        request.volumeLabel = QString(33, QLatin1Char('A'));
        QString error;
        QVERIFY(!service.restore(request, reporter, nullptr, &error));
        QCOMPARE(reporter.steps, 0);
        QVERIFY2(error.contains(QStringLiteral("at most 32")), qPrintable(error));
    }

    // Windows' automount gave the volume a letter between the check and the assignment.
    void keepsTheLetterAutomountAssigned()
    {
        int assigns = 0;
        QString current;
        DriveLetterCalls calls;
        calls.currentRoot = [&current]() { return current; };
        calls.freeRoot = []() { return QStringLiteral("E:\\"); };
        calls.assign = [&](const QString &) -> DWORD {
            ++assigns;
            current = QStringLiteral("E:\\");
            return ERROR_DIR_NOT_EMPTY;
        };
        DWORD code = ERROR_GEN_FAILURE;
        QCOMPARE(assignDriveLetter(calls, 5000, &code), QStringLiteral("E:\\"));
        QCOMPARE(assigns, 1);
    }

    void movesOnWhenAnotherDeviceTakesTheLetter()
    {
        QString free = QStringLiteral("E:\\");
        QStringList tried;
        DriveLetterCalls calls;
        calls.currentRoot = []() { return QString(); };
        calls.freeRoot = [&free]() { return free; };
        calls.assign = [&](const QString &root) -> DWORD {
            tried.append(root);
            if (root == QStringLiteral("E:\\")) {
                free = QStringLiteral("F:\\");
                return ERROR_DIR_NOT_EMPTY;
            }
            return ERROR_SUCCESS;
        };
        DWORD code = ERROR_GEN_FAILURE;
        QCOMPARE(assignDriveLetter(calls, 5000, &code), QStringLiteral("F:\\"));
        QCOMPARE(tried, QStringList({QStringLiteral("E:\\"), QStringLiteral("F:\\")}));
    }

    void reportsTheLastRefusedLetterAfterTheTimeout()
    {
        int assigns = 0;
        DriveLetterCalls calls;
        calls.currentRoot = []() { return QString(); };
        calls.freeRoot = []() { return QStringLiteral("G:\\"); };
        calls.assign = [&assigns](const QString &) -> DWORD {
            ++assigns;
            return ERROR_ACCESS_DENIED;
        };
        DWORD code = ERROR_SUCCESS;
        QString refused;
        QVERIFY(assignDriveLetter(calls, 600, &code, &refused).isEmpty());
        QCOMPARE(code, static_cast<DWORD>(ERROR_ACCESS_DENIED));
        QCOMPARE(refused, QStringLiteral("G:\\"));
        QVERIFY(assigns >= 2);
    }

    void reportsWhenNoDriveLetterIsFree()
    {
        DriveLetterCalls calls;
        calls.currentRoot = []() { return QString(); };
        calls.freeRoot = []() { return QString(); };
        calls.assign = [](const QString &) -> DWORD { return ERROR_SUCCESS; };
        DWORD code = ERROR_GEN_FAILURE;
        QVERIFY(assignDriveLetter(calls, 300, &code).isEmpty());
        QCOMPARE(code, static_cast<DWORD>(ERROR_SUCCESS));
    }

    void waitsForAVolumeARefreshTookAway()
    {
        int attempts = 0;
        const auto result = waitForVolumeOwnership(
            [&attempts]() -> VolumeOwnershipResult {
                ++attempts;
                if (attempts == 1) {
                    return {VolumeOwnership::QueryFailed, ERROR_FILE_NOT_FOUND};
                }
                if (attempts == 2) {
                    return {VolumeOwnership::QueryFailed, ERROR_NOT_READY};
                }
                return {VolumeOwnership::Matches};
            },
            5000);
        QCOMPARE(result.ownership, VolumeOwnership::Matches);
        QCOMPARE(attempts, 3);
    }

    // Waiting out a refresh must not wait out a volume that answers for another disk.
    void neverWaitsOutAVolumeOnAnotherDisk()
    {
        int attempts = 0;
        QElapsedTimer timer;
        timer.start();
        const auto result = waitForVolumeOwnership(
            [&attempts]() -> VolumeOwnershipResult {
                return {++attempts == 1 ? VolumeOwnership::OtherDisk : VolumeOwnership::Matches};
            },
            10000);
        QCOMPARE(result.ownership, VolumeOwnership::OtherDisk);
        QCOMPARE(attempts, 1);
        QVERIFY(timer.elapsed() < 5000);
    }

    void givesUpOnAVolumeThatNeverReopens()
    {
        int attempts = 0;
        const auto result = waitForVolumeOwnership(
            [&attempts]() -> VolumeOwnershipResult {
                ++attempts;
                return {VolumeOwnership::QueryFailed, ERROR_FILE_NOT_FOUND};
            },
            600);
        QCOMPARE(result.ownership, VolumeOwnership::QueryFailed);
        QCOMPARE(result.errorCode, DWORD(ERROR_FILE_NOT_FOUND));
        QVERIFY(attempts >= 2);
    }

    void doesNotRetryAPermanentVolumeQueryFailure()
    {
        int attempts = 0;
        const auto result = waitForVolumeOwnership(
            [&attempts]() -> VolumeOwnershipResult {
                ++attempts;
                return {VolumeOwnership::QueryFailed, ERROR_ACCESS_DENIED};
            },
            10000);
        QCOMPARE(result.ownership, VolumeOwnership::QueryFailed);
        QCOMPARE(result.errorCode, DWORD(ERROR_ACCESS_DENIED));
        QCOMPARE(attempts, 1);
    }

    void labelsOnlyTheVerifiedVolumeAndRejectsAReassignedLetter()
    {
        const QString volume = QStringLiteral("\\\\?\\Volume{verified}\\");
        const QString root = QStringLiteral("E:\\");
        const QString label = QStringLiteral("Backups");
        QString readPath;
        QString writtenPath;
        QString checkedRoot;
        QString currentLabel = QStringLiteral("USB");
        QString mountedVolume = volume;
        FormattedVolumeCalls calls;
        calls.readInformation = [&](const QString &path, QString *fileSystem, QString *storedLabel) {
            readPath = path;
            *fileSystem = QStringLiteral("NTFS");
            *storedLabel = currentLabel;
            return true;
        };
        calls.writeLabel = [&](const QString &path, const QString &newLabel) {
            writtenPath = path;
            currentLabel = newLabel;
            mountedVolume = QStringLiteral("\\\\?\\Volume{different}\\");
            return true;
        };
        calls.volumeAtDriveRoot = [&](const QString &driveRoot) {
            checkedRoot = driveRoot;
            return mountedVolume;
        };

        QVERIFY(!verifyFormattedVolume(calls, volume, root, QStringLiteral("NTFS"), label));
        QCOMPARE(readPath, volume);
        QCOMPARE(writtenPath, volume);
        QCOMPARE(currentLabel, label);
        QCOMPARE(checkedRoot, root);

        mountedVolume = volume.toUpper();
        writtenPath.clear();
        QVERIFY(verifyFormattedVolume(calls, volume, root, QStringLiteral("NTFS"), label));
        QVERIFY(writtenPath.isEmpty());
    }

    void explainsDeviceFailuresInPlainLanguage()
    {
        const QString context = QStringLiteral("Could not clear old signatures on disk 7");
        for (const DWORD code : {ERROR_SHARING_VIOLATION, ERROR_LOCK_VIOLATION, ERROR_BUSY}) {
            const QString text = windowsDeviceErrorMessage(context, code).english;
            QVERIFY(text.contains(QStringLiteral("another program")));
            QVERIFY(text.contains(QStringLiteral("Close any files")));
        }
        for (const DWORD code : {ERROR_ACCESS_DENIED, ERROR_WRITE_PROTECT}) {
            const QString text = windowsDeviceErrorMessage(context, code).english;
            QVERIFY(text.contains(QStringLiteral("write-protect switch")));
            QVERIFY(text.contains(QStringLiteral("read-only")));
        }
        // Write protection used to share access denied's "Windows refused access" and lose its plain cause.
        QVERIFY(windowsDeviceErrorMessage(context, ERROR_WRITE_PROTECT)
                    .english.contains(QStringLiteral("is write-protected")));
        QVERIFY(!windowsDeviceErrorMessage(context, ERROR_WRITE_PROTECT)
                     .english.contains(QStringLiteral("refused access")));
        QVERIFY(
            windowsDeviceErrorMessage(context, ERROR_ACCESS_DENIED).english.contains(QStringLiteral("refused access")));
        for (const DWORD code :
             {ERROR_DEV_NOT_EXIST,
              ERROR_DEVICE_NOT_CONNECTED,
              ERROR_NO_MEDIA_IN_DRIVE,
              ERROR_FILE_NOT_FOUND,
              ERROR_PATH_NOT_FOUND}) {
            const QString text = windowsDeviceErrorMessage(context, code).english;
            QVERIFY(text.contains(QStringLiteral("no longer available")));
            QVERIFY(text.contains(QStringLiteral("refresh the list and select it again")));
        }
        for (const DWORD code : {ERROR_IO_DEVICE, ERROR_CRC, ERROR_READ_FAULT, ERROR_WRITE_FAULT}) {
            const QString text = windowsDeviceErrorMessage(context, code).english;
            QVERIFY(text.contains(QStringLiteral("could not complete the read or write")));
            QVERIFY(text.contains(QStringLiteral("another USB port")));
        }
        for (const DWORD code : {ERROR_DISK_FULL, ERROR_HANDLE_DISK_FULL}) {
            QVERIFY(
                windowsDeviceErrorMessage(context, code).english.contains(QStringLiteral("smaller than it claims")));
        }
        const QString notReady = windowsDeviceErrorMessage(context, ERROR_NOT_READY).english;
        QVERIFY(notReady.contains(QStringLiteral("not ready")));
        QVERIFY(notReady.contains(QStringLiteral("plug it back in")));
        QVERIFY(!notReady.contains(QStringLiteral("damaged")));

        const QString other = windowsDeviceErrorMessage(context, ERROR_INVALID_DATA).english;
        QVERIFY(other.contains(windowsErrorMessage(ERROR_INVALID_DATA)));
        QVERIFY(other.contains(QStringLiteral("plug it back in")));

        for (const DWORD code :
             {ERROR_SHARING_VIOLATION,
              ERROR_LOCK_VIOLATION,
              ERROR_BUSY,
              ERROR_ACCESS_DENIED,
              ERROR_WRITE_PROTECT,
              ERROR_IO_DEVICE,
              ERROR_CRC,
              ERROR_READ_FAULT,
              ERROR_WRITE_FAULT,
              ERROR_NOT_READY,
              ERROR_DEV_NOT_EXIST,
              ERROR_DEVICE_NOT_CONNECTED,
              ERROR_NO_MEDIA_IN_DRIVE,
              ERROR_FILE_NOT_FOUND,
              ERROR_PATH_NOT_FOUND,
              ERROR_DISK_FULL,
              ERROR_HANDLE_DISK_FULL}) {
            const QString text = windowsDeviceErrorMessage(context, code).english;
            QVERIFY2(text.startsWith(context), qPrintable(text));
            QVERIFY2(text.contains(QStringLiteral("(Windows error %1). ").arg(code)), qPrintable(text));
            QVERIFY2(text.endsWith(QLatin1Char('.')), qPrintable(text));
        }
    }

    void reportsStorageFailuresWithoutDiagnosingDriveDamage()
    {
        const QString context = QStringLiteral("Could not format as exFAT on disk 7");
        for (const QString &detail : {QString(), QStringLiteral("MSFT_Volume.Format failed (0x80041001).\nDetails")}) {
            const QString text = windowsRestoreErrorMessage(context, detail).english;
            QVERIFY(text.startsWith(context));
            QVERIFY(text.contains(QStringLiteral("run the restore again")));
            QVERIFY(!text.contains(QStringLiteral("damaged")));
            if (detail.isEmpty()) {
                QVERIFY(!text.contains(QStringLiteral("Details:")));
            } else {
                QVERIFY(text.endsWith(detail));
            }
        }

        // Some details are the tool's own wording, so they must not be attributed to Windows.
        const QString ownWords = QStringLiteral("Windows did not report a new volume for disk 7 within 30 seconds.");
        QVERIFY(!windowsRestoreErrorMessage(context, ownWords).english.contains(QStringLiteral("Windows reported")));

        // A step with its own remedy replaces the replug advice instead of adding to it.
        const QString advice = QStringLiteral("Eject another drive to free a drive letter");
        const QString letter = windowsRestoreErrorMessage(
                                   QStringLiteral("Could not assign a drive letter on disk 7"),
                                   QStringLiteral("No available drive letter was found."),
                                   advice)
                                   .english;
        QVERIFY(letter.contains(advice));
        QVERIFY(!letter.contains(QStringLiteral("Close any programs using the drive")));
    }

    void identifiesDiskAndOperationWhenRawHandleIsInvalid()
    {
        RawDisk disk(7);
        QString error;
        QVERIFY(!disk.refreshLayout(&error));
        QVERIFY(error.startsWith(QStringLiteral("Could not refresh the disk properties on disk 7")));
        QVERIFY(error.contains(windowsErrorMessage(ERROR_INVALID_HANDLE)));
        QVERIFY(error.contains(QStringLiteral("plug it back in")));

        QVERIFY(!disk.verifyIdentity(DiskInfo(), &error));
        QVERIFY(error.contains(QStringLiteral("verify disk 7")));
        QVERIFY(error.contains(QStringLiteral("Run the restore again")));
    }

    void doesNotRetryPermanentPhysicalDriveLockErrors()
    {
        RawDisk disk(7);
        QString error;
        QElapsedTimer timer;
        timer.start();
        QVERIFY(!disk.lock(&error));
        // An invalid handle used to consume all ten 500 ms waits, like an unsupported control.
        QVERIFY2(timer.elapsed() < 1000, "A permanent lock error must return without the retry delay.");
        QVERIFY(error.contains(windowsErrorMessage(ERROR_INVALID_HANDLE)));
        QVERIFY(error.contains(QStringLiteral("disk 7")));
    }

    void refusesQueuedOperationWithoutJobPath()
    {
        bool read = false;
        QString error;
        QVERIFY(!waitForStorageJob(
            QString(),
            [&](RestoreMessage *) {
                read = true;
                return storageJob(7, 0);
            },
            1000,
            &error));
        QVERIFY(!read);
        QVERIFY(error.contains(QStringLiteral("without a job")));
    }

    // These sentences are the tool's own, and the person holding the stick reads them.
    void translatesStorageJobFailuresWhileKeepingEnglishDiagnostics()
    {
        Translations translations;
        QVERIFY(translations.load(Language::German));
        const auto failed = storageJob(8, 0);
        const auto incomplete = storageJob(7, std::nullopt);
        const auto running = storageJob(4, std::nullopt);
        const auto refused = [](const WmiObject &job, int timeoutMs, QString *english, QString *display) {
            return !waitForStorageJob(
                QStringLiteral("job"), [&job](RestoreMessage *) { return job; }, timeoutMs, english, nullptr, display);
        };

        QString english, display;
        QVERIFY(refused(failed, 1000, &english, &display));
        QCOMPARE(english, QStringLiteral("A Windows storage job failed with state 8."));
        QCOMPARE(display, QStringLiteral("Ein Windows-Speicherauftrag ist im Status 8 fehlgeschlagen."));

        QVERIFY(refused(incomplete, 1000, &english, &display));
        QVERIFY2(english.contains(QStringLiteral("error code unavailable")), qPrintable(english));
        QVERIFY2(display.contains(QStringLiteral("Fehlercode nicht verfügbar")), qPrintable(display));

        QVERIFY(refused(running, 0, &english, &display));
        QCOMPARE(english, QStringLiteral("A Windows storage job did not finish within 0 seconds."));
        QVERIFY2(display.contains(QStringLiteral("nicht innerhalb von 0 Sekunden")), qPrintable(display));

        QVERIFY(!waitForStorageJob(
            QStringLiteral("job"),
            [](RestoreMessage *readError) {
                *readError = RestoreMessage(QStringLiteral("Provider gone"), QStringLiteral("Anbieter fort"));
                return WmiObject();
            },
            1000,
            &english,
            nullptr,
            &display));
        QVERIFY2(english.endsWith(QStringLiteral("Provider gone")), qPrintable(english));
        QVERIFY2(display.endsWith(QStringLiteral("Anbieter fort")), qPrintable(display));
    }

    void refusesUnreadableStorageJobs()
    {
        for (const QString &failure :
             {QStringLiteral("Access denied (0x80070005)"),
              QStringLiteral("Provider unavailable"),
              QStringLiteral("Object not found")}) {
            QString error;
            QVERIFY(!waitForStorageJob(
                QStringLiteral("job"),
                [&failure](RestoreMessage *readError) {
                    *readError = failure;
                    return WmiObject();
                },
                1000,
                &error));
            QVERIFY(error.contains(failure));
        }
    }

    void requiresExplicitSuccessfulJobCompletion()
    {
        QString error;
        const auto completed = storageJob(7, 0);
        QVERIFY(completed.isValid());
        QVERIFY(waitForStorageJob(
            QStringLiteral("job"), [&completed](RestoreMessage *) { return completed; }, 1000, &error));
        for (const auto &job :
             {storageJob(std::nullopt, 0),
              storageJob(7, std::nullopt),
              storageJob(7, 5),
              storageJob(8, 0),
              storageJob(9, 0),
              storageJob(10, 0)}) {
            QVERIFY(job.isValid());
            error.clear();
            QVERIFY(!waitForStorageJob(QStringLiteral("job"), [&job](RestoreMessage *) { return job; }, 1000, &error));
            QVERIFY(!error.isEmpty());
        }
        const auto running = storageJob(4, std::nullopt);
        QVERIFY(running.isValid());
        int reads = 0;
        QVERIFY(waitForStorageJob(
            QStringLiteral("job"), [&](RestoreMessage *) { return ++reads == 1 ? running : completed; }, 1000, &error));
        QCOMPARE(reads, 2);
        QVERIFY(!waitForStorageJob(QStringLiteral("job"), [&](RestoreMessage *) { return running; }, 0, &error));
        QVERIFY(error.contains(QStringLiteral("did not finish")));
    }

    // The log must tell a vanished job and a missing ErrorCode apart from a clean completion.
    void describesStorageJobOutcomes()
    {
        const auto completed = storageJob(7, 0);
        const auto running = storageJob(4, std::nullopt);
        QString outcome;
        int reads = 0;
        QVERIFY(waitForStorageJob(
            QStringLiteral("job"),
            [&](RestoreMessage *) { return ++reads == 1 ? running : completed; },
            1000,
            nullptr,
            &outcome));
        QVERIFY2(outcome.contains(QStringLiteral("finished with ErrorCode 0")), qPrintable(outcome));
        QVERIFY2(outcome.contains(QStringLiteral("2 read(s), last state 7")), qPrintable(outcome));

        const auto noCode = storageJob(7, std::nullopt);
        QVERIFY(!waitForStorageJob(
            QStringLiteral("job"), [&](RestoreMessage *) { return noCode; }, 1000, nullptr, &outcome));
        QVERIFY2(outcome.contains(QStringLiteral("ErrorCode missing")), qPrintable(outcome));

        reads = 0;
        QVERIFY(!waitForStorageJob(
            QStringLiteral("job"),
            [&](RestoreMessage *readError) {
                if (++reads == 1) {
                    return running;
                }
                *readError = QStringLiteral("Object not found");
                return WmiObject();
            },
            1000,
            nullptr,
            &outcome));
        QVERIFY2(outcome.contains(QStringLiteral("could not be read (Object not found)")), qPrintable(outcome));
        QVERIFY2(outcome.contains(QStringLiteral("last state 4")), qPrintable(outcome));

        QVERIFY(
            !waitForStorageJob(QStringLiteral("job"), [&](RestoreMessage *) { return running; }, 0, nullptr, &outcome));
        QVERIFY2(outcome.contains(QStringLiteral("still running")), qPrintable(outcome));
    }

    void acceptsUnsignedFormatAllocationUnitSizes_data()
    {
        QTest::addColumn<QVariant>("value");
        for (quint32 size : {512u, 1024u, 2048u, 4096u, 8192u, 16384u, 32768u, 65536u, 131072u, 262144u}) {
            QTest::newRow(qPrintable(QString::number(size))) << QVariant(size);
        }
        QTest::newRow("unsigned-long") << QVariant::fromValue(8192ul);
        QTest::newRow("high-bit") << QVariant(0x80000000u);
        QTest::newRow("maximum-uint32") << QVariant(std::numeric_limits<quint32>::max());
    }

    void acceptsUnsignedFormatAllocationUnitSizes()
    {
        QFETCH(QVariant, value);
        WmiObject input = inputInstance(CIM_UINT32);
        QVERIFY(input.isValid());
        QString error;
        QVERIFY2(input.setValue(QStringLiteral("Value"), value, &error), qPrintable(error));

        _variant_t result;
        CIMTYPE type = 0;
        QVERIFY(SUCCEEDED(input.get()->Get(L"Value", 0, &result, &type, nullptr)));
        QCOMPARE(type, CIMTYPE(CIM_UINT32));
        QCOMPARE(result.vt, VARTYPE(VT_I4));
        QCOMPARE(static_cast<quint32>(result.lVal), value.toUInt());
    }

    void encodes64BitNumbersAsDecimalStrings_data()
    {
        QTest::addColumn<QVariant>("value");
        QTest::addColumn<int>("type");
        QTest::addColumn<QString>("expected");
        QTest::newRow("uint64") << QVariant::fromValue(std::numeric_limits<quint64>::max()) << int(CIM_UINT64)
                                << QStringLiteral("18446744073709551615");
        QTest::newRow("sint64") << QVariant::fromValue(std::numeric_limits<qint64>::min()) << int(CIM_SINT64)
                                << QStringLiteral("-9223372036854775808");
    }

    void encodes64BitNumbersAsDecimalStrings()
    {
        QFETCH(QVariant, value);
        QFETCH(int, type);
        QFETCH(QString, expected);
        WmiObject input = inputInstance(type);
        QVERIFY(input.isValid());
        QString error;
        QVERIFY2(input.setValue(QStringLiteral("Value"), value, &error), qPrintable(error));
        QCOMPARE(input.stringValue(L"Value"), expected);
    }

    void preservesOtherFormatParameterTypes()
    {
        WmiObject text = inputInstance(CIM_STRING);
        WmiObject flag = inputInstance(CIM_BOOLEAN);
        WmiObject number = inputInstance(CIM_SINT32);
        QVERIFY(text.isValid() && flag.isValid() && number.isValid());
        QVERIFY(text.setValue(QStringLiteral("Value"), QStringLiteral("FAT32")));
        QCOMPARE(text.stringValue(L"Value"), QStringLiteral("FAT32"));
        QVERIFY(flag.setValue(QStringLiteral("Value"), true));
        QVERIFY(flag.boolValue(L"Value"));
        QVERIFY(flag.setValue(QStringLiteral("Value"), false));
        QVERIFY(!flag.boolValue(L"Value", true));
        QVERIFY(number.setValue(QStringLiteral("Value"), -42));
        QCOMPARE(number.stringValue(L"Value"), QStringLiteral("-42"));
    }

    void describesParameterTypeMismatches()
    {
        WmiObject input = inputInstance(CIM_UINT32);
        QVERIFY(input.isValid());
        QString error;
        QVERIFY(!input.setValue(QStringLiteral("Value"), QStringLiteral("not a number"), &error));
        QVERIFY(error.contains(QStringLiteral("Value")));
        QVERIFY(error.contains(QStringLiteral("WMI parameter type mismatch")));
        QVERIFY(error.contains(QStringLiteral("0x80041005")));
    }

  private:
    bool m_comInitialized = false;
};

QTEST_GUILESS_MAIN(WmiTests)
#include "test_wmi.moc"
