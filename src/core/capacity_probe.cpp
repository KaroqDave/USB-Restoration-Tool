#include "core/capacity_probe.h"

#include "core/disk.h"
#include "core/safety.h"

#include <QtGlobal>

#include <algorithm>
#include <cstring>
#include <numeric>

namespace usbrestore {

namespace {

// A multiple of every supported sector size.
constexpr std::uint64_t ProbeBlockBytes = 64 * 1024;
// Between this and twice as many grid blocks are written, plus one per smaller power of two:
// under 35 MiB in all.
constexpr std::uint64_t TargetProbeCount = 256;
constexpr char ProbeMagic[8] = {'U', 'S', 'B', 'R', 'P', 'R', 'B', '1'};
constexpr int HeaderBytes = 24;

void putLittleEndian(char *target, std::uint64_t value)
{
    for (int index = 0; index < 8; ++index) {
        target[index] = static_cast<char>((value >> (8 * index)) & 0xFF);
    }
}

std::uint64_t getLittleEndian(const char *source)
{
    std::uint64_t value = 0;
    for (int index = 0; index < 8; ++index) {
        value |= static_cast<std::uint64_t>(static_cast<unsigned char>(source[index])) << (8 * index);
    }
    return value;
}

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
    putLittleEndian(data + 8, offset);
    putLittleEndian(data + 16, nonce);

    // xorshift64*: cheap, and seeded per offset so every block is different throughout.
    std::uint64_t state = (offset * 0x9E3779B97F4A7C15ull) ^ nonce ^ 0xD1B54A32D192ED03ull;
    if (state == 0) {
        state = 1;
    }
    for (qsizetype index = HeaderBytes; index + 8 <= block.size(); index += 8) {
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        putLittleEndian(data + index, state * 0x2545F4914F6CDD1Dull);
    }
    return block;
}

CapacityProbeJudge::CapacityProbeJudge(const CapacityProbe &probe, std::uint64_t nonce) : m_probe(probe), m_nonce(nonce)
{
}

void CapacityProbeJudge::check(std::uint64_t offset, const QByteArray &readBack)
{
    if (readBack == capacityProbeBlock(m_probe, offset, m_nonce)) {
        m_hasIntactBlock = true;
        m_lastIntactOffset = qMax(m_lastIntactOffset, offset);
        return;
    }
    m_verdict.genuine = false;

    // Another of this run's blocks turning up here means the controller wrapped its address.
    if (readBack.size() >= HeaderBytes && std::memcmp(readBack.constData(), ProbeMagic, sizeof ProbeMagic) == 0 &&
        getLittleEndian(readBack.constData() + 16) == m_nonce) {
        const std::uint64_t taggedOffset = getLittleEndian(readBack.constData() + 8);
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
    } else if (result.lostBlocks >= 2 && m_hasIntactBlock && m_lastIntactOffset < m_firstLostOffset) {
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
    const auto failAt = [&](std::uint64_t offset, bool driveAccess) {
        if (failure) {
            failure->offset = offset;
            failure->afterSuccessfulIo = driveAccess && done > 0;
        }
        return false;
    };
    for (const std::uint64_t offset : probe.offsets) {
        if (!device.write(offset, capacityProbeBlock(probe, offset, nonce))) {
            return failAt(offset, true);
        }
        ++done;
        if (device.progress) {
            device.progress(done, total);
        }
    }
    // A flush failure can be the host's cache, so it is not read as the drive running out.
    if (!device.flush()) {
        return failAt(0, false);
    }

    CapacityProbeJudge judge(probe, nonce);
    for (const std::uint64_t offset : probe.offsets) {
        QByteArray block;
        if (!device.read(offset, &block)) {
            return failAt(offset, true);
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

QString capacityProbeIoRefusal(
    const QString &disk,
    std::uint64_t reportedBytes,
    const CapacityProbeFailure &failure,
    const QString &ioError,
    TextMode mode)
{
    return coreText(
               QT_TRANSLATE_NOOP(
                   "usbrestore::Core",
                   "%1 reports %2, but stopped working at about %3 during the capacity check. Counterfeit drives "
                   "often fail like this past their real size; the drive may also be failing. The restore stopped "
                   "during the capacity check, and the drive's earlier contents are no longer intact. Return or "
                   "replace the drive. Details: %4"),
               mode)
        .arg(disk, formatByteSize(reportedBytes, mode), formatByteSize(failure.offset, mode), ioError);
}

} // namespace usbrestore
