#include "win/raw_disk.h"

#include "core/partition_table.h"
#include "core/safety.h"
#include "win/windows_util.h"

#include <QByteArray>
#include <QRandomGenerator>
#include <QScopeGuard>
#include <QtGlobal>

#include <objbase.h>
#include <winioctl.h>

#include <cstddef>
#include <cstring>

namespace usbrestore {

namespace {

// GPT Basic Data Partition: EBD0A0A2-B9E5-4433-87C0-68B6B72699C7
constexpr GUID BasicDataPartitionGuid = {0xebd0a0a2, 0xb9e5, 0x4433, {0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7}};

constexpr int MaxNotReadyRetries = 10;
constexpr DWORD NotReadyRetryDelayMs = 500;

OVERLAPPED positionAt(std::uint64_t offset)
{
    OVERLAPPED position = {};
    position.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFull);
    position.OffsetHigh = static_cast<DWORD>(offset >> 32);
    return position;
}

std::uint64_t alignDown(std::uint64_t value, std::uint64_t alignment)
{
    return alignment == 0 ? value : (value / alignment) * alignment;
}

// The offset and string length are driver-supplied, so both are bounded by the returned bytes.
QString serialFromDescriptor(const QByteArray &buffer)
{
    if (buffer.size() < static_cast<int>(sizeof(STORAGE_DEVICE_DESCRIPTOR))) {
        return {};
    }
    const auto *descriptor = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR *>(buffer.constData());
    const DWORD offset = descriptor->SerialNumberOffset;
    if (offset == 0 || offset >= static_cast<DWORD>(buffer.size())) {
        return {};
    }

    const char *start = buffer.constData() + offset;
    const qsizetype available = buffer.size() - static_cast<qsizetype>(offset);
    qsizetype length = 0;
    while (length < available && start[length] != '\0') {
        ++length;
    }
    return QString::fromLatin1(start, length).trimmed();
}

QString normalizedSerial(const QString &value)
{
    QString normalized;
    normalized.reserve(value.size());
    for (const QChar character : value) {
        if (character.isLetterOrNumber()) {
            normalized.append(character.toUpper());
        }
    }
    return normalized;
}

// Deliberately loose: WMI and the storage descriptor can differ in padding, punctuation or a
// vendor prefix. A missing serial on either side proves nothing, so it is not a mismatch.
bool serialsAgree(const QString &reported, const QString &expected)
{
    const QString a = normalizedSerial(reported);
    const QString b = normalizedSerial(expected);
    if (a.isEmpty() || b.isEmpty()) {
        return true;
    }
    return a == b || a.contains(b) || b.contains(a);
}

// Read the header first for the size: a fixed buffer fails outright on long vendor/product strings.
bool readStorageDeviceDescriptor(HANDLE handle, QByteArray *buffer)
{
    STORAGE_PROPERTY_QUERY query = {};
    query.PropertyId = StorageDeviceProperty;
    query.QueryType = PropertyStandardQuery;

    STORAGE_DESCRIPTOR_HEADER header = {};
    DWORD returned = 0;
    if (!DeviceIoControl(
            handle, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &header, sizeof(header), &returned, nullptr)) {
        return false;
    }
    if (returned < sizeof(header) || header.Size < sizeof(STORAGE_DEVICE_DESCRIPTOR) || header.Size > 64 * 1024) {
        SetLastError(ERROR_INVALID_DATA);
        return false;
    }

    QByteArray full(static_cast<int>(header.Size), '\0');
    returned = 0;
    if (!DeviceIoControl(
            handle,
            IOCTL_STORAGE_QUERY_PROPERTY,
            &query,
            sizeof(query),
            full.data(),
            static_cast<DWORD>(full.size()),
            &returned,
            nullptr)) {
        return false;
    }
    if (returned < sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
        SetLastError(ERROR_INVALID_DATA);
        return false;
    }

    full.resize(static_cast<int>(returned));
    *buffer = full;
    return true;
}

} // namespace

