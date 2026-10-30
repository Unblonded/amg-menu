#include "transport/SerialPort.h"
#include "util/Log.h"

#if defined(_WIN32)
// Windows build is a stub for now; the POSIX path is the supported one.
SerialPort::~SerialPort() { close(); }
bool SerialPort::open(const std::string&, int) {
    Log::instance().error("Serial: Windows backend not implemented in this build.");
    return false;
}
void SerialPort::close() {}
int SerialPort::write(const std::string&) { return -1; }
int SerialPort::write(const uint8_t*, size_t) { return -1; }
int SerialPort::read(std::vector<uint8_t>&, int) { return -1; }
bool SerialPort::linkGone(short, long) { return false; }
std::vector<std::string> SerialPort::list() { return {}; }
std::vector<SerialPort::PortInfo> SerialPort::listDetailed() { return {}; }

#else
#include <fcntl.h>
#include <termios.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <dirent.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <cstring>
#include <cstdlib>
#include <climits>
#include <fstream>
#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/serial/IOSerialKeys.h>
#endif

SerialPort::~SerialPort() { close(); }

static bool baudConst(int baud, speed_t& out) {
    switch (baud) {
        case 9600:   out = B9600;   return true;
        case 19200:  out = B19200;  return true;
        case 38400:  out = B38400;  return true;
        case 57600:  out = B57600;  return true;
        case 115200: out = B115200; return true;
        case 230400: out = B230400; return true;
        default:     return false;
    }
}

bool SerialPort::open(const std::string& device, int baud) {
    close();
    speed_t sp;
    if (!baudConst(baud, sp)) {
        Log::instance().error("Serial: unsupported baud rate " + std::to_string(baud));
        return false;
    }
    // CLOEXEC: the external key tool must not inherit the link to the car.
    fd_ = ::open(device.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd_ < 0) {
        Log::instance().error("Serial: cannot open " + device + " (" + std::strerror(errno) +
                              "). Is another app, or another copy of this one, using it?");
        return false;
    }
    // Nobody else may open the port while it's ours: two programs talking through
    // one adapter would corrupt each other's commands.
    // TIOCEXCL covers other software, but not every tty honours it, so a lock too.
    if (::flock(fd_, LOCK_EX | LOCK_NB) != 0 || ::ioctl(fd_, TIOCEXCL) != 0) {
        Log::instance().error("Serial: " + device + " is in use by another program.");
        close();
        return false;
    }

    termios tio{};
    if (tcgetattr(fd_, &tio) != 0) {
        Log::instance().error("Serial: tcgetattr failed");
        close();
        return false;
    }
    cfmakeraw(&tio);
    cfsetispeed(&tio, sp);
    cfsetospeed(&tio, sp);
    tio.c_cflag |= (CLOCAL | CREAD);
    tio.c_cflag &= ~(CRTSCTS | CSTOPB);
    tio.c_cc[VMIN]  = 0;
    tio.c_cc[VTIME] = 0;

    if (tcsetattr(fd_, TCSANOW, &tio) != 0) {
        Log::instance().error("Serial: tcsetattr failed");
        close();
        return false;
    }
    tcflush(fd_, TCIOFLUSH);
    device_ = device;
    return true;
}

void SerialPort::close() {
    int fd = fd_.exchange(-1);
    if (fd >= 0) {
        ::ioctl(fd, TIOCNXCL);
        ::close(fd);
    }
    device_.clear();
}

int SerialPort::write(const uint8_t* data, size_t n) {
    if (fd_ < 0) return -1;
    size_t off = 0;
    while (off < n) {
        ssize_t w = ::write(fd_, data + off, n - off);
        if (w >= 0) { off += static_cast<size_t>(w); continue; }
        if (errno == EINTR) continue;
        if (errno == EAGAIN) {                    // adapter not taking data: bounded wait
            pollfd pfd{fd_, POLLOUT, 0};
            int pr = ::poll(&pfd, 1, kWriteTimeoutMs);
            if (pr > 0 && (pfd.revents & POLLOUT)) continue;
            if (pr < 0 && errno == EINTR) continue;
        }
        Log::instance().error("Serial: write failed - link closed.");
        close();
        return -1;
    }
    return static_cast<int>(off);
}

