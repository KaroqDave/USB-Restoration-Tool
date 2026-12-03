#pragma once

#include "core/capacity_probe.h"
#include "core/restore_message.h"

#include "core/disk.h"
#include "core/safety.h"
#include "platform/disk_service.h"

#include <QString>

#include <Windows.h>

#include <cstdint>
#include <functional>

namespace usbrestore {

// Errors the drive itself returns, as opposed to access, sharing or the device being gone. A
// volume Windows has not finished removing refuses writes with ACCESS_DENIED, which says
// nothing about the drive's capacity.
bool isMediaErrorCode(DWORD code);

class RawWriteRetry {
  public:
    DWORD write(const std::function<DWORD(DWORD *)> &attempt, const std::function<void()> &wait, DWORD *written);
    int notReadyRetries() const { return m_notReadyRetries; }

  private:
    bool m_writeAccepted = false;
    int m_notReadyRetries = 0;
};

// Call verifyIdentity() before anything destructive: a disk number is not a stable device name.
class RawDisk {
  public:
    explicit RawDisk(quint32 diskNumber);
    ~RawDisk();

    RawDisk(const RawDisk &) = delete;
    RawDisk &operator=(const RawDisk &) = delete;

    bool open(QString *error = nullptr, QString *displayError = nullptr);

    // Windows can reuse a disk number on replug, so this re-checks the open handle
    // (number, USB bus, size, sector size, serial, writable) against the selection.
    bool verifyIdentity(const DiskInfo &expected, QString *error = nullptr, QString *displayError = nullptr);

    bool lock(QString *error = nullptr, QString *displayError = nullptr);
    bool allowExtendedIo(QString *error = nullptr, QString *displayError = nullptr);
    bool refreshLayout(QString *error = nullptr, QString *displayError = nullptr);

    // Zeroes both ends so no stale MBR, GPT or hybrid-ISO signature is re-detected.
    bool clearPartitionSignatures(
        std::uint64_t diskSize, quint32 sectorSize, QString *error = nullptr, QString *displayError = nullptr);

    bool setRaw(QString *error = nullptr, QString *displayError = nullptr);

    // The ProbeCapacity step. Call it once the disk has no volumes left. Uncached through a second
    // handle to the same device where Windows allows one, so the reads come from the drive. False
    // on an I/O error; the verdict says whether the drive holds what it reports.
    bool probeCapacity(
        std::uint64_t diskSize,
        quint32 sectorSize,
        CapacityVerdict *verdict,
        CapacityProbeFailure *probeFailure = nullptr,
        RestoreReporter *reporter = nullptr,
        QString *error = nullptr,
        QString *displayError = nullptr);

    // Removes whatever partition deletion through WMI could not, such as the whole-disk partition
    // Windows invents for a "superfloppy", and confirms Windows then lists no partition at all.
    bool replaceLayoutWithEmptyGpt(QString *error = nullptr, QString *displayError = nullptr);

    // Writes refused as NOT_READY and retried before the first one landed, so the log can say so.
    int notReadyRetries() const { return m_writeRetry.notReadyRetries(); }

    // Windows writes the table itself, so unlike on Linux no table bytes are built here.
    bool createSinglePartition(
        PartitionStyle style,
        FileSystemType fileSystem,
        std::uint64_t diskSize,
        quint32 sectorSize,
        QString *error = nullptr,
        QString *displayError = nullptr);

  private:
    bool createSingleMbrPartition(
        const GptLayout &layout,
        FileSystemType fileSystem,
        quint32 sectorSize,
        QString *error,
        QString *displayError = nullptr);
    bool createGptDisk(GUID *diskId, QString *error, QString *displayError = nullptr);
    bool writeZeros(
        std::uint64_t offset, std::uint64_t bytes, quint32 sectorSize, QString *error, QString *displayError = nullptr);
    DWORD writeAt(HANDLE handle, std::uint64_t offset, const char *data, DWORD bytes, DWORD *written);
    bool layoutHasPartitions(bool *hasPartitions, QString *error, QString *displayError = nullptr) const;
    RestoreMessage lastError(const char *operation) const;

    quint32 m_diskNumber = 0;
    HANDLE m_handle = INVALID_HANDLE_VALUE;
    bool m_locked = false;
    RawWriteRetry m_writeRetry;
};

} // namespace usbrestore