bool isMediaErrorCode(DWORD code)
{
    switch (code) {
    case ERROR_IO_DEVICE:
    case ERROR_CRC:
    case ERROR_SECTOR_NOT_FOUND:
    case ERROR_SEEK:
    case ERROR_WRITE_FAULT:
    case ERROR_READ_FAULT:
    case ERROR_GEN_FAILURE:
    case ERROR_DEVICE_HARDWARE_ERROR:
    case ERROR_DISK_OPERATION_FAILED:
        return true;
    default:
        return false;
    }
}

DWORD RawWriteRetry::write(
    const std::function<DWORD(DWORD *)> &attempt, const std::function<void()> &wait, DWORD *written)
{
    for (;;) {
        *written = 0;
        const DWORD code = attempt(written);
        if (code == ERROR_SUCCESS && *written > 0) {
            m_writeAccepted = true;
        }
        // Before the first raw write, Windows may still be removing an old volume.
        if (code != ERROR_NOT_READY || m_writeAccepted || m_notReadyRetries >= MaxNotReadyRetries) {
            return code;
        }
        ++m_notReadyRetries;
        wait();
    }
}

RawDisk::RawDisk(quint32 diskNumber) : m_diskNumber(diskNumber) {}

RawDisk::~RawDisk()
{
    if (m_handle != INVALID_HANDLE_VALUE) {
        if (m_locked) {
            DWORD unused = 0;
            DeviceIoControl(m_handle, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &unused, nullptr);
        }
        CloseHandle(m_handle);
    }
}