int SerialPort::write(const std::string& s) {
    return write(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

int SerialPort::read(std::vector<uint8_t>& out, int timeoutMs) {
    if (fd_ < 0) return -1;
    pollfd pfd{fd_, POLLIN, 0};
    int pr = ::poll(&pfd, 1, timeoutMs);
    if (pr < 0) return errno == EINTR ? 0 : -1;
    if (pr == 0) return 0; // timeout, nothing yet
    uint8_t buf[512];
    ssize_t r = (pfd.revents & POLLIN) ? ::read(fd_, buf, sizeof(buf)) : 0;
    if (r < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    if (linkGone(pfd.revents, r)) {           // hung up: unplugged or out of range
        Log::instance().error("Serial: adapter disappeared - link closed.");
        close();
        return -1;
    }
    if (r <= 0) return 0;
    out.insert(out.end(), buf, buf + r);
    return static_cast<int>(r);
}

bool SerialPort::linkGone(short revents, long readResult) {
    if (readResult > 0) return false;         // data first, even if it then hung up
    return readResult < 0 || (revents & (POLLHUP | POLLERR | POLLNVAL)) != 0;
}

std::vector<std::string> SerialPort::list() {
    std::vector<std::string> devs;
    DIR* d = ::opendir("/dev");
    if (!d) return devs;
    dirent* e;
    while ((e = ::readdir(d)) != nullptr) {
        std::string name = e->d_name;
        // macOS: cu.* / tty.*  Linux: ttyUSB* / ttyACM* / rfcomm*
        if (name.rfind("cu.", 0) == 0 || name.rfind("tty.", 0) == 0 ||
            name.rfind("ttyUSB", 0) == 0 || name.rfind("ttyACM", 0) == 0 ||
            name.rfind("rfcomm", 0) == 0) {
            devs.push_back("/dev/" + name);
        }
    }
    ::closedir(d);
    return devs;
}

#if defined(__APPLE__)
// Search the device and its parents in the IORegistry for an integer property.
static int registryInt(io_registry_entry_t e, const char* key) {
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    CFTypeRef v = IORegistryEntrySearchCFProperty(
        e, kIOServicePlane, k, kCFAllocatorDefault,
        kIORegistryIterateRecursively | kIORegistryIterateParents);
    CFRelease(k);
    int out = -1;
    if (v) {
        if (CFGetTypeID(v) == CFNumberGetTypeID())
            CFNumberGetValue(static_cast<CFNumberRef>(v), kCFNumberIntType, &out);
        CFRelease(v);
    }
    return out;
}

std::vector<SerialPort::PortInfo> SerialPort::listDetailed() {
    std::vector<PortInfo> out;
    io_iterator_t it = 0;
    // MACH_PORT_NULL selects the default main port on every macOS version.
    if (IOServiceGetMatchingServices(MACH_PORT_NULL, IOServiceMatching(kIOSerialBSDServiceValue),
                                     &it) != KERN_SUCCESS)
        return out;
    io_object_t svc;
    while ((svc = IOIteratorNext(it)) != 0) {
        CFTypeRef p = IORegistryEntryCreateCFProperty(svc, CFSTR(kIOCalloutDeviceKey),
                                                      kCFAllocatorDefault, 0);
        char buf[PATH_MAX];
        if (p && CFGetTypeID(p) == CFStringGetTypeID() &&
            CFStringGetCString(static_cast<CFStringRef>(p), buf, sizeof(buf), kCFStringEncodingUTF8)) {
            PortInfo info;
            info.path = buf;
            info.vid  = registryInt(svc, "idVendor");
            info.pid  = registryInt(svc, "idProduct");
            out.push_back(info);
        }
        if (p) CFRelease(p);
        IOObjectRelease(svc);
    }
    IOObjectRelease(it);
    return out;
}
#else
// Linux: walk up from /sys/class/tty/<name>/device to the USB device node.
static int sysfsHex(const std::string& dir, const char* file) {
    std::ifstream f(dir + "/" + file);
    std::string s;
    if (!(f >> s)) return -1;
    return static_cast<int>(std::strtol(s.c_str(), nullptr, 16));
}

std::vector<SerialPort::PortInfo> SerialPort::listDetailed() {
    std::vector<PortInfo> out;
    for (const auto& path : list()) {
        PortInfo info;
        info.path = path;
        std::string name = path.substr(path.find_last_of('/') + 1);
        char real[PATH_MAX];
        std::string link = "/sys/class/tty/" + name + "/device";
        if (::realpath(link.c_str(), real)) {
            std::string dir = real;
            for (int up = 0; up < 5 && info.vid < 0 && dir.size() > 1; ++up) {
                info.vid = sysfsHex(dir, "idVendor");
                info.pid = sysfsHex(dir, "idProduct");
                dir = dir.substr(0, dir.find_last_of('/'));
            }
        }
        out.push_back(info);
    }
    return out;
}
#endif

#endif
