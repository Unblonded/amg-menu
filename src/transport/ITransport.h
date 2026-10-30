#pragma once
#include <vector>
#include <string>
#include <cstdint>
#include <optional>

// Abstraction over a diagnostic adapter. A transport takes a raw UDS service
// request as a hex string (e.g. "2314100001D009") and returns the assembled
// response bytes ([SID, data...]) with the CAN / ISO-TP wrapper already removed.
// Empty vector means no/!invalid response.
//
// Two implementations exist: Elm327 (AT-command ELM clones) and OpenPort
// (Tactrix OpenPort 2.0, native "ar" protocol). UdsClient talks only to this.
class ITransport {
public:
    virtual ~ITransport() = default;
    virtual std::vector<uint8_t> request(const std::string& hexPdu, int timeoutMs = 2000) = 0;
    virtual bool isConnected() const = 0;
    virtual void disconnect() = 0;
    virtual const char* name() const = 0;

    // Volts at OBD pin 16 (the car battery), measured by the adapter itself:
    // nothing is sent on the car's bus. Thread-safe against request().
    // nullopt if the adapter didn't answer.
    virtual std::optional<double> batteryVoltage() = 0;

    // READ-ONLY service allowlist shared by every transport: session control
    // (subfn 1/3 only), ReadDTC/ReadData/ReadMemory, SecurityAccess and
    // TesterPresent. Anything else (writes, resets, routines, downloads) is refused.
    static bool isAllowedReadOnly(const std::vector<uint8_t>& pdu) {
        if (pdu.empty()) return false;
        switch (pdu[0]) {
            case 0x10: {
                int sub = pdu.size() > 1 ? (pdu[1] & 0x7F) : -1;
                return sub == 1 || sub == 3;
            }
            case 0x19: case 0x1A: case 0x21: case 0x22: case 0x23: case 0x27: case 0x3E:
                return true;
            default:
                return false;
        }
    }
};
