#pragma once

#include "core/disk.h"
#include "core/restore_message.h"
#include "core/safety.h"

#include <QString>
#include <QVector>

#include <functional>
#include <memory>

namespace usbrestore {

struct RestoreRequest {
    DiskInfo disk;
    PartitionStyle style = PartitionStyle::Gpt;
    FileSystemType fileSystem = FileSystemType::ExFat;
    QString volumeLabel;
    RestoreGuard guard;
    // Resolved display language for the helper. Windows does not use it.
    Language displayLanguage = Language::English;
    // Off skips the counterfeit check; the step is still reported so the plan keeps its shape.
    bool checkCapacity = true;
};

struct RestoreResult {
    // "E:\" on Windows; the device node on Linux, where mounting is left to the desktop.
    QString location;
};

// Implemented by the worker that owns the thread, so backends never touch Qt signals.
class RestoreReporter {
  public:
    virtual ~RestoreReporter() = default;

    // Exactly totalRestoreSteps() calls on success; only the English half belongs in a log.
    virtual void step(const RestoreMessage &message) = 0;

    // Log only.
    virtual void detail(const QString &message) = 0;

    // Checked only where stopping is harmless; never abandon a restore once writing began.
    virtual bool cancelRequested() const = 0;
};

// Backends report steps through this so a call that drifts from the plan shows up.
inline void reportPlannedStep(
    RestoreStepCounter &counter, RestoreReporter &reporter, RestoreStep step, const RestoreRequest &request)
{
    const auto message = restoreStepMessage(step, request.style, request.fileSystem, request.checkCapacity);
    if (counter.advance(step) == 0) {
        Q_ASSERT_X(false, "reportPlannedStep", "restore step out of plan order");
        reporter.detail(QStringLiteral("Internal: \"%1\" is out of order in the restore plan.").arg(message.english));
    }
    reporter.step(message);
}

// For display only: the helper re-derives every fact, so no safety decision may use it.
enum class PrivilegeMode {
    // Windows elevated, or Linux under sudo / the AppImage run as root.
    Elevated,
    // A root helper writes after polkit grants that one restore.
    Helper,
    None,
};

// Holds a device-change subscription; destroying it stops the callbacks.
class DeviceWatch {
  public:
    virtual ~DeviceWatch() = default;
};

class DiskService {
  public:
    virtual ~DiskService() = default;

    static std::unique_ptr<DiskService> create();

    virtual PrivilegeMode privilegeMode() const = 0;

    bool isPrivileged() const { return privilegeMode() != PrivilegeMode::None; }

    virtual QString privilegeHint() const = 0;

    // A RestoreMessage, so a scan failure left on screen can follow a language change.
    virtual QVector<DiskInfo> listUsbDisks(RestoreMessage *error = nullptr) const = 0;

    // `changed` runs on the calling thread, in bursts, and only prompts a rescan. Null when the
    // platform cannot watch; Refresh still works.
    virtual std::unique_ptr<DeviceWatch> watchDevices(std::function<void()> /*changed*/) const { return nullptr; }

    virtual bool refreshDisk(
        const DiskInfo &disk, DiskInfo *current, QString *error = nullptr, QString *displayError = nullptr) const = 0;

    virtual RestoreGuard restoreGuard() const = 0;

    // The GUI offers these rather than assuming from the OS it was compiled for.
    virtual QVector<FileSystemType> supportedFileSystems() const = 0;

    // Windows imposes FAT32 size limits that Linux does not.
    virtual bool canFormatFileSystem(
        FileSystemType type,
        const DiskInfo &disk,
        QString *reason = nullptr,
        QString *displayReason = nullptr) const = 0;

    virtual const QVector<RestoreStep> &restorePlan() const = 0;
    int totalRestoreSteps() const { return static_cast<int>(restorePlan().size()); }

    // 1-based, from the backend's plan in core/restore_message.cpp. The GUI tells the user
    // whether unplugging is still safe from this.
    int firstDestructiveStep() const { return firstDestructiveStepOf(restorePlan()); }

    // error is always English; displayError is optional UI text with the same diagnostic details.
    virtual bool restore(
        const RestoreRequest &request,
        RestoreReporter &reporter,
        RestoreResult *result,
        QString *error,
        QString *displayError = nullptr) = 0;
};

} // namespace usbrestore
