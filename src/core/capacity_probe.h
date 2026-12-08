#pragma once

#include "core/language.h"
#include "core/restore_message.h"

#include <QByteArray>
#include <QString>
#include <QVector>

#include <cstdint>
#include <functional>
#include <optional>

namespace usbrestore {

// Blocks tagged with their own offset, spread over the disk, catch a counterfeit that drops or
// wraps writes past its real size. SECURITY.md describes what the sample can and cannot catch.
struct CapacityProbe {
    std::uint64_t blockBytes = 0;
    // Ascending and non-overlapping, all within the disk; the last block ends at the disk's end.
    QVector<std::uint64_t> offsets;
};

// Empty offsets when the disk is too small or its sector size is unsupported.
CapacityProbe planCapacityProbe(std::uint64_t diskSize, quint32 sectorSize);

// The bytes written at `offset`: a header naming the offset and this run's nonce, then filler
// that differs per offset so no two blocks agree anywhere.
QByteArray capacityProbeBlock(const CapacityProbe &probe, std::uint64_t offset, std::uint64_t nonce);

struct CapacityVerdict {
    bool genuine = true;
    // Estimated from address wrapping or a run of lost blocks at the end. Zero when unknown.
    std::uint64_t usableBytes = 0;
    int lostBlocks = 0;
    int misplacedBlocks = 0;
};

// Judges each block as it is read back, so a backend never holds the whole probe in memory.
class CapacityProbeJudge {
  public:
    CapacityProbeJudge(const CapacityProbe &probe, std::uint64_t nonce);
    void check(std::uint64_t offset, const QByteArray &readBack);
    CapacityVerdict verdict() const;

  private:
    CapacityProbe m_probe;
    std::uint64_t m_nonce = 0;
    std::uint64_t m_wrapDistance = 0;
    std::uint64_t m_firstLostOffset = 0;
    std::optional<std::uint64_t> m_lastIntactOffset;
    CapacityVerdict m_verdict;
};

// The device side of a probe. Each call returns false on an I/O error and leaves its own message.
struct CapacityProbeDevice {
    std::function<bool(std::uint64_t offset, const QByteArray &block)> write;
    // Pushes the writes past any cache the host keeps, so the reads come from the drive.
    std::function<bool()> flush;
    std::function<bool(std::uint64_t offset, QByteArray *block)> read;
    // Called after each block is written and after each is read; may be empty.
    std::function<void(int done, int total)> progress;
};

// Where an I/O call failed. A failure after earlier calls succeeded is how many counterfeits
// answer a write or read past their real size.
struct CapacityProbeFailure {
    enum class Stage { Write, Flush, Read };
    Stage stage = Stage::Write;
    // The failing block; a flush has none.
    std::uint64_t offset = 0;
    bool afterSuccessfulIo = false;
    // Set by the backend: an error the drive returned, such as EIO, from a device still attached.
    bool mediaError = false;
};

inline bool suggestsCounterfeit(const CapacityProbeFailure &failure)
{
    return failure.afterSuccessfulIo && failure.mediaError;
}

// Writes every block in ascending order, so a wrapped write overwrites a lower block that was
// written first, then flushes and reads every block back. False on an I/O error.
bool runCapacityProbe(
    const CapacityProbe &probe,
    std::uint64_t nonce,
    const CapacityProbeDevice &device,
    CapacityVerdict *verdict,
    CapacityProbeFailure *failure = nullptr);

// Why a restore stopped on a counterfeit drive, for the person holding it.
QString capacityProbeRefusal(
    const QString &disk,
    std::uint64_t reportedBytes,
    const CapacityVerdict &verdict,
    TextMode mode = TextMode::English);

// The log line for a probe that ran to the end.
QString capacityProbeSummary(const CapacityProbe &probe, const CapacityVerdict &verdict);

// The restore's error, in both text modes, for a drive the probe refused.
RestoreMessage
capacityProbeVerdictMessage(const QString &disk, std::uint64_t reportedBytes, const CapacityVerdict &verdict);

// The restore's error when the probe stopped on an I/O error: the device's own error, explained as
// a likely counterfeit only when suggestsCounterfeit() holds.
RestoreMessage capacityProbeFailureMessage(
    const QString &disk,
    std::uint64_t reportedBytes,
    const CapacityProbeFailure &failure,
    const RestoreMessage &ioError);

// The log line saying where the probe stopped.
QString capacityProbeFailureDetail(const CapacityProbeFailure &failure, const QString &ioError);

// Progress for the log every few seconds: the GUI reads a quiet log as a stalled drive.
std::function<void(int done, int total)> capacityProbeProgressLog(std::function<void(const QString &line)> log);

} // namespace usbrestore