bool RawDisk::open(QString *error, QString *displayError)
{
    const QString path = QStringLiteral("\\\\.\\PhysicalDrive%1").arg(m_diskNumber);
    m_handle = CreateFileW(
        reinterpret_cast<LPCWSTR>(path.utf16()),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (m_handle == INVALID_HANDLE_VALUE) {
        setRestoreError(error, displayError, lastError(QT_TRANSLATE_NOOP("usbrestore::Backend", "open the drive")));
        return false;
    }
    return true;
}

bool RawDisk::verifyIdentity(const DiskInfo &expected, QString *error, QString *displayError)
{
    const auto refuse = [error, displayError](const RestoreMessage &text) {
        setRestoreError(error, displayError, text);
        return false;
    };

    if (m_handle == INVALID_HANDLE_VALUE) {
        return refuse(restoreText(QT_TRANSLATE_NOOP(
                                      "usbrestore::Backend",
                                      "Could not verify disk %1 because the drive is not open. Run the restore again."))
                          .arg(m_diskNumber));
    }

    DWORD returned = 0;

    STORAGE_DEVICE_NUMBER deviceNumber = {};
    if (!DeviceIoControl(
            m_handle,
            IOCTL_STORAGE_GET_DEVICE_NUMBER,
            nullptr,
            0,
            &deviceNumber,
            sizeof(deviceNumber),
            &returned,
            nullptr)) {
        return refuse(lastError(QT_TRANSLATE_NOOP("usbrestore::Backend", "read the device number")));
    }
    if (deviceNumber.DeviceType != FILE_DEVICE_DISK) {
        return refuse(restoreText(QT_TRANSLATE_NOOP(
                                      "usbrestore::Backend",
                                      "Could not verify disk %1 because the opened device is not a disk. "
                                      "Refresh the list and select the USB drive again."))
                          .arg(m_diskNumber));
    }
    if (deviceNumber.DeviceNumber != m_diskNumber || deviceNumber.PartitionNumber > 0) {
        return refuse(restoreText(QT_TRANSLATE_NOOP(
                                      "usbrestore::Backend",
                                      "The opened handle points at disk %1, not the whole of disk %2. "
                                      "Refresh the list and select the USB drive again."))
                          .arg(deviceNumber.DeviceNumber, m_diskNumber));
    }

    // Re-read from the device, not the WMI snapshot, so a replug since enumeration is caught.
    QByteArray descriptorBuffer;
    if (!readStorageDeviceDescriptor(m_handle, &descriptorBuffer)) {
        return refuse(lastError(QT_TRANSLATE_NOOP("usbrestore::Backend", "read the storage properties")));
    }

    const auto *descriptor = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR *>(descriptorBuffer.constData());
    if (descriptor->BusType != BusTypeUsb) {
        return refuse(restoreText(QT_TRANSLATE_NOOP(
                                      "usbrestore::Backend",
                                      "Disk %1 is not on the USB bus. Refresh the list and select a USB drive."))
                          .arg(m_diskNumber));
    }

    if (!serialsAgree(serialFromDescriptor(descriptorBuffer), expected.serialNumber)) {
        return refuse(restoreText(QT_TRANSLATE_NOOP(
                                      "usbrestore::Backend",
                                      "Disk %1 reports a different serial number than the disk that was selected. "
                                      "Refresh the list and select the USB drive again."))
                          .arg(m_diskNumber));
    }

    GET_LENGTH_INFORMATION length = {};
    if (!DeviceIoControl(
            m_handle, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0, &length, sizeof(length), &returned, nullptr)) {
        return refuse(lastError(QT_TRANSLATE_NOOP("usbrestore::Backend", "read the drive size")));
    }
    const auto reportedSize = static_cast<std::uint64_t>(length.Length.QuadPart);
    if (expected.size != 0 && reportedSize != expected.size) {
        return refuse(
            restoreText(QT_TRANSLATE_NOOP(
                            "usbrestore::Backend",
                            "Disk %1 now reports %2 instead of the %3 that was selected. "
                            "Refresh the list and select the USB drive again."))
                .arg(m_diskNumber, formatByteSizeMessage(reportedSize), formatByteSizeMessage(expected.size)));
    }

    DISK_GEOMETRY_EX geometry = {};
    if (DeviceIoControl(
            m_handle, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, nullptr, 0, &geometry, sizeof(geometry), &returned, nullptr)) {
        const auto reportedSectorSize = static_cast<quint32>(geometry.Geometry.BytesPerSector);
        if (reportedSectorSize != 0 && expected.sectorSize != 0 && reportedSectorSize != expected.sectorSize) {
            return refuse(restoreText(QT_TRANSLATE_NOOP(
                                          "usbrestore::Backend",
                                          "Disk %1 reports %2-byte sectors instead of the %3-byte sectors that "
                                          "were selected. Refresh the list and select the USB drive again."))
                              .arg(m_diskNumber, reportedSectorSize, expected.sectorSize));
        }
    }

    if (!DeviceIoControl(m_handle, IOCTL_DISK_IS_WRITABLE, nullptr, 0, nullptr, 0, &returned, nullptr)) {
        return refuse(lastError(QT_TRANSLATE_NOOP("usbrestore::Backend", "check write access")));
    }

    return true;
}

bool RawDisk::lock(QString *error, QString *displayError)
{
    DWORD unused = 0;
    DWORD code = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 10; ++attempt) {
        if (DeviceIoControl(m_handle, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &unused, nullptr)) {
            m_locked = true;
            return true;
        }
        code = GetLastError();
        // Physical-drive handles can reject this volume-only control permanently.
        if (code != ERROR_ACCESS_DENIED && code != ERROR_SHARING_VIOLATION && code != ERROR_LOCK_VIOLATION &&
            code != ERROR_BUSY) {
            break;
        }
        if (attempt < 9) {
            Sleep(500);
        }
    }
    setRestoreError(
        error,
        displayError,
        windowsDeviceErrorMessage(
            restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Could not lock the drive on disk %1"))
                .arg(m_diskNumber),
            code));
    return false;
}

bool RawDisk::allowExtendedIo(QString *error, QString *displayError)
{
    DWORD unused = 0;
    if (!DeviceIoControl(m_handle, FSCTL_ALLOW_EXTENDED_DASD_IO, nullptr, 0, nullptr, 0, &unused, nullptr)) {
        setRestoreError(
            error, displayError, lastError(QT_TRANSLATE_NOOP("usbrestore::Backend", "enable extended disk I/O")));
        return false;
    }
    return true;
}

