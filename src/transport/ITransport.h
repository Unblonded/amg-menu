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

    // Writing is OFF unless the operator turns it on for this connection. Even
    // then, only the 9-byte coding write passes the wire gate below. Disconnect
    // and every reconnect start with writes off again.
    void setWritesEnabled(bool on) { writesEnabled_ = on; }
    bool writesEnabled() const { return writesEnabled_; }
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

    // The ONE write this tool can ever emit, and only when the operator has
    // explicitly enabled writing: WriteMemoryByAddress of exactly the 9-byte AMG
    // coding window. alfid 0x14 (4-byte address, 1-byte length), address exactly
    // 0x100001D0 (kBase 0x10000000 + coding offset 0x01D0), length exactly 9, so
    // the PDU is "3D 14 10 00 01 D0 09" + 9 data bytes = 16 bytes. Any other
    // address, length, or service is refused at the wire even with writes on.
    // Kept here, next to the read allowlist, so the whole wire policy is in one
    // place; the Ic204 coding offset mirrors these values.
    static constexpr uint32_t kCodingWriteAddr = 0x100001D0u;
    static constexpr int      kCodingWriteLen  = 9;
    static bool isAllowedCodingWrite(const std::vector<uint8_t>& pdu) {
        if (pdu.size() != 7 + (size_t)kCodingWriteLen) return false;
        if (pdu[0] != 0x3D || pdu[1] != 0x14) return false;
        uint32_t addr = ((uint32_t)pdu[2] << 24) | ((uint32_t)pdu[3] << 16) |
                        ((uint32_t)pdu[4] << 8)  |  (uint32_t)pdu[5];
        return addr == kCodingWriteAddr && pdu[6] == (uint8_t)kCodingWriteLen;
    }

    // Single gate every transport uses before putting a PDU on the bus.
    static bool isAllowed(const std::vector<uint8_t>& pdu, bool writesEnabled) {
        return isAllowedReadOnly(pdu) || (writesEnabled && isAllowedCodingWrite(pdu));
    }

protected:
    bool writesEnabled_ = false;
};
