#pragma once
#include <atomic>
#include <optional>
#include <string>
#include <utility>

// Finds the diagnostic adapter so the operator doesn't have to pick the type,
// port and baud rate by hand. Talks to adapters only — nothing here reaches the
// car's CAN bus.
//
//   1. Passive: USB vendor/product ids from the OS. A Tactrix OpenPort 2.0 is
//      recognised this way without sending it a single byte.
//   2. Probe: only ports that look like an OBD adapter (known USB-serial
//      bridges, Bluetooth OBD names) get an identify command. Unrelated serial
//      devices are left alone.
//
// The ELM327 probe never lets the adapter see a bare CR, which would make it
// repeat its last command (possibly a write left by another app); see
// probeElm() in the .cpp for how the baud scan guarantees that.
namespace adapter_detect {

struct Result {
    enum class Kind { None, OpenPort, Elm327 };
    Kind        kind = Kind::None;
    std::string device;
    int         baud = 0;
    std::string description;   // e.g. "ELM327 v1.5 on /dev/cu.usbserial-1410 @ 38400"
};

Result detect(const std::atomic<bool>& cancel);

// Exposed for testing. probeElm returns {baud, identify string}.
std::optional<std::pair<int, std::string>> probeElm(const std::string& device, bool slowLink,
                                                    const std::atomic<bool>& cancel);
std::optional<std::string> probeOpenPort(const std::string& device);

} // namespace adapter_detect