bool RawDisk::refreshLayout(QString *error, QString *displayError)
{
    DWORD unused = 0;
    if (!DeviceIoControl(m_handle, IOCTL_DISK_UPDATE_PROPERTIES, nullptr, 0, nullptr, 0, &unused, nullptr)) {
        setRestoreError(
            error, displayError, lastError(QT_TRANSLATE_NOOP("usbrestore::Backend", "refresh the disk properties")));
        return false;
    }
    return true;
}

bool RawDisk::clearPartitionSignatures(
    std::uint64_t diskSize, quint32 sectorSize, QString *error, QString *displayError)
{
    const SignatureClearRange clear = signatureClearRange(diskSize, sectorSize);
    if (clear.bytes == 0) {
        setRestoreError(
            error,
            displayError,
            restoreText(QT_TRANSLATE_NOOP(
                            "usbrestore::Backend", "Disk %1 is too small to clear safely. Select a larger USB drive."))
                .arg(m_diskNumber));
        return false;
    }

    if (!writeZeros(0, clear.bytes, clear.sectorSize, error, displayError)) {
        return false;
    }
    if (!writeZeros(clear.tailOffset, clear.bytes, clear.sectorSize, error, displayError)) {
        return false;
    }

    FlushFileBuffers(m_handle);
    refreshLayout(nullptr);
    return true;
}

bool RawDisk::probeCapacity(
    std::uint64_t diskSize,
    quint32 sectorSize,
    CapacityVerdict *verdict,
    CapacityProbeFailure *probeFailure,
    RestoreReporter *reporter,
    QString *error,
    QString *displayError)
{
    const CapacityProbe probe = planCapacityProbe(diskSize, sectorSize);
    if (probe.offsets.isEmpty()) {
        if (reporter) {
            reporter->detail(QStringLiteral("Capacity check skipped: disk %1 is too small to probe").arg(m_diskNumber));
        }
        *verdict = {};
        return true;
    }

    // ReOpenFile reaches the object this handle already holds, so it cannot land on another disk.
    HANDLE handle = ReOpenFile(
        m_handle,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH);
    const bool uncached = handle != INVALID_HANDLE_VALUE;
    if (!uncached) {
        if (reporter) {
            reporter->detail(
                QStringLiteral("Capacity check uses the restore handle: an uncached handle was refused (%1)")
                    .arg(GetLastError()));
        }
        handle = m_handle;
    }
    const auto closeHandle = qScopeGuard([handle, uncached]() {
        if (uncached) {
            CloseHandle(handle);
        }
    });

    // Uncached I/O needs a sector-aligned buffer; VirtualAlloc gives a page-aligned one.
    const auto bytes = static_cast<DWORD>(probe.blockBytes);
    char *buffer = static_cast<char *>(VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!buffer) {
        setRestoreError(
            error,
            displayError,
            lastError(QT_TRANSLATE_NOOP("usbrestore::Backend", "reserve memory for the capacity check")));
        return false;
    }
    const auto freeBuffer = qScopeGuard([buffer]() { VirtualFree(buffer, 0, MEM_RELEASE); });

    DWORD lastFailureCode = ERROR_SUCCESS;
    const auto failure = [&](const char *operation, std::uint64_t offset, DWORD code) {
        lastFailureCode = code;
        setRestoreError(
            error,
            displayError,
            windowsDeviceErrorMessage(
                restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Could not %1 disk %2 at byte %3"))
                    .arg(restoreText(operation), m_diskNumber, QString::number(offset)),
                code));
        return false;
    };

    CapacityProbeDevice calls;
    calls.write = [&](std::uint64_t offset, const QByteArray &block) {
        std::memcpy(buffer, block.constData(), bytes);
        DWORD written = 0;
        const DWORD code = writeAt(handle, offset, buffer, bytes, &written);
        if (code != ERROR_SUCCESS || written != bytes) {
            return failure(
                QT_TRANSLATE_NOOP("usbrestore::Backend", "write the capacity check to"),
                offset,
                code == ERROR_SUCCESS ? ERROR_WRITE_FAULT : code);
        }
        return true;
    };
    calls.flush = [&]() {
        if (!FlushFileBuffers(handle)) {
            return failure(QT_TRANSLATE_NOOP("usbrestore::Backend", "flush the capacity check to"), 0, GetLastError());
        }
        return true;
    };
    calls.read = [&](std::uint64_t offset, QByteArray *block) {
        OVERLAPPED position = positionAt(offset);
        DWORD read = 0;
        if (!ReadFile(handle, buffer, bytes, &read, &position)) {
            return failure(
                QT_TRANSLATE_NOOP("usbrestore::Backend", "read the capacity check from"), offset, GetLastError());
        }
        if (read != bytes) {
            return failure(
                QT_TRANSLATE_NOOP("usbrestore::Backend", "read the capacity check from"), offset, ERROR_READ_FAULT);
        }
        *block = QByteArray(buffer, static_cast<qsizetype>(bytes));
        return true;
    };
    int lastQuarter = 0;
    calls.progress = [&](int done, int total) {
        const int quarter = done * 4 / total;
        if (reporter && quarter > lastQuarter && quarter < 4) {
            lastQuarter = quarter;
            reporter->detail(QStringLiteral("Capacity check %1% done").arg(quarter * 25));
        }
    };
    if (!runCapacityProbe(probe, QRandomGenerator::system()->generate64(), calls, verdict, probeFailure)) {
        if (probeFailure) {
            probeFailure->mediaError = isMediaErrorCode(lastFailureCode);
        }
        return false;
    }
    if (reporter) {
        reporter->detail(QStringLiteral("Capacity check wrote and read back %1 blocks of %2 bytes: %3")
                             .arg(probe.offsets.size())
                             .arg(probe.blockBytes)
                             .arg(
                                 verdict->genuine ? QStringLiteral("all intact")
                                                  : QStringLiteral("%1 lost, %2 found under another offset")
                                                        .arg(verdict->lostBlocks)
                                                        .arg(verdict->misplacedBlocks)));
    }
    return true;
}

