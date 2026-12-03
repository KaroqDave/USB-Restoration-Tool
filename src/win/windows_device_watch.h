#pragma once

#include "platform/disk_service.h"

namespace usbrestore {

// Disk and volume interface arrivals and removals, delivered to a message-only window on the
// calling thread. Null when the window or both registrations fail.
std::unique_ptr<DeviceWatch> watchWindowsDevices(std::function<void()> changed);

} // namespace usbrestore
