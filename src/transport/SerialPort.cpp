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
std::vector<std::string> SerialPort::list() { return {}; }
std::vector<SerialPort::PortInfo> SerialPort::listDetailed() { return {}; }

#else
#include <fcntl.h>
#include <termios.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <dirent.h>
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

static speed_t baudConst(int baud) {
    switch (baud) {
        case 9600:   return B9600;
        case 19200:  return B19200;
        case 38400:  return B38400;
        case 57600:  return B57600;
        case 115200: return B115200;
        case 230400: return B230400;
        default:     return B115200;
    }
}

bool SerialPort::open(const std::string& device, int baud) {
    close();
    fd_ = ::open(device.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd_ < 0) {
        Log::instance().error("Serial: cannot open " + device + " (" + std::strerror(errno) + ")");
        return false;
    }

    termios tio{};
    if (tcgetattr(fd_, &tio) != 0) {
        Log::instance().error("Serial: tcgetattr failed");
        close();
        return false;
    }
    cfmakeraw(&tio);
    speed_t sp = baudConst(baud);
    cfsetispeed(&tio, sp);
    cfsetospeed(&tio, sp);
    tio.c_cflag |= (CLOCAL | CREAD);
    tio.c_cflag &= ~CRTSCTS;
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
    if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
    device_.clear();
}

int SerialPort::write(const uint8_t* data, size_t n) {
    if (fd_ < 0) return -1;
    size_t off = 0;
    while (off < n) {
        ssize_t w = ::write(fd_, data + off, n - off);
        if (w < 0) {
            if (errno == EAGAIN) continue;
            return -1;
        }
        off += static_cast<size_t>(w);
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
    if (pr < 0) return -1;
    if (pr == 0) return 0; // timeout, nothing yet
    uint8_t buf[512];
    ssize_t r = ::read(fd_, buf, sizeof(buf));
    if (r < 0) return (errno == EAGAIN) ? 0 : -1;
    out.insert(out.end(), buf, buf + r);
    return static_cast<int>(r);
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