bool RawDisk::setRaw(QString *error, QString *displayError)
{
    CREATE_DISK createDisk = {};
    createDisk.PartitionStyle = PARTITION_STYLE_RAW;
    DWORD unused = 0;
    if (!DeviceIoControl(
            m_handle, IOCTL_DISK_CREATE_DISK, &createDisk, sizeof(createDisk), nullptr, 0, &unused, nullptr)) {
        setRestoreError(
            error, displayError, lastError(QT_TRANSLATE_NOOP("usbrestore::Backend", "reset the partition table")));
        return false;
    }
    refreshLayout(nullptr);
    return true;
}

bool RawDisk::replaceLayoutWithEmptyGpt(QString *error, QString *displayError)
{
    // A RAW or MBR reset keeps the old boot code, and with its jump instruction Windows can take the
    // disk for a superfloppy again; the GPT's protective MBR replaces it.
    GUID diskId = {};
    if (!createGptDisk(&diskId, error, displayError)) {
        return false;
    }

    QString readError;
    QString displayReadError;
    for (int attempt = 0; attempt < 20; ++attempt) {
        refreshLayout(nullptr);
        bool hasPartitions = true;
        readError.clear();
        if (layoutHasPartitions(&hasPartitions, &readError, &displayReadError) && !hasPartitions) {
            return true;
        }
        Sleep(250);
    }
    setRestoreError(
        error,
        displayError,
        readError.isEmpty()
            ? restoreText(QT_TRANSLATE_NOOP(
                              "usbrestore::Backend",
                              "Windows still lists a partition on disk %1 after an empty partition table was "
                              "written. Unplug the USB disk, plug it back in and run the restore again."))
                  .arg(m_diskNumber)
            : RestoreMessage{readError, displayReadError});
    return false;
}

