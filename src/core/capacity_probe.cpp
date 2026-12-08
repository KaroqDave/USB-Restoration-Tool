#include "core/capacity_probe.h"

#include "core/disk.h"
#include "core/safety.h"

#include <QElapsedTimer>
#include <QtEndian>
#include <QtGlobal>

#include <algorithm>
#include <cstring>
#include <memory>
#include <numeric>

namespace usbrestore {

namespace {

// A multiple of every supported sector size.
constexpr std::uint64_t ProbeBlockBytes = 64 * 1024;
// Each scattered write can cost a cheap stick most of a second, so the grid stays small:
// between this and twice as many blocks, plus one per smaller power of two, under 6 MiB in all.
constexpr std::uint64_t TargetProbeCount = 32;
constexpr char ProbeMagic[8] = {'U', 'S', 'B', 'R', 'P', 'R', 'B', '1'};
constexpr int HeaderBytes = 24;
// Well inside the GUI's 15-second stall notice.
constexpr qint64 ProgressLogIntervalMs = 5000;

} // namespace

CapacityProbe planCapacityProbe(std::uint64_t diskSize, quint32 sectorSize)
{
    CapacityProbe probe;
    if (!isSupportedSectorSize(sectorSize) || diskSize < 4 * ProbeBlockBytes) {
        return probe;
    }
    probe.blockBytes = ProbeBlockBytes;

    // A power of two, so a controller that wraps at a power-of-two size lands a high block
    // exactly on a lower one.
    std::uint64_t spacing = ProbeBlockBytes;
    while (spacing <= diskSize / TargetProbeCount / 2) {
        spacing *= 2;
    }
    for (std::uint64_t offset = 0; offset + ProbeBlockBytes <= diskSize; offset += spacing) {
        probe.offsets.append(offset);
    }
    // Every smaller power of two as well, so a wrap below the spacing still has a block to land on.
    for (std::uint64_t offset = ProbeBlockBytes; offset < spacing && offset + ProbeBlockBytes <= diskSize;
         offset *= 2) {
        probe.offsets.append(offset);
    }
    std::sort(probe.offsets.begin(), probe.offsets.end());

    // The very end too, where a drive that drops writes past its real size is caught.
    const std::uint64_t last = (diskSize - ProbeBlockBytes) / sectorSize * sectorSize;
    if (!probe.offsets.isEmpty() && probe.offsets.last() + ProbeBlockBytes > last) {
        probe.offsets.removeLast();
    }
    probe.offsets.append(last);
    return probe;
}

QByteArray capacityProbeBlock(const CapacityProbe &probe, std::uint64_t offset, std::uint64_t nonce)
{
    QByteArray block(static_cast<qsizetype>(probe.blockBytes), Qt::Uninitialized);
    char *data = block.data();
    std::memcpy(data, ProbeMagic, sizeof ProbeMagic);
    qToLittleEndian<quint64>(offset, data + 8);
    qToLittleEndian<quint64>(nonce, data + 16);

    // xorshift64*: cheap, and seeded per offset so every block is different throughout.
    std::uint64_t state = (offset * 0x9E3779B97F4A7C15ull) ^ nonce ^ 0xD1B54A32D192ED03ull;
    if (state == 0) {
        state = 1;
    }
    for (qsizetype index = HeaderBytes; index + 8 <= block.size(); index += 8) {
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        qToLittleEndian<quint64>(state * 0x2545F4914F6CDD1Dull, data + index);
    }
    return block;
}

CapacityProbeJudge::CapacityProbeJudge(const CapacityProbe &probe, std::uint64_t nonce) : m_probe(probe), m_nonce(nonce)
{
}

void CapacityProbeJudge::check(std::uint64_t offset, const QByteArray &readBack)
{
    if (readBack == capacityProbeBlock(m_probe, offset, m_nonce)) {
        m_lastIntactOffset = qMax(m_lastIntactOffset.value_or(0), offset);
        return;
    }
    m_verdict.genuine = false;

    // Another of this run's blocks turning up here means the controller wrapped its address.
    if (readBack.size() >= HeaderBytes && std::memcmp(readBack.constData(), ProbeMagic, sizeof ProbeMagic) == 0 &&
        qFromLittleEndian<quint64>(readBack.constData() + 16) == m_nonce) {
        const std::uint64_t taggedOffset = qFromLittleEndian<quint64>(readBack.constData() + 8);
        if (taggedOffset > offset && m_probe.offsets.contains(taggedOffset) &&
            readBack == capacityProbeBlock(m_probe, taggedOffset, m_nonce)) {
            ++m_verdict.misplacedBlocks;
            // The wrap size divides every such distance; their common divisor is the best estimate.
            m_wrapDistance = std::gcd(m_wrapDistance, taggedOffset - offset);
            return;
        }
    }
    m_firstLostOffset = m_verdict.lostBlocks == 0 ? offset : qMin(m_firstLostOffset, offset);
    ++m_verdict.lostBlocks;
}

CapacityVerdict CapacityProbeJudge::verdict() const
{
    CapacityVerdict result = m_verdict;
    if (m_wrapDistance > 0) {
        result.usableBytes = m_wrapDistance;
    } else if (result.lostBlocks >= 2 && m_lastIntactOffset && *m_lastIntactOffset < m_firstLostOffset) {
        // A single bad block or intact data higher up does not establish a capacity cutoff.
        result.usableBytes = m_firstLostOffset;
    }
    return result;
}

bool runCapacityProbe(
    const CapacityProbe &probe,
    std::uint64_t nonce,
    const CapacityProbeDevice &device,
    CapacityVerdict *verdict,
    CapacityProbeFailure *failure)
{
    const int total = static_cast<int>(probe.offsets.size()) * 2;
    int done = 0;
    using Stage = CapacityProbeFailure::Stage;
    const auto failAt = [&](Stage stage, std::uint64_t offset) {
        if (failure) {
            failure->stage = stage;
            failure->offset = offset;
            // A flush failure can be the host's cache, so it is not read as the drive running out.
            failure->afterSuccessfulIo = stage != Stage::Flush && done > 0;
        }
        return false;
    };
    for (const std::uint64_t offset : probe.offsets) {
        if (!device.write(offset, capacityProbeBlock(probe, offset, nonce))) {
            return failAt(Stage::Write, offset);
        }
        ++done;
        if (device.progress) {
            device.progress(done, total);
        }
    }
    if (!device.flush()) {
        return failAt(Stage::Flush, 0);
    }

    CapacityProbeJudge judge(probe, nonce);
    for (const std::uint64_t offset : probe.offsets) {
        QByteArray block;
        if (!device.read(offset, &block)) {
            return failAt(Stage::Read, offset);
        }
        judge.check(offset, block);
        ++done;
        if (device.progress) {
            device.progress(done, total);
        }
    }
    if (verdict) {
        *verdict = judge.verdict();
    }
    return true;
}

QString
capacityProbeRefusal(const QString &disk, std::uint64_t reportedBytes, const CapacityVerdict &verdict, TextMode mode)
{
    if (verdict.usableBytes == 0) {
        return coreText(
                   QT_TRANSLATE_NOOP(
                       "usbrestore::Core",
                       "%1 reports %2, but data written to it does not read back. The drive is counterfeit or "
                       "failing. The restore stopped during the capacity check, and the drive's earlier contents "
                       "are no longer intact. Return or replace the drive."),
                   mode)
            .arg(disk, formatByteSize(reportedBytes, mode));
    }
    return coreText(
               QT_TRANSLATE_NOOP(
                   "usbrestore::Core",
                   "%1 reports %2, but the samples suggest only about %3 is usable. The drive may be counterfeit "
                   "or failing. The restore stopped during the capacity check, and the drive's earlier contents "
                   "are no longer intact. Return or replace the drive."),
               mode)
        .arg(disk, formatByteSize(reportedBytes, mode), formatByteSize(verdict.usableBytes, mode));
}

RestoreMessage capacityProbeFailureMessage(
    const QString &disk,
    std::uint64_t reportedBytes,
    const CapacityProbeFailure &failure,
    const RestoreMessage &ioError)
{
    if (!suggestsCounterfeit(failure)) {
        return ioError;
    }
    const auto explain = [&](const QString &details, TextMode mode) {
        return coreText(
                   QT_TRANSLATE_NOOP(
                       "usbrestore::Core",
                       "%1 reports %2, but stopped working at about %3 during the capacity check. Counterfeit drives "
                       "often fail like this past their real size; the drive may also be failing. The restore "
                       "stopped during the capacity check, and the drive's earlier contents are no longer intact. "
                       "Return or replace the drive. Details: %4"),
                   mode)
            .arg(disk, formatByteSize(reportedBytes, mode), formatByteSize(failure.offset, mode), details);
    };
    const QString display = ioError.display.isEmpty() ? ioError.english : ioError.display;
    return RestoreMessage{explain(ioError.english, TextMode::English), explain(display, TextMode::Display)};
}

QString capacityProbeSummary(const CapacityProbe &probe, const CapacityVerdict &verdict)
{
    return QStringLiteral("Capacity check wrote and read back %1 blocks of %2 bytes: %3")
        .arg(probe.offsets.size())
        .arg(probe.blockBytes)
        .arg(
            verdict.genuine ? QStringLiteral("all intact")
                            : QStringLiteral("%1 lost, %2 found under another offset")
                                  .arg(verdict.lostBlocks)
                                  .arg(verdict.misplacedBlocks));
}

RestoreMessage
capacityProbeVerdictMessage(const QString &disk, std::uint64_t reportedBytes, const CapacityVerdict &verdict)
{
    return RestoreMessage{
        capacityProbeRefusal(disk, reportedBytes, verdict),
        capacityProbeRefusal(disk, reportedBytes, verdict, TextMode::Display)};
}

QString capacityProbeFailureDetail(const CapacityProbeFailure &failure, const QString &ioError)
{
    if (failure.stage == CapacityProbeFailure::Stage::Flush) {
        return QStringLiteral("Capacity check could not flush its writes: %1").arg(ioError);
    }
    return QStringLiteral("Capacity check stopped at byte %1: %2").arg(failure.offset).arg(ioError);
}

std::function<void(int done, int total)> capacityProbeProgressLog(std::function<void(const QString &line)> log)
{
    auto sinceLastLine = std::make_shared<QElapsedTimer>();
    sinceLastLine->start();
    return [sinceLastLine, log = std::move(log)](int done, int total) {
        if (done < total && sinceLastLine->elapsed() >= ProgressLogIntervalMs) {
            sinceLastLine->restart();
            log(QStringLiteral("Capacity check: %1 of %2 block writes and reads done").arg(done).arg(total));
        }
    };
}

} // namespace usbrestore
