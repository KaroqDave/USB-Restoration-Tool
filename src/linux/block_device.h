#pragma once

#include "core/restore_message.h"

#include "core/disk.h"
#include "linux/sysfs.h"

#include <QByteArray>
#include <QString>

#include <cstdint>
#include <optional>

namespace usbrestore {

// A syscall on a device failed. errno is the fact; the wording is for the person
// holding the drive, so it names the device, says what went wrong, and what to do next.
RestoreMessage deviceErrorMessage(const RestoreMessage &context, int errorNumber);

// Errors the drive itself returns, as opposed to the device being held, refused or gone.
bool isMediaErrorNumber(int errorNumber);

// The Linux counterpart of RawDisk.
class BlockDevice {
  public:
    enum class Access {
        // Read-only and shared, usable before anything has been unmounted.
        Inspect,
        // O_EXCL fails while any partition is mounted or claimed, so no
        // filesystem can be live underneath a started restore.
        Exclusive,
    };

    explicit BlockDevice(QString devicePath);
    ~BlockDevice();

    BlockDevice(const BlockDevice &) = delete;
    BlockDevice &operator=(const BlockDevice &) = delete;

    bool open(Access access, QString *error = nullptr, QString *displayError = nullptr);
    void close();

    // Asked of the descriptor, not the path: a device node can be re-created
    // pointing elsewhere between one open and the next.
    bool verifyIdentity(const DiskInfo &expected, QString *error = nullptr, QString *displayError = nullptr);

    // Never reused, so a replacement stick gets a new one even under the same
    // name. False before kernel 5.15.
    bool diskSequence(std::uint64_t *sequence) const;

    // Whether this node is a partition of `diskName`, and of the disk instance
    // with `expectedSequence` when one is given.
    bool verifyPartitionOf(
        const QString &diskName,
        const std::optional<std::uint64_t> &expectedSequence,
        QString *error = nullptr,
        QString *displayError = nullptr) const;

    std::uint64_t sizeInBytes() const;
    quint32 logicalSectorSize() const;
    int descriptor() const { return m_fd; }

    bool
    writeAt(std::uint64_t offset, const QByteArray &data, QString *error = nullptr, QString *displayError = nullptr);
    bool writeZeros(
        std::uint64_t offset,
        std::uint64_t bytes,
        quint32 sectorSize,
        QString *error = nullptr,
        QString *displayError = nullptr);
    bool flush(QString *error = nullptr, QString *displayError = nullptr);

    // Unlike flush(), fails if the kernel keeps its cached copy, which a read-back would see instead
    // of the drive.
    bool dropReadCache(QString *error = nullptr, QString *displayError = nullptr);

    // errno of the last failed writeAt() or readAt(), 0 after a success; a stalled write counts as EIO.
    int lastIoErrorNumber() const { return m_lastIoError; }

    bool readAt(
        std::uint64_t offset,
        qsizetype bytes,
        QByteArray *data,
        QString *error = nullptr,
        QString *displayError = nullptr) const;
    bool readInto(
        std::uint64_t offset,
        char *data,
        qsizetype bytes,
        QString *error = nullptr,
        QString *displayError = nullptr) const;

    // A second descriptor on this same open device, O_DIRECT instead of O_SYNC: writes skip the
    // flush each O_SYNC write costs, yet still fail on the block that failed. Buffers must be aligned.
    bool openDirectTwin(BlockDevice *twin, QString *error = nullptr, QString *displayError = nullptr) const;

    bool rereadPartitionTable(QString *error = nullptr, QString *displayError = nullptr);

  private:
    // Refuses an open node that is not a block device.
    bool blockDeviceNumber(DeviceNumber *number, QString *error, QString *displayError) const;

    QString m_devicePath;
    int m_fd = -1;
    mutable int m_lastIoError = 0;
};

// Exposed so tests can check that loop-mapping errors do not blame the USB drive.
RestoreMessage loopErrorMessage(const RestoreMessage &operation, int errorNumber, const RestoreMessage &advice);

// The kernel retains the backing file, so a formatter never reopens the USB pathname.
class LoopDevice {
  public:
    ~LoopDevice();
    LoopDevice() = default;
    LoopDevice(const LoopDevice &) = delete;
    LoopDevice &operator=(const LoopDevice &) = delete;

    bool configure(
        int backingDescriptor,
        std::uint64_t offset,
        std::uint64_t length,
        quint32 sectorSize,
        QString *error,
        QString *displayError = nullptr);
    bool prepareForFormatting(QString *error, QString *displayError = nullptr);
    bool detach(QString *error, QString *displayError = nullptr);
    QString path() const { return m_path; }

  private:
    void releaseClaim();
    int m_fd = -1;
    int m_claimFd = -1;
    QString m_path;
};

} // namespace usbrestore
