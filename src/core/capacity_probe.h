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
// It is a sample, not a surface test: a drop past the real size is always caught, and a wrap is
// caught when the real size is a power of two or a multiple of the probe spacing, as it is for
// the flash fakes are built from. Only a full write and verify can rule out every fake.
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

// Writes every block in ascending order, so a wrapped write overwrites a lower block that was
// written first, then flushes and reads every block back. False on an I/O error.
bool runCapacityProbe(
    const CapacityProbe &probe, std::uint64_t nonce, const CapacityProbeDevice &device, CapacityVerdict *verdict);

// Why a restore stopped on a counterfeit drive, for the person holding it.
QString capacityProbeRefusal(
    const QString &disk,
    std::uint64_t reportedBytes,
    const CapacityVerdict &verdict,
    TextMode mode = TextMode::English);

} // namespace usbrestore
