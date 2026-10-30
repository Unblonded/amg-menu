#pragma once
#include <atomic>
#include <string>
#include <vector>
#include <cstdint>

// Minimal blocking serial port. ELM327 adapters present as a serial device
// over USB or as an RFCOMM/BT serial port, so this is the single transport the
// app needs. POSIX (macOS/Linux) implemented with termios; Windows guarded.
class SerialPort {
public:
    SerialPort() = default;
    ~SerialPort();

    SerialPort(const SerialPort&) = delete;
    SerialPort& operator=(const SerialPort&) = delete;

    bool open(const std::string& device, int baud);
    void close();
    bool isOpen() const { return fd_ >= 0; }

    // Returns bytes written, or -1 on error. All or nothing: a write that fails
    // part-way closes the port, because the adapter would otherwise join the rest
    // of the half-sent command to whatever is sent next, and act on the mixture.
    int write(const std::string& s);
    int write(const uint8_t* data, size_t n);

    // Read available bytes (non-exhaustive) into out; returns count (>=0) or -1.
    // Blocks up to timeoutMs for the first byte. An unplugged adapter closes the port.
    int read(std::vector<uint8_t>& out, int timeoutMs);

    // Is the device gone? Only a real hang-up or error counts: an empty read on its
    // own is normal, and closing on one could cut the link mid-verify.
    static bool linkGone(short revents, long readResult);

    // Enumerate likely serial devices (tty.* / cu.* on macOS, ttyUSB*/ttyACM* on Linux).
    static std::vector<std::string> list();

    // Outgoing serial ports with their USB vendor/product ids when the OS knows
    // them (-1 otherwise, e.g. Bluetooth). Read from the OS only: nothing is
    // opened or sent.
    struct PortInfo {
        std::string path;
        int         vid = -1;
        int         pid = -1;
    };
    static std::vector<PortInfo> listDetailed();

    const std::string& device() const { return device_; }

private:
    static constexpr int kWriteTimeoutMs = 2000;
    std::atomic<int> fd_{-1};   // isOpen() is also read by the UI and voltage threads
    std::string device_;
};
