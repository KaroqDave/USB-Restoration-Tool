#include "linux/linux_device_watch.h"

#include <QSocketNotifier>

#include <fcntl.h>
#include <linux/netlink.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>

namespace usbrestore {

namespace {

// Group 1 is the kernel's own broadcast; group 2 is udev's, sent once its rules have run
// and /run/udev/data, which the scan reads, is up to date.
constexpr unsigned KernelUeventGroup = 1;
constexpr unsigned UdevUeventGroup = 2;

int openUeventSocket()
{
    const int fd = ::socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    if (fd < 0) {
        return -1;
    }
    sockaddr_nl address = {};
    address.nl_family = AF_NETLINK;
    address.nl_groups = KernelUeventGroup | UdevUeventGroup;
    if (::bind(fd, reinterpret_cast<const sockaddr *>(&address), sizeof address) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

class LinuxDeviceWatch : public DeviceWatch {
  public:
    LinuxDeviceWatch(std::function<void()> changed, int uevents, int mounts)
        : m_changed(std::move(changed)), m_uevents(uevents), m_mounts(mounts)
    {
        if (m_uevents >= 0) {
            m_ueventNotifier = std::make_unique<QSocketNotifier>(m_uevents, QSocketNotifier::Read);
            QObject::connect(m_ueventNotifier.get(), &QSocketNotifier::activated, m_ueventNotifier.get(), [this]() {
                drainUevents();
            });
        }
        if (m_mounts >= 0) {
            // procfs flags a mount table change as POLLPRI, once per change.
            m_mountNotifier = std::make_unique<QSocketNotifier>(m_mounts, QSocketNotifier::Exception);
            QObject::connect(
                m_mountNotifier.get(), &QSocketNotifier::activated, m_mountNotifier.get(), [this]() { m_changed(); });
        }
    }

    ~LinuxDeviceWatch() override
    {
        m_ueventNotifier.reset();
        m_mountNotifier.reset();
        if (m_uevents >= 0) {
            ::close(m_uevents);
        }
        if (m_mounts >= 0) {
            ::close(m_mounts);
        }
    }

  private:
    void drainUevents()
    {
        bool relevant = false;
        char buffer[16384];
        while (true) {
            const ssize_t received = ::recv(m_uevents, buffer, sizeof buffer, MSG_TRUNC);
            if (received < 0) {
                if (errno == EINTR) {
                    continue;
                }
                // The socket overflowed and events were lost, any of which may have been a disk.
                if (errno == ENOBUFS) {
                    relevant = true;
                    continue;
                }
                break;
            }
            if (received == 0) {
                break;
            }
            if (static_cast<size_t>(received) > sizeof buffer ||
                isBlockDeviceUevent(QByteArray::fromRawData(buffer, static_cast<qsizetype>(received)))) {
                relevant = true;
            }
        }
        if (relevant) {
            m_changed();
        }
    }

    std::function<void()> m_changed;
    int m_uevents = -1;
    int m_mounts = -1;
    std::unique_ptr<QSocketNotifier> m_ueventNotifier;
    std::unique_ptr<QSocketNotifier> m_mountNotifier;
};

} // namespace

bool isBlockDeviceUevent(const QByteArray &message)
{
    // Both formats are NUL-separated KEY=value pairs; udev's starts with a binary header.
    static const QByteArray Key = QByteArrayLiteral("SUBSYSTEM=block");
    qsizetype start = 0;
    while (start < message.size()) {
        qsizetype end = message.indexOf('\0', start);
        if (end < 0) {
            end = message.size();
        }
        if (end - start == Key.size() && message.mid(start, end - start) == Key) {
            return true;
        }
        start = end + 1;
    }
    return false;
}

std::unique_ptr<DeviceWatch> watchLinuxDevices(std::function<void()> changed)
{
    const int uevents = openUeventSocket();
    const int mounts = ::open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC);
    if (uevents < 0 && mounts < 0) {
        return nullptr;
    }
    return std::make_unique<LinuxDeviceWatch>(std::move(changed), uevents, mounts);
}

} // namespace usbrestore
