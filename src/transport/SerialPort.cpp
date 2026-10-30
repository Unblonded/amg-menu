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

#else
#include <fcntl.h>
#include <termios.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <dirent.h>
#include <cstring>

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

#endif