bool RawDisk::createGptDisk(GUID *diskId, QString *error, QString *displayError)
{
    if (FAILED(CoCreateGuid(diskId))) {
        setRestoreError(
            error,
            displayError,
            restoreText(QT_TRANSLATE_NOOP(
                            "usbrestore::Backend",
                            "Could not generate an identifier for a partition table on disk %1. Run the "
                            "restore again."))
                .arg(m_diskNumber));
        return false;
    }

    CREATE_DISK createDisk = {};
    createDisk.PartitionStyle = PARTITION_STYLE_GPT;
    createDisk.Gpt.DiskId = *diskId;
    DWORD unused = 0;
    if (!DeviceIoControl(
            m_handle, IOCTL_DISK_CREATE_DISK, &createDisk, sizeof(createDisk), nullptr, 0, &unused, nullptr)) {
        setRestoreError(
            error, displayError, lastError(QT_TRANSLATE_NOOP("usbrestore::Backend", "write the GPT partition table")));
        return false;
    }
    return true;
}

// Fails rather than guessing when the layout cannot be read.
bool RawDisk::layoutHasPartitions(bool *hasPartitions, QString *error, QString *displayError) const
{
    constexpr int MaxEntries = 128;
    const int entriesOffset = static_cast<int>(offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry));
    QByteArray buffer(entriesOffset + static_cast<int>(sizeof(PARTITION_INFORMATION_EX)) * MaxEntries, '\0');
    DWORD returned = 0;
    if (!DeviceIoControl(
            m_handle,
            IOCTL_DISK_GET_DRIVE_LAYOUT_EX,
            nullptr,
            0,
            buffer.data(),
            static_cast<DWORD>(buffer.size()),
            &returned,
            nullptr)) {
        setRestoreError(
            error, displayError, lastError(QT_TRANSLATE_NOOP("usbrestore::Backend", "read the partition table")));
        return false;
    }
    if (returned < static_cast<DWORD>(entriesOffset)) {
        setRestoreError(
            error,
            displayError,
            restoreText(
                QT_TRANSLATE_NOOP(
                    "usbrestore::Backend",
                    "Windows returned an incomplete partition table for disk %1. Unplug the drive, plug it back "
                    "in and try again."))
                .arg(m_diskNumber));
        return false;
    }

    const auto *layout = reinterpret_cast<const DRIVE_LAYOUT_INFORMATION_EX *>(buffer.constData());
    const std::uint32_t count =
        boundedEntryCount(layout->PartitionCount, returned, entriesOffset, sizeof(PARTITION_INFORMATION_EX));
    *hasPartitions = false;
    for (std::uint32_t index = 0; index < count; ++index) {
        if (layout->PartitionEntry[index].PartitionLength.QuadPart > 0) {
            *hasPartitions = true;
            break;
        }
    }
    return true;
}

bool RawDisk::createSinglePartition(
    PartitionStyle style,
    FileSystemType fileSystem,
    std::uint64_t diskSize,
    quint32 sectorSize,
    QString *error,
    QString *displayError)
{
    const GptLayout layout = calculateGptLayout(diskSize, sectorSize);
    if (const RestoreMessage failure{
            partitionLayoutError(style, layout, sectorSize),
            partitionLayoutError(style, layout, sectorSize, TextMode::Display)};
        !failure.english.isEmpty()) {
        setRestoreError(
            error,
            displayError,
            restoreText(QT_TRANSLATE_NOOP(
                            "usbrestore::Backend",
                            "Could not create a partition on disk %1: %2 Select a supported partition layout "
                            "or a different USB drive."))
                .arg(m_diskNumber, failure));
        return false;
    }

    if (style == PartitionStyle::Mbr) {
        return createSingleMbrPartition(layout, fileSystem, sectorSize, error, displayError);
    }

    GUID diskId = {};
    if (!createGptDisk(&diskId, error, displayError) || !refreshLayout(error, displayError)) {
        return false;
    }

    DRIVE_LAYOUT_INFORMATION_EX driveLayout = {};
    driveLayout.PartitionStyle = PARTITION_STYLE_GPT;
    driveLayout.PartitionCount = 1;
    driveLayout.Gpt.DiskId = diskId;
    driveLayout.Gpt.StartingUsableOffset.QuadPart = static_cast<LONGLONG>(layout.startOffset);
    driveLayout.Gpt.UsableLength.QuadPart = static_cast<LONGLONG>(layout.length);
    driveLayout.Gpt.MaxPartitionCount = 128;

    PARTITION_INFORMATION_EX &partition = driveLayout.PartitionEntry[0];
    partition.PartitionStyle = PARTITION_STYLE_GPT;
    partition.StartingOffset.QuadPart = static_cast<LONGLONG>(layout.startOffset);
    partition.PartitionLength.QuadPart = static_cast<LONGLONG>(layout.length);
    partition.PartitionNumber = 1;
    partition.RewritePartition = TRUE;
    partition.Gpt.PartitionType = BasicDataPartitionGuid;
    partition.Gpt.Attributes = 0;
    if (FAILED(CoCreateGuid(&partition.Gpt.PartitionId))) {
        setRestoreError(
            error,
            displayError,
            restoreText(QT_TRANSLATE_NOOP(
                            "usbrestore::Backend",
                            "Could not generate a partition identifier for disk %1. Run the restore again."))
                .arg(m_diskNumber));
        return false;
    }
    wcscpy_s(partition.Gpt.Name, L"USB");

    DWORD unused = 0;
    if (!DeviceIoControl(
            m_handle,
            IOCTL_DISK_SET_DRIVE_LAYOUT_EX,
            &driveLayout,
            sizeof(driveLayout),
            nullptr,
            0,
            &unused,
            nullptr)) {
        setRestoreError(
            error, displayError, lastError(QT_TRANSLATE_NOOP("usbrestore::Backend", "create the GPT partition")));
        return false;
    }

    return refreshLayout(error, displayError);
}

