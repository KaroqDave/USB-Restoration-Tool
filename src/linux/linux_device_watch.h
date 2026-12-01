#pragma once

#include "platform/disk_service.h"

#include <QByteArray>

namespace usbrestore {

// Whether a uevent, as the kernel sends it or as udev relays it, concerns a block device.
bool isBlockDeviceUevent(const QByteArray &message);

// Kernel and udev uevents for block devices, and changes to the mount table. Null when
// neither can be watched.
std::unique_ptr<DeviceWatch> watchLinuxDevices(std::function<void()> changed);

} // namespace usbrestore
