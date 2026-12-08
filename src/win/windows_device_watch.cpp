#include "win/windows_device_watch.h"

#include <windows.h>

#include <dbt.h>

#include <vector>

namespace usbrestore {

namespace {

// GUID_DEVINTERFACE_DISK and GUID_DEVINTERFACE_VOLUME, spelled out so no GUID library is linked.
constexpr GUID DiskInterface = {0x53f56307, 0xb6bf, 0x11d0, {0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b}};
constexpr GUID VolumeInterface = {0x53f5630d, 0xb6bf, 0x11d0, {0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b}};
constexpr wchar_t WindowClassName[] = L"UsbRestorationToolDeviceWatch";

class WindowsDeviceWatch : public DeviceWatch {
  public:
    explicit WindowsDeviceWatch(std::function<void()> changed) : m_changed(std::move(changed)) {}

    ~WindowsDeviceWatch() override
    {
        for (HDEVNOTIFY notification : m_notifications) {
            UnregisterDeviceNotification(notification);
        }
        if (m_window) {
            SetWindowLongPtrW(m_window, GWLP_USERDATA, 0);
            DestroyWindow(m_window);
        }
    }

    bool start()
    {
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSEXW windowClass = {};
        windowClass.cbSize = sizeof windowClass;
        windowClass.lpfnWndProc = &WindowsDeviceWatch::windowProcedure;
        windowClass.hInstance = instance;
        windowClass.lpszClassName = WindowClassName;
        if (!RegisterClassExW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }
        // Message-only windows miss broadcasts, but registered notifications still reach them.
        m_window = CreateWindowExW(0, WindowClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, nullptr);
        if (!m_window) {
            return false;
        }
        SetWindowLongPtrW(m_window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));

        for (const GUID &interfaceClass : {DiskInterface, VolumeInterface}) {
            DEV_BROADCAST_DEVICEINTERFACE_W filter = {};
            filter.dbcc_size = sizeof filter;
            filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
            filter.dbcc_classguid = interfaceClass;
            if (HDEVNOTIFY notification = RegisterDeviceNotificationW(m_window, &filter, DEVICE_NOTIFY_WINDOW_HANDLE)) {
                m_notifications.push_back(notification);
            }
        }
        return !m_notifications.empty();
    }

  private:
    static LRESULT CALLBACK windowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
    {
        if (message == WM_DEVICECHANGE && (wParam == DBT_DEVICEARRIVAL || wParam == DBT_DEVICEREMOVECOMPLETE)) {
            if (auto *watch = reinterpret_cast<WindowsDeviceWatch *>(GetWindowLongPtrW(window, GWLP_USERDATA))) {
                watch->m_changed();
            }
            return TRUE;
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }

    std::function<void()> m_changed;
    HWND m_window = nullptr;
    std::vector<HDEVNOTIFY> m_notifications;
};

} // namespace

std::unique_ptr<DeviceWatch> watchWindowsDevices(std::function<void()> changed)
{
    auto watch = std::make_unique<WindowsDeviceWatch>(std::move(changed));
    if (!watch->start()) {
        return nullptr;
    }
    return watch;
}

} // namespace usbrestore
