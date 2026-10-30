#include "transport/AdapterDetect.h"
#include "transport/SerialPort.h"
#include "util/Log.h"
#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <vector>

namespace adapter_detect {

namespace {

long long nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

struct UsbId { int vid, pid; const char* name; bool openPort; };
const UsbId kKnownUsb[] = {
    {0x0403, 0xCC4C, "Tactrix OpenPort 2.0", true},
    {0x0403, 0xCC4D, "Tactrix OpenPort 2.0", true},
    {0x1A86, 0x7523, "CH340 USB-serial",     false},
    {0x1A86, 0x55D4, "CH9102 USB-serial",    false},
    {0x0403, 0x6001, "FTDI USB-serial",      false},
    {0x0403, 0x6015, "FTDI USB-serial",      false},
    {0x067B, 0x2303, "PL2303 USB-serial",    false},
    {0x10C4, 0xEA60, "CP210x USB-serial",    false},
};

const UsbId* knownUsb(const SerialPort::PortInfo& p) {
    for (const auto& k : kKnownUsb)
        if (k.vid == p.vid && k.pid == p.pid) return &k;
    return nullptr;
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

bool nameHas(const std::string& path, std::initializer_list<const char*> words) {
    std::string l = lower(path);
    for (const char* w : words) if (l.find(w) != std::string::npos) return true;
    return false;
}

// Ports worth probing: a known USB bridge, or a name that looks like a
// USB-serial adapter or a Bluetooth OBD adapter. System ports are skipped.
bool looksLikeAdapter(const SerialPort::PortInfo& p) {
    if (nameHas(p.path, {"bluetooth-incoming", "debug", "wlan"})) return false;
    if (knownUsb(p)) return true;
    return nameHas(p.path, {"usbserial", "usbmodem", "wchusbserial", "slab_usbtouart",
                            "ttyusb", "ttyacm", "rfcomm", "obd", "elm", "vlink", "v-link",
                            "veepeak", "konnwei", "vgate"});
}

std::string readFor(SerialPort& sp, int ms, char stopAt) {
    std::string acc;
    std::vector<uint8_t> buf;
    long long deadline = nowMs() + ms;
    while (nowMs() < deadline) {
        buf.clear();
        if (sp.read(buf, 30) > 0) {
            acc.append(buf.begin(), buf.end());
            if (stopAt && acc.find(stopAt) != std::string::npos) break;
        }
    }
    return acc;
}

std::string tidy(std::string s) {
    for (auto& c : s) if (c == '\r' || c == '\n' || c == '>') c = ' ';
    s.erase(std::unique(s.begin(), s.end(), [](char a, char b) { return a == ' ' && b == ' '; }),
            s.end());
    while (!s.empty() && s.front() == ' ') s.erase(s.begin());
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}

} // namespace

// Baud rates are tried lowest first, and that order is what keeps this safe.
// While the probe rate is at most half the adapter's real rate, each of our
// bits lasts at least two of its bit times, so the first data bit it samples
// still falls inside our start bit: every byte it decodes has bit 0 clear and
// can never be a CR (0x0D). Junk received that way just sits in its line buffer
// and turns the next command into "?". At the matching rate it sees a real
// "ATI\r", whose CR ends a non-empty line. 19200 and 57600 are left out on
// purpose: they would break the "half or less" ordering for the common rates.
// The scan only moves to a faster rate while the port stays completely silent;
// any reply means we're at (or past) the right rate, or it's another device.
// Bluetooth links have no real baud rate, so they get one slow-rate try.
std::optional<std::pair<int, std::string>> probeElm(const std::string& device, bool slowLink,
                                                    const std::atomic<bool>& cancel) {
    static const int kBauds[] = {9600, 38400, 115200, 230400};
    int rates  = slowLink ? 1 : 4;
    int waitMs = slowLink ? 2500 : 500;   // Bluetooth links take a moment to come up
    for (int i = 0; i < rates; ++i) {
        if (cancel.load()) return std::nullopt;
        int baud = kBauds[i];
        SerialPort sp;
        if (!sp.open(device, baud)) return std::nullopt;
        readFor(sp, 50, 0);               // discard anything already buffered
        bool heardAnything = false;
        for (int attempt = 0; attempt < 2; ++attempt) {
            sp.write("ATI\r");
            std::string r = readFor(sp, waitMs, '>');
            if (!r.empty()) heardAnything = true;
            bool elm = r.find("ELM") != std::string::npos || r.find("OBD") != std::string::npos;
            if (elm) return std::make_pair(baud, tidy(r));
            // A prompt with no id means junk from a slower probe spoiled the
            // line; ask once more. Otherwise stop asking at this rate.
            if (r.find('>') == std::string::npos) break;
        }
        if (heardAnything) return std::nullopt;
    }
    return std::nullopt;
}

std::optional<std::string> probeOpenPort(const std::string& device) {
    SerialPort sp;
    if (!sp.open(device, 115200)) return std::nullopt;
    readFor(sp, 50, 0);
    sp.write("ati\r\n");                  // never a bare CR (see OpenPort::open)
    std::string r = readFor(sp, 600, '\n');
    auto at = r.find("ari");
    if (at == std::string::npos) return std::nullopt;
    return tidy(r.substr(at));
}

Result detect(const std::atomic<bool>& cancel) {
    auto ports = SerialPort::listDetailed();
    Log::instance().info("Auto-detect: " + std::to_string(ports.size()) + " serial port(s).");
    Result res;

    // 1) Passive: an OpenPort is identified by its USB ids alone.
    for (const auto& p : ports) {
        if (const auto* k = knownUsb(p); k && k->openPort) {
            res.kind        = Result::Kind::OpenPort;
            res.device      = p.path;
            res.baud        = 115200;
            res.description = std::string(k->name) + " on " + p.path;
            Log::instance().good("Found " + res.description + " (by USB id).");
            return res;
        }
    }

    // 2) Probe likely ports: known USB bridges first, then by name.
    std::vector<SerialPort::PortInfo> candidates;
    for (const auto& p : ports) if (knownUsb(p)) candidates.push_back(p);
    for (const auto& p : ports) if (!knownUsb(p) && looksLikeAdapter(p)) candidates.push_back(p);

    for (const auto& p : candidates) {
        if (cancel.load()) { Log::instance().warn("Auto-detect cancelled."); return res; }
        // No USB ids and no USB-looking name: most likely Bluetooth.
        bool slowLink = p.vid < 0 && !nameHas(p.path, {"usb", "tty", "slab"});
        Log::instance().info("  probing " + p.path + (slowLink ? " (Bluetooth?)" : "") + "...");
        if (auto elm = probeElm(p.path, slowLink, cancel)) {
            res.kind   = Result::Kind::Elm327;
            res.device = p.path;
            res.baud   = elm->first;
            char b[48];
            std::snprintf(b, sizeof(b), " @ %d", res.baud);
            res.description = elm->second + " on " + p.path + (slowLink ? "" : b);
            Log::instance().good("Found " + res.description + ".");
            return res;
        }
        // CDC-ACM ports whose USB ids weren't readable could still be an OpenPort.
        if (nameHas(p.path, {"usbmodem", "ttyacm"})) {
            if (auto ver = probeOpenPort(p.path)) {
                res.kind        = Result::Kind::OpenPort;
                res.device      = p.path;
                res.baud        = 115200;
                res.description = "OpenPort (" + *ver + ") on " + p.path;
                Log::instance().good("Found " + res.description + ".");
                return res;
            }
        }
    }
    Log::instance().warn("No adapter found. Plug it in (pair it first if it's Bluetooth), "
                         "then press Re-detect.");
    return res;
}

} // namespace adapter_detect