bool RawDisk::createSingleMbrPartition(
    const GptLayout &layout, FileSystemType fileSystem, quint32 sectorSize, QString *error, QString *displayError)
{
    const std::uint64_t sector = sectorSize;

    GUID signatureSource = {};
    if (FAILED(CoCreateGuid(&signatureSource))) {
        setRestoreError(
            error,
            displayError,
            restoreText(
                QT_TRANSLATE_NOOP(
                    "usbrestore::Backend", "Could not generate an MBR signature for disk %1. Run the restore again."))
                .arg(m_diskNumber));
        return false;
    }

    CREATE_DISK createDisk = {};
    createDisk.PartitionStyle = PARTITION_STYLE_MBR;
    createDisk.Mbr.Signature = signatureSource.Data1;

    DWORD unused = 0;
    if (!DeviceIoControl(
            m_handle, IOCTL_DISK_CREATE_DISK, &createDisk, sizeof(createDisk), nullptr, 0, &unused, nullptr)) {
        setRestoreError(
            error, displayError, lastError(QT_TRANSLATE_NOOP("usbrestore::Backend", "write the MBR partition table")));
        return false;
    }
    if (!refreshLayout(error, displayError)) {
        return false;
    }

    // IOCTL_DISK_SET_DRIVE_LAYOUT_EX rejects any MBR count but four; the unused
    // slots are rewritten empty so nothing of the old table survives.
    constexpr int MbrPartitionCount = 4;
    const int layoutBytes = static_cast<int>(offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry)) +
                            static_cast<int>(sizeof(PARTITION_INFORMATION_EX)) * MbrPartitionCount;
    QByteArray buffer(layoutBytes, '\0');

    auto *driveLayout = reinterpret_cast<DRIVE_LAYOUT_INFORMATION_EX *>(buffer.data());
    driveLayout->PartitionStyle = PARTITION_STYLE_MBR;
    driveLayout->PartitionCount = MbrPartitionCount;
    driveLayout->Mbr.Signature = signatureSource.Data1;

    PARTITION_INFORMATION_EX &partition = driveLayout->PartitionEntry[0];
    partition.PartitionStyle = PARTITION_STYLE_MBR;
    partition.StartingOffset.QuadPart = static_cast<LONGLONG>(layout.startOffset);
    partition.PartitionLength.QuadPart = static_cast<LONGLONG>(layout.length);
    partition.PartitionNumber = 1;
    partition.RewritePartition = TRUE;
    // 0x07 for exFAT/NTFS, 0x0C for FAT32 LBA; older devices check this to recognise the stick.
    partition.Mbr.PartitionType = mbrPartitionType(fileSystem);
    partition.Mbr.BootIndicator = FALSE;
    partition.Mbr.RecognizedPartition = TRUE;
    partition.Mbr.HiddenSectors = static_cast<DWORD>(layout.startOffset / sector);

    for (int i = 1; i < MbrPartitionCount; ++i) {
        driveLayout->PartitionEntry[i].PartitionStyle = PARTITION_STYLE_MBR;
        driveLayout->PartitionEntry[i].RewritePartition = TRUE;
    }

    if (!DeviceIoControl(
            m_handle,
            IOCTL_DISK_SET_DRIVE_LAYOUT_EX,
            buffer.data(),
            static_cast<DWORD>(buffer.size()),
            nullptr,
            0,
            &unused,
            nullptr)) {
        setRestoreError(
            error, displayError, lastError(QT_TRANSLATE_NOOP("usbrestore::Backend", "create the MBR partition")));
        return false;
    }

    return refreshLayout(error, displayError);
}

