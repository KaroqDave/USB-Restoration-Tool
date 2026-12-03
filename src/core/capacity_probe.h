#pragma once

#include "core/language.h"

#include <QByteArray>
#include <QString>
#include <QVector>

#include <cstdint>
#include <functional>

namespace usbrestore {

// A counterfeit stick reports more space than its flash holds. Writes past the real size are
// dropped, or land on an earlier address because the controller wraps around. The probe writes
// a block tagged with its own offset at points spread over the whole disk, then reads each back.
//
// The end sample can expose dropped writes. The grid helps expose wrapping when
// the wrap size aligns with the sampled offsets.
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
    std::uint64_t m_lastIntactOffset = 0;
    bool m_hasIntactBlock = false;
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
    std::uint64_t offset = 0;
    bool afterSuccessfulIo = false;
    // Set by the backend when the error is one the drive itself returned, such as EIO, rather than
    // the device being held, refused or gone. Only then does the failure suggest a counterfeit.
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

// Why a restore stopped when the drive failed part way through the probe. ioError is the
// device's own error, in the same text mode.
QString capacityProbeIoRefusal(
    const QString &disk,
    std::uint64_t reportedBytes,
    const CapacityProbeFailure &failure,
    const QString &ioError,
    TextMode mode = TextMode::English);

} // namespace usbrestore
