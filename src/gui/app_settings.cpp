#include "gui/app_settings.h"

#include "platform/app_folder.h"

#include <QDir>
#include <QFileInfo>
#include <QSettings>

namespace usbrestore {

// Disks are deliberately not remembered: a target is chosen against what is plugged in now.

QString appSettingsPath()
{
    return QDir(appFolder()).filePath(QStringLiteral("usb-restoration-tool.ini"));
}

AppSettings loadAppSettings()
{
    QSettings settings(appSettingsPath(), QSettings::IniFormat);
    AppSettings result;
    result.language = languageFromSettings(settings.value(QStringLiteral("language")).toString());
    if (settings.contains(QStringLiteral("theme"))) {
        result.theme = themeFromSettings(settings.value(QStringLiteral("theme")).toInt());
    }
    result.geometry = settings.value(QStringLiteral("geometry")).toByteArray();

    const int style = settings.value(QStringLiteral("partitionStyle"), static_cast<int>(PartitionStyle::Gpt)).toInt();
    result.partitionStyle = style == static_cast<int>(PartitionStyle::Mbr) ? PartitionStyle::Mbr : PartitionStyle::Gpt;

    const int fileSystem =
        settings.value(QStringLiteral("fileSystem"), static_cast<int>(FileSystemType::ExFat)).toInt();
    const auto parsed = static_cast<FileSystemType>(fileSystem);
    result.fileSystem = isKnownFileSystem(parsed) ? parsed : FileSystemType::ExFat;
    result.checkCapacity = settings.value(QStringLiteral("checkCapacity"), true).toBool();
    return result;
}

void saveAppSettings(const AppSettings &settings)
{
    const QString path = appSettingsPath();
    // QSettings would write through a link put in the file's place.
    if (!canWriteInAppFolder() || QFileInfo(path).isSymLink()) {
        return;
    }
    {
        QSettings store(path, QSettings::IniFormat);
        store.setValue(QStringLiteral("theme"), themeToSettings(settings.theme));
        store.setValue(QStringLiteral("language"), languageToSettings(settings.language));
        store.setValue(QStringLiteral("geometry"), settings.geometry);
        store.setValue(QStringLiteral("partitionStyle"), static_cast<int>(settings.partitionStyle));
        store.setValue(QStringLiteral("fileSystem"), static_cast<int>(settings.fileSystem));
        store.setValue(QStringLiteral("checkCapacity"), settings.checkCapacity);
    }
    giveToAppFolderOwner(path);
}

} // namespace usbrestore