DWORD RawDisk::writeAt(HANDLE handle, std::uint64_t offset, const char *data, DWORD bytes, DWORD *written)
{
    return m_writeRetry.write(
        [=](DWORD *count) -> DWORD {
            OVERLAPPED position = positionAt(offset);
            return WriteFile(handle, data, bytes, count, &position) ? ERROR_SUCCESS : GetLastError();
        },
        []() { Sleep(NotReadyRetryDelayMs); },
        written);
}

bool RawDisk::writeZeros(
    std::uint64_t offset, std::uint64_t bytes, quint32 sectorSize, QString *error, QString *displayError)
{
    if (bytes == 0) {
        return true;
    }

    const RestoreMessage unaligned{
        unalignedZeroRangeError(offset, bytes, sectorSize),
        unalignedZeroRangeError(offset, bytes, sectorSize, TextMode::Display)};
    if (!unaligned.english.isEmpty()) {
        setRestoreError(
            error,
            displayError,
            restoreText(QT_TRANSLATE_NOOP(
                            "usbrestore::Backend",
                            "Could not clear old signatures on disk %1: %2 Restart the app and try again."))
                .arg(m_diskNumber, unaligned));
        return false;
    }

    // Raw physical-drive writes must be whole sectors.
    const std::uint64_t sector = sectorSize == 0 ? 512 : sectorSize;
    const auto bufferSize = static_cast<int>(alignDown(1024ull * 1024ull, sector));
    QByteArray buffer(bufferSize > 0 ? bufferSize : static_cast<int>(sector), '\0');

    std::uint64_t remaining = bytes;
    while (remaining > 0) {
        const auto toWrite =
            static_cast<DWORD>(qMin<std::uint64_t>(remaining, static_cast<std::uint64_t>(buffer.size())));
        DWORD written = 0;
        const DWORD code = writeAt(m_handle, offset + (bytes - remaining), buffer.constData(), toWrite, &written);
        if (code != ERROR_SUCCESS) {
            setRestoreError(
                error,
                displayError,
                windowsDeviceErrorMessage(
                    restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Could not clear old signatures on disk %1"))
                        .arg(m_diskNumber),
                    code));
            return false;
        }
        if (written == 0) {
            setRestoreError(
                error,
                displayError,
                restoreText(QT_TRANSLATE_NOOP(
                                "usbrestore::Backend",
                                "Disk %1 stopped accepting writes while clearing old signatures. "
                                "Unplug the drive, plug it back in and try again; if it keeps happening, "
                                "try another USB port or replace the drive."))
                    .arg(m_diskNumber));
            return false;
        }
        remaining -= written;
    }
    return true;
}

RestoreMessage RawDisk::lastError(const char *operation) const
{
    const DWORD code = GetLastError();
    return windowsDeviceErrorMessage(
        restoreText(QT_TRANSLATE_NOOP("usbrestore::Backend", "Could not %1 on disk %2"))
            .arg(restoreText(operation), m_diskNumber),
        code);
}

} // namespace usbrestore
