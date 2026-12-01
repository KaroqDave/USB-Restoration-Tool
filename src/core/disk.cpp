#include "core/disk.h"

#include <QCoreApplication>
#include <QtGlobal>

#include <algorithm>

namespace usbrestore {

namespace {

// One row per filesystem, so the display name, the drop-down label, the wire token
// and the parser cannot drift apart.
struct FileSystemNames {
    FileSystemType type;
    const char *name;
    const char *label;
    const char *token;
};

constexpr FileSystemNames FileSystemNamesTable[] = {
    {FileSystemType::ExFat, "exFAT", QT_TRANSLATE_NOOP("usbrestore::Disk", "exFAT (recommended)"), "exfat"},
    {FileSystemType::Fat32, "FAT32", QT_TRANSLATE_NOOP("usbrestore::Disk", "FAT32 (older devices)"), "fat32"},
    {FileSystemType::Ntfs, "NTFS", QT_TRANSLATE_NOOP("usbrestore::Disk", "NTFS"), "ntfs"},
    {FileSystemType::Ext4, "ext4", QT_TRANSLATE_NOOP("usbrestore::Disk", "ext4 (Linux)"), "ext4"},
};

// MSFT_Disk.BusType values; only the ones a USB stick can plausibly report plus the
// neighbours Windows documents.
struct BusTypeName {
    quint32 value;
    const char *name;
};

constexpr BusTypeName BusTypeNames[] = {
    {1, "SCSI"},
    {2, "ATAPI"},
    {3, "ATA"},
    {4, "1394"},
    {5, "SSA"},
    {6, "Fibre Channel"},
    {UsbBusType, "USB"},
    {8, "RAID"},
    {9, "iSCSI"},
    {10, "SAS"},
    {11, "SATA"},
    {12, "SD"},
    {13, "MMC"},
    {17, "NVMe"},
};

} // namespace

QString formatByteSize(std::uint64_t bytes, TextMode mode)
{
    static const char *units[] = {"B", "KB", "MB", "GB", "TB", "PB"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while (value >= 1024.0 && unit < 5) {
        value /= 1024.0;
        ++unit;
    }
    if (unit == 0) {
        return QStringLiteral("%1 %2").arg(static_cast<qulonglong>(bytes)).arg(QLatin1String(units[unit]));
    }
    return QStringLiteral("%1 %2").arg(formatDecimal(value, 2, mode)).arg(QLatin1String(units[unit]));
}

QString partitionStyleName(quint16 style, TextMode mode)
{
    switch (static_cast<PartitionStyle>(style)) {
    case PartitionStyle::Mbr:
        return QStringLiteral("MBR");
    case PartitionStyle::Gpt:
        return QStringLiteral("GPT");
    case PartitionStyle::Unknown:
        break;
    }
    // RAW is what Windows shows for a disk whose partition table it cannot
    // read, which is the usual state of a drive an ISO writer has been over.
    return coreText(QT_TRANSLATE_NOOP("usbrestore::Core", "RAW / unknown"), mode);
}

QString busTypeName(quint32 busType, TextMode mode)
{
    for (const BusTypeName &entry : BusTypeNames) {
        if (entry.value == busType) {
            return QString::fromLatin1(entry.name);
        }
    }
    return coreText(QT_TRANSLATE_NOOP("usbrestore::Core", "Unknown"), mode);
}

QString partitionStyleLabel(PartitionStyle style, TextMode mode)
{
    switch (style) {
    case PartitionStyle::Gpt:
        return QStringLiteral("GPT");
    case PartitionStyle::Mbr:
        return QStringLiteral("MBR");
    case PartitionStyle::Unknown:
        break;
    }
    return coreText(QT_TRANSLATE_NOOP("usbrestore::Core", "Unknown"), mode);
}

QString defaultVolumeLabel()
{
    return QStringLiteral("USB");
}

int maxVolumeLabelLength(FileSystemType fileSystem)
{
    switch (fileSystem) {
    case FileSystemType::Ntfs:
        return 32;
    case FileSystemType::Ext4:
        return 16;
    case FileSystemType::ExFat:
    case FileSystemType::Fat32:
        break;
    }
    return 11;
}

QString normalizedVolumeLabel(const QString &label, FileSystemType fileSystem)
{
    return fileSystem == FileSystemType::Fat32 ? label.toUpper() : label;
}

bool checkVolumeLabel(const QString &label, FileSystemType fileSystem, QString *reason, TextMode mode)
{
    const auto refuse = [reason](const QString &text) {
        if (reason) {
            *reason = text;
        }
        return false;
    };
    if (label.isEmpty()) {
        return refuse(coreText(QT_TRANSLATE_NOOP("usbrestore::Core", "Enter a volume label."), mode));
    }
    if (label.size() > maxVolumeLabelLength(fileSystem)) {
        return refuse(
            coreText(QT_TRANSLATE_NOOP("usbrestore::Core", "%1 volume labels can be at most %2 characters."), mode)
                .arg(fileSystemTypeName(fileSystem))
                .arg(maxVolumeLabelLength(fileSystem)));
    }
    // Narrower than any of the filesystems allow: less to reason about across a privilege boundary.
    const bool allowed = std::all_of(label.cbegin(), label.cend(), [](QChar character) {
        return character <= QChar(0x7F) && (character.isLetterOrNumber() || character == QLatin1Char(' ') ||
                                            character == QLatin1Char('_') || character == QLatin1Char('-'));
    });
    if (!allowed || label.startsWith(QLatin1Char('-')) || label.trimmed() != label ||
        normalizedVolumeLabel(label, fileSystem) != label) {
        return refuse(coreText(
            QT_TRANSLATE_NOOP(
                "usbrestore::Core",
                "Use only letters A to Z, digits, spaces, hyphens and underscores. Do not start with a hyphen or "
                "start or end with a space."),
            mode));
    }
    return true;
}

bool isValidVolumeLabel(const QString &label, FileSystemType fileSystem)
{
    return checkVolumeLabel(label, fileSystem);
}

QString fileSystemTypeName(FileSystemType type)
{
    for (const FileSystemNames &entry : FileSystemNamesTable) {
        if (entry.type == type) {
            return QString::fromLatin1(entry.name);
        }
    }
    return QStringLiteral("Unknown");
}

QString fileSystemTypeLabel(FileSystemType type)
{
    for (const FileSystemNames &entry : FileSystemNamesTable) {
        if (entry.type == type) {
            return QCoreApplication::translate("usbrestore::Disk", entry.label);
        }
    }
    return QCoreApplication::translate("usbrestore::Disk", "Unknown");
}

QString fileSystemTypeToken(FileSystemType type)
{
    for (const FileSystemNames &entry : FileSystemNamesTable) {
        if (entry.type == type) {
            return QString::fromLatin1(entry.token);
        }
    }
    return {};
}

bool parseFileSystemType(const QString &token, FileSystemType *type)
{
    for (const FileSystemNames &entry : FileSystemNamesTable) {
        if (token == QLatin1String(entry.token)) {
            if (type) {
                *type = entry.type;
            }
            return true;
        }
    }
    return false;
}

bool isKnownFileSystem(FileSystemType type)
{
    for (const FileSystemNames &entry : FileSystemNamesTable) {
        if (entry.type == type) {
            return true;
        }
    }
    return false;
}

QString describeDisk(const DiskInfo &disk, TextMode mode)
{
    const QString name = disk.name.trimmed().isEmpty()
                             ? coreText(QT_TRANSLATE_NOOP("usbrestore::Core", "USB disk"), mode)
                             : disk.name.trimmed();
    const QString identifier = disk.displayId.isEmpty() ? disk.deviceId : disk.displayId;
    return QStringLiteral("%1 — %2 (%3)").arg(identifier, name, formatByteSize(disk.size, mode));
}

} // namespace usbrestore
