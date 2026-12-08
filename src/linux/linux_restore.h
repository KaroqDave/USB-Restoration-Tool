#pragma once

#include "platform/disk_service.h"

namespace usbrestore {

// Runs in the root GUI or in the helper, so it re-derives every fact it relies on:
// the caller supplies a request, never a conclusion.

// Not on the DiskService so the GUI and the helper ask the same question.
bool canCreateFileSystemOn(
    FileSystemType fileSystem, const DiskInfo &disk, QString *reason, QString *displayReason = nullptr);

bool formatLinuxPartition(
    FileSystemType fileSystem,
    const QString &tool,
    const QString &partitionPath,
    const QString &label,
    std::uint64_t partitionStartSector,
    RestoreReporter &reporter,
    QString *error,
    QString *displayError = nullptr);

class BlockDevice;
class LoopDevice;

// The Format and RereadPartitionTable steps. The table is re-read even when formatting
// fails, and `diskSequence` is the instance the new partition must belong to.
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
    QString *displayError = nullptr);

// The ProbeCapacity step, through the verified exclusive descriptor. Refuses a drive whose
// writes do not read back where they were written.
bool probeLinuxCapacity(
    BlockDevice &device,
    const DiskInfo &disk,
    RestoreReporter &reporter,
    QString *error,
    QString *displayError = nullptr);

// The WaitForPartition check. Closing the disk makes udev re-read the table again, so the
// partition can vanish or briefly belong to no disk; only a different disk instance is final.
bool waitForNewPartition(
    const QString &diskName,
    std::uint64_t diskSequence,
    int timeoutMs,
    RestoreReporter &reporter,
    QString *partitionPath,
    QString *error,
    QString *displayError = nullptr);

// Reports its steps in the order of linuxRestorePlan().
bool performLinuxRestore(
    const RestoreRequest &request,
    RestoreReporter &reporter,
    RestoreResult *result,
    QString *error,
    QString *displayError = nullptr);

} // namespace usbrestore
